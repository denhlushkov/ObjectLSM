// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// What lsm/http.h declares apart from the libcurl client, which
// curl_http_client.cc defines when the build has libcurl.
#include "lsm/http.h"

namespace lsm {

namespace {

bool EqualsIgnoringCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') {
      x = static_cast<char>(x - 'A' + 'a');
    }
    if (y >= 'A' && y <= 'Z') {
      y = static_cast<char>(y - 'A' + 'a');
    }
    if (x != y) {
      return false;
    }
  }
  return true;
}

}  // namespace

const std::string* HttpResponse::FindHeader(std::string_view name) const {
  for (const HttpHeader& header : headers) {
    if (EqualsIgnoringCase(header.name, name)) {
      return &header.value;
    }
  }
  return nullptr;
}

#if !defined(LSM_WITH_CURL)

bool CurlHttpClientAvailable() { return false; }

Status NewCurlHttpClient(const CurlHttpOptions& /*options*/,
                         std::unique_ptr<HttpClient>* result) {
  result->reset();
  return Status::NotSupported(
      "this build of ObjectLSM has no libcurl (LSM_WITH_CURL): pass an "
      "HttpClient of your own");
}

#endif

}  // namespace lsm
