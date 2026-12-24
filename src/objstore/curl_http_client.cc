// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// An HttpClient on libcurl, built when the build has libcurl
// (LSM_WITH_CURL). Each request takes an easy handle from a pool and gives
// it back, so its connection serves later requests.
#include <curl/curl.h>

#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "lsm/http.h"

namespace lsm {

namespace {

constexpr int kMaxIdleConnections = 1024;

std::once_flag global_init_once;
CURLcode global_init_result = CURLE_OK;

size_t WriteBody(char* data, size_t size, size_t count, void* user) {
  static_cast<HttpResponse*>(user)->body.append(data, size * count);
  return size * count;
}

size_t WriteHeader(char* data, size_t size, size_t count, void* user) {
  auto* response = static_cast<HttpResponse*>(user);
  std::string_view line(data, size * count);
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  if (line.starts_with("HTTP/")) {
    response->headers.clear();  // a new answer: after "100 Continue"
    return size * count;
  }
  const size_t colon = line.find(':');
  if (colon != std::string_view::npos) {
    std::string_view value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
      value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
      value.remove_suffix(1);
    }
    response->headers.push_back(
        {std::string(line.substr(0, colon)), std::string(value)});
  }
  return size * count;
}

bool HasHeader(const HttpRequest& request, std::string_view name) {
  HttpResponse lookup;  // FindHeader ignores case
  lookup.headers = request.headers;
  return lookup.FindHeader(name) != nullptr;
}

class CurlHttpClient final : public HttpClient {
 public:
  explicit CurlHttpClient(const CurlHttpOptions& options) : options_(options) {}

  ~CurlHttpClient() override {
    for (CURL* handle : idle_) {
      curl_easy_cleanup(handle);
    }
  }

  Status Send(const HttpRequest& request, HttpResponse* response) override {
    *response = HttpResponse();
    CURL* curl = Take();
    if (curl == nullptr) {
      return Status::IOError("curl_easy_init failed");
    }
    curl_slist* headers = nullptr;
    for (const HttpHeader& h : request.headers) {
      headers = curl_slist_append(headers, (h.name + ": " + h.value).c_str());
    }
    // No "Expect: 100-continue", which costs a round trip per upload.
    headers = curl_slist_append(headers, "Expect:");
    const bool has_body = request.method == "PUT" || request.method == "POST" ||
                          !request.body.empty();
    if (has_body && !HasHeader(request, "Content-Type")) {
      headers =
          curl_slist_append(headers, "Content-Type: application/octet-stream");
    }

    char error[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_PATH_AS_IS, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(options_.connect_timeout_ms));
    if (options_.request_timeout_ms > 0) {
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                       static_cast<long>(options_.request_timeout_ms));
    }
    if (options_.stall_timeout_ms > 0) {
      curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
      curl_easy_setopt(
          curl, CURLOPT_LOW_SPEED_TIME,
          static_cast<long>((options_.stall_timeout_ms + 999) / 1000));
    }
    if (!options_.ca_file.empty()) {
      curl_easy_setopt(curl, CURLOPT_CAINFO, options_.ca_file.c_str());
    }
    if (!options_.verify_tls) {
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
      curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, WriteHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, response);
    if (request.method == "GET") {
      curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    } else if (request.method == "HEAD") {
      curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
      if (has_body) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(request.body.size()));
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS,
                         request.body.empty() ? "" : request.body.data());
      }
    }

    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    Give(curl);
    if (rc != CURLE_OK) {
      *response = HttpResponse();
      std::string what = curl_easy_strerror(rc);
      if (error[0] != '\0') {
        what += std::string(": ") + error;
      }
      return Status::IOError(request.method + " " + request.url + ": " + what);
    }
    response->status = static_cast<int>(status);
    return Status::OK();
  }

 private:
  CURL* Take() {
    {
      std::lock_guard<std::mutex> l(mu_);
      if (!idle_.empty()) {
        CURL* handle = idle_.back();
        idle_.pop_back();
        curl_easy_reset(handle);  // keeps the connection
        return handle;
      }
    }
    return curl_easy_init();
  }

  void Give(CURL* handle) {
    {
      std::lock_guard<std::mutex> l(mu_);
      if (idle_.size() < static_cast<size_t>(options_.max_idle_connections)) {
        idle_.push_back(handle);
        return;
      }
    }
    curl_easy_cleanup(handle);
  }

  const CurlHttpOptions options_;
  std::mutex mu_;
  std::vector<CURL*> idle_;
};

}  // namespace

bool CurlHttpClientAvailable() { return true; }

Status NewCurlHttpClient(const CurlHttpOptions& options,
                         std::unique_ptr<HttpClient>* result) {
  result->reset();
  if (options.connect_timeout_ms < 1 || options.stall_timeout_ms < 0 ||
      options.request_timeout_ms < 0 || options.max_idle_connections < 0 ||
      options.max_idle_connections > kMaxIdleConnections) {
    return Status::InvalidArgument("CurlHttpOptions out of range");
  }
  std::call_once(global_init_once, [] {
    global_init_result = curl_global_init(CURL_GLOBAL_DEFAULT);
  });
  if (global_init_result != CURLE_OK) {
    return Status::IOError(std::string("curl_global_init failed: ") +
                           curl_easy_strerror(global_init_result));
  }
  *result = std::make_unique<CurlHttpClient>(options);
  return Status::OK();
}

}  // namespace lsm
