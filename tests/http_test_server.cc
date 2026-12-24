// Copyright 2026 Denys Hlushkov
// SPDX-License-Identifier: Apache-2.0

#include "http_test_server.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstring>
#include <utility>

namespace lsm::test {

namespace {

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
void CloseSocket(Socket s) { closesocket(s); }
void ShutdownSocket(Socket s) { shutdown(s, SD_BOTH); }
struct WinsockInit {
  WinsockInit() {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
  }
};
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
void CloseSocket(Socket s) { close(s); }
void ShutdownSocket(Socket s) { shutdown(s, SHUT_RDWR); }
#endif

Socket AsSocket(intptr_t s) { return static_cast<Socket>(s); }

bool SendAll(Socket s, std::string_view data) {
  while (!data.empty()) {
    const auto n = send(s, data.data(), static_cast<int>(data.size()), 0);
    if (n <= 0) {
      return false;
    }
    data.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

const char* Reason(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 204:
      return "No Content";
    case 206:
      return "Partial Content";
    case 404:
      return "Not Found";
    case 412:
      return "Precondition Failed";
    default:
      return "Status";
  }
}

}  // namespace

HttpTestServer::HttpTestServer(Handler handler) : handler_(std::move(handler)) {
#if defined(_WIN32)
  static WinsockInit init;
#endif
}

HttpTestServer::~HttpTestServer() { Stop(); }

Status HttpTestServer::Start() {
  const Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kNoSocket) {
    return Status::IOError("socket failed");
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  socklen_t length = sizeof(address);
  if (bind(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(s, 64) != 0 ||
      getsockname(s, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
    CloseSocket(s);
    return Status::IOError("bind or listen failed");
  }
  port_ = ntohs(address.sin_port);
  listener_ = static_cast<intptr_t>(s);
  accept_thread_ = std::thread([this] { AcceptLoop(); });
  return Status::OK();
}

void HttpTestServer::Stop() {
  if (stopping_.exchange(true) || listener_ == -1) {
    return;
  }
  // Wakes the accept loop: a connection to itself, then the shutdown.
  const Socket wake = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (wake != kNoSocket) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<uint16_t>(port_));
    connect(wake, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    CloseSocket(wake);
  }
  ShutdownSocket(AsSocket(listener_));
  accept_thread_.join();
  CloseSocket(AsSocket(listener_));
  std::vector<std::thread> threads;
  {
    std::lock_guard<std::mutex> l(mu_);
    for (const intptr_t s : sockets_) {
      ShutdownSocket(AsSocket(s));
    }
    threads = std::move(threads_);
  }
  for (std::thread& t : threads) {
    t.join();
  }
}

std::string HttpTestServer::endpoint() const {
  return "http://127.0.0.1:" + std::to_string(port_);
}

void HttpTestServer::SetFault(std::function<Fault(int)> fault) {
  std::lock_guard<std::mutex> l(mu_);
  fault_ = std::move(fault);
  requests_.store(0);
}

void HttpTestServer::AcceptLoop() {
  while (true) {
    const Socket s = accept(AsSocket(listener_), nullptr, nullptr);
    if (stopping_.load()) {
      if (s != kNoSocket) {
        CloseSocket(s);
      }
      return;
    }
    if (s == kNoSocket) {
      continue;
    }
    connections_.fetch_add(1);
    std::lock_guard<std::mutex> l(mu_);
    sockets_.push_back(static_cast<intptr_t>(s));
    threads_.emplace_back([this, s] { Serve(static_cast<intptr_t>(s)); });
  }
}

void HttpTestServer::Finish(intptr_t socket) {
  std::lock_guard<std::mutex> l(mu_);
  sockets_.erase(std::find(sockets_.begin(), sockets_.end(), socket));
  CloseSocket(AsSocket(socket));
}

void HttpTestServer::Serve(intptr_t socket) {
  const Socket s = AsSocket(socket);
  std::string buffer;
  char chunk[64 << 10];
  const auto receive = [&]() {
    const auto n = recv(s, chunk, sizeof(chunk), 0);
    if (n <= 0) {
      return false;
    }
    buffer.append(chunk, static_cast<size_t>(n));
    return true;
  };
  while (!stopping_.load()) {
    size_t end;
    while ((end = buffer.find("\r\n\r\n")) == std::string::npos) {
      if (!receive()) {
        Finish(socket);
        return;
      }
    }
    // The request line and the headers.
    const std::string head = buffer.substr(0, end);
    buffer.erase(0, end + 4);
    HttpRequest request;
    std::string target, host;
    size_t content_length = 0;
    bool close_after = false;
    size_t line_start = 0;
    for (bool first = true; line_start <= head.size(); first = false) {
      size_t line_end = head.find("\r\n", line_start);
      if (line_end == std::string::npos) {
        line_end = head.size();
      }
      const std::string line = head.substr(line_start, line_end - line_start);
      line_start = line_end + 2;
      if (first) {
        const size_t a = line.find(' ');
        const size_t b = line.find(' ', a + 1);
        request.method = line.substr(0, a);
        target = line.substr(a + 1, b - a - 1);
        continue;
      }
      const size_t colon = line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      std::string value = line.substr(colon + 1);
      value.erase(0, value.find_first_not_of(" \t"));
      const std::string name = line.substr(0, colon);
      const std::string lower = Lower(name);
      if (lower == "content-length") {
        content_length = std::stoul(value);
      } else if (lower == "host") {
        host = value;
      } else if (lower == "connection" && Lower(value) == "close") {
        close_after = true;
      }
      request.headers.push_back({name, value});
    }
    while (buffer.size() < content_length) {
      if (!receive()) {
        Finish(socket);
        return;
      }
    }
    const std::string body = buffer.substr(0, content_length);
    buffer.erase(0, content_length);
    request.body = body;
    request.url = "http://" + host + target;

    Fault fault = Fault::kNone;
    {
      std::function<Fault(int)> choose;
      {
        std::lock_guard<std::mutex> l(mu_);
        choose = fault_;
      }
      const int index = requests_.fetch_add(1);
      if (choose) {
        fault = choose(index);
      }
    }
    if (fault == Fault::kCloseUnread) {
      Finish(socket);
      return;
    }
    const HttpResponse response = handler_(request);
    if (fault == Fault::kCloseUnanswered) {
      Finish(socket);
      return;
    }
    std::string out = "HTTP/1.1 " + std::to_string(response.status) + " " +
                      Reason(response.status) + "\r\n";
    const std::string* declared = response.FindHeader("Content-Length");
    for (const HttpHeader& h : response.headers) {
      if (Lower(h.name) != "content-length") {
        out += h.name + ": " + h.value + "\r\n";
      }
    }
    const bool head_request = request.method == "HEAD";
    out += "Content-Length: " +
           (head_request && declared != nullptr
                ? *declared
                : std::to_string(head_request ? 0 : response.body.size())) +
           "\r\n\r\n";
    if (!head_request) {
      out += fault == Fault::kCloseInTheBody
                 ? response.body.substr(0, response.body.size() / 2)
                 : response.body;
    }
    if (!SendAll(s, out) || fault == Fault::kCloseInTheBody || close_after) {
      Finish(socket);
      return;
    }
  }
  Finish(socket);
}

}  // namespace lsm::test
