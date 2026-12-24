// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// HTTP transport of the S3 store (lsm/s3_object_store.h). The store builds,
// signs and retries requests; an HttpClient only sends one request and
// returns its response. An application with its own HTTP stack (a proxy, a
// connection pool, metrics) can implement HttpClient; the library offers one
// on libcurl, if it was built with libcurl (LSM_WITH_CURL).
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/status.h"

namespace lsm {

struct HttpHeader {
  std::string name;
  std::string value;
};

struct HttpRequest {
  // "GET", "HEAD", "PUT", "POST" or "DELETE".
  std::string method;
  // An absolute URL whose path and query are already percent-encoded:
  // http(s)://host[:port]/path[?query]. The client sends the path as it is,
  // without removing "." or ".." segments.
  std::string url;
  // Sent as they are. The client may add Content-Length, and headers that
  // no signature covers (User-Agent, Accept, Content-Type), but changes
  // none of these.
  std::vector<HttpHeader> headers;
  std::string_view body;
};

struct HttpResponse {
  // The HTTP status code: 200, 404, ...
  int status = 0;
  std::vector<HttpHeader> headers;
  std::string body;

  // The value of the first header with this name (ASCII case ignored), or
  // null.
  const std::string* FindHeader(std::string_view name) const;
};

class HttpClient {
 public:
  virtual ~HttpClient() = default;

  // Sends the request and receives the whole response. OK once a whole
  // response has arrived, whatever its status; IOError if none did, in which
  // case the request may still have reached the server. Called from several
  // threads at once.
  virtual Status Send(const HttpRequest& request, HttpResponse* response) = 0;
};

struct CurlHttpOptions {
  // Time to connect, TLS handshake included. [1, INT_MAX]
  int connect_timeout_ms = 5000;
  // A request fails once no byte has moved for this long. 0: never.
  // [0, INT_MAX]
  int stall_timeout_ms = 30000;
  // A request fails after this long in all. 0: no limit. [0, INT_MAX]
  int request_timeout_ms = 0;
  // Certificate authorities, as a PEM file. Empty: the system's.
  std::string ca_file;
  // Off: TLS certificates are not checked. Only for tests.
  bool verify_tls = true;
  // Open connections kept for later requests. [0, 1024]
  int max_idle_connections = 16;
};

// True if this build has libcurl.
bool CurlHttpClientAvailable();

// An HttpClient on libcurl: HTTP/1.1, TLS, connections kept alive. Without
// libcurl it fails with NotSupported.
Status NewCurlHttpClient(const CurlHttpOptions& options,
                         std::unique_ptr<HttpClient>* result);

}  // namespace lsm
