// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

// An HTTP/1.1 server on 127.0.0.1 for the tests of the libcurl client: it
// reads each request (with a Content-Length body), passes it to a handler,
// such as FakeS3::Handle, and writes the answer, keeping connections open.
// Faults close a connection before the handler sees the request, after it
// did (a lost answer), or in the middle of the answer's body.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "lsm/http.h"
#include "lsm/status.h"

namespace lsm::test {

class HttpTestServer {
 public:
  enum class Fault {
    kNone,
    kCloseUnread,      // closes the connection; the handler never runs
    kCloseUnanswered,  // runs the handler, then closes without an answer
    kCloseInTheBody,   // closes after half of the answer's body
  };
  using Handler = std::function<HttpResponse(const HttpRequest&)>;

  explicit HttpTestServer(Handler handler);
  ~HttpTestServer();

  // Listens on a free port of 127.0.0.1.
  Status Start();
  void Stop();

  // "http://127.0.0.1:<port>"
  std::string endpoint() const;

  // Chooses the fault of each request, by its number from 0.
  void SetFault(std::function<Fault(int)> fault);

  int connections() const { return connections_.load(); }

 private:
  void AcceptLoop();
  void Serve(intptr_t socket);
  // Closes a socket of a connection, which Stop then no longer shuts down.
  void Finish(intptr_t socket);

  const Handler handler_;
  intptr_t listener_ = -1;
  int port_ = 0;
  std::atomic<bool> stopping_{false};
  std::atomic<int> connections_{0};
  std::atomic<int> requests_{0};
  std::thread accept_thread_;
  std::mutex mu_;
  std::vector<std::thread> threads_;
  std::vector<intptr_t> sockets_;
  std::function<Fault(int)> fault_;
};

}  // namespace lsm::test
