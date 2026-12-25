#include "quicktrade/control/http_server.h"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>

namespace quicktrade::control {

namespace {

constexpr std::size_t kMaxRequestBytes = 256 * 1024;  // 256 KiB safety cap

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;

void ensure_sockets_init() {
  static std::once_flag once;
  std::call_once(once, []() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  });
}

void close_sock(NativeSocket s) noexcept {
  if (s != INVALID_SOCKET) closesocket(s);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;

void ensure_sockets_init() {}

void close_sock(NativeSocket s) noexcept {
  if (s >= 0) ::close(s);
}
#endif

bool wait_readable(NativeSocket fd, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int rc = WSAPoll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0);
#else
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = POLLIN;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0);
#endif
}

const char* status_phrase(int code) noexcept {
  switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 500: return "Internal Server Error";
    default: return "OK";
  }
}

bool iequals_prefix(std::string_view line, std::string_view key) {
  if (line.size() < key.size()) return false;
  for (std::size_t i = 0; i < key.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(line[i])) !=
        std::tolower(static_cast<unsigned char>(key[i]))) {
      return false;
    }
  }
  return true;
}

std::size_t extract_content_length(std::string_view headers) {
  std::size_t pos = 0;
  while (pos < headers.size()) {
    const std::size_t eol = headers.find("\r\n", pos);
    const std::string_view line =
        (eol == std::string_view::npos) ? headers.substr(pos) : headers.substr(pos, eol - pos);
    if (iequals_prefix(line, "content-length:")) {
      std::string_view v = line.substr(15);
      while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
      std::size_t len = 0;
      for (char c : v) {
        if (!std::isdigit(static_cast<unsigned char>(c))) break;
        len = len * 10 + static_cast<std::size_t>(c - '0');
        if (len > kMaxRequestBytes) return kMaxRequestBytes;
      }
      return len;
    }
    if (eol == std::string_view::npos) break;
    pos = eol + 2;
  }
  return 0;
}

}  // namespace

HttpReply HttpReply::error(int code, std::string_view msg) {
  nlohmann::json j = {{"ok", false}, {"error", std::string(msg)}};
  return HttpReply::json(code, j.dump());
}

std::optional<HttpRequest> parse_http_request(std::string_view raw) {
  const std::size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string_view::npos) return std::nullopt;

  const std::size_t line_end = raw.find("\r\n");
  if (line_end == std::string_view::npos || line_end == 0) return std::nullopt;

  const std::string_view req_line = raw.substr(0, line_end);
  const std::size_t sp1 = req_line.find(' ');
  if (sp1 == std::string_view::npos) return std::nullopt;
  const std::size_t sp2 = req_line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) return std::nullopt;

  HttpRequest req;
  req.method = std::string(req_line.substr(0, sp1));
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::size_t qpos = target.find('?');
  if (qpos == std::string_view::npos) {
    req.path = std::string(target);
  } else {
    req.path = std::string(target.substr(0, qpos));
    req.query = std::string(target.substr(qpos + 1));
  }

  const std::size_t body_start = hdr_end + 4;
  if (body_start < raw.size()) {
    req.body = std::string(raw.substr(body_start));
  }
  return req;
}

std::string serialize_http_reply(const HttpReply& reply) {
  std::string out;
  out.reserve(reply.body.size() + 256);
  out += "HTTP/1.1 ";
  out += std::to_string(reply.status);
  out += ' ';
  out += status_phrase(reply.status);
  out += "\r\nContent-Type: ";
  out += reply.content_type;
  out += "\r\nContent-Length: ";
  out += std::to_string(reply.body.size());
  out += "\r\nCache-Control: no-store";
  out += "\r\nConnection: close\r\n\r\n";
  out += reply.body;
  return out;
}

LocalHttpServer::LocalHttpServer(std::string bind_addr, std::uint16_t port, Handler handler)
    : bind_addr_(std::move(bind_addr)), requested_port_(port), handler_(std::move(handler)) {
  ensure_sockets_init();
}

LocalHttpServer::~LocalHttpServer() { stop(); }

bool LocalHttpServer::start() {
  if (running_.load(std::memory_order_acquire)) return true;

  NativeSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSock) return false;

  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(requested_port_);
  if (inet_pton(AF_INET, bind_addr_.c_str(), &addr.sin_addr) != 1) {
    close_sock(s);
    return false;
  }

  if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(s, 32) != 0) {
    close_sock(s);
    return false;
  }

  sockaddr_in actual{};
  socklen_t alen = sizeof(actual);
  if (getsockname(s, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
    bound_port_.store(ntohs(actual.sin_port), std::memory_order_release);
  } else {
    bound_port_.store(requested_port_, std::memory_order_release);
  }

  listen_fd_ = static_cast<std::intptr_t>(s);
  stop_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);
  constexpr std::size_t kWorkerCount = 8;
  workers_.reserve(kWorkerCount);
  for (std::size_t i = 0; i < kWorkerCount; ++i) {
    workers_.emplace_back([this] { worker_loop_(); });
  }
  accept_thread_ = std::thread([this] { serve_loop_(); });
  return true;
}

void LocalHttpServer::stop() {
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    stop_.store(true, std::memory_order_release);
  }
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    stop_.store(true, std::memory_order_release);
  }
  queue_cv_.notify_all();
  for (auto& w : workers_) {
    if (w.joinable()) w.join();
  }
  workers_.clear();
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    while (!conn_queue_.empty()) {
      close_sock(static_cast<NativeSocket>(conn_queue_.front()));
      conn_queue_.pop_front();
    }
  }
  if (listen_fd_ != -1) {
    close_sock(static_cast<NativeSocket>(listen_fd_));
    listen_fd_ = -1;
  }
  running_.store(false, std::memory_order_release);
}

void LocalHttpServer::serve_loop_() {
  const auto lfd = static_cast<NativeSocket>(listen_fd_);
  constexpr std::size_t kMaxPendingConns = 64;
  while (!stop_.load(std::memory_order_acquire)) {
    if (!wait_readable(lfd, 50)) continue;
    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    NativeSocket cfd = ::accept(lfd, reinterpret_cast<sockaddr*>(&peer), &plen);
    if (cfd == kInvalidSock) continue;
    {
      std::lock_guard<std::mutex> lk(queue_mu_);
      if (conn_queue_.size() >= kMaxPendingConns) {
        close_sock(cfd);
        continue;
      }
      conn_queue_.push_back(static_cast<std::intptr_t>(cfd));
    }
    queue_cv_.notify_one();
  }
}

void LocalHttpServer::worker_loop_() {
  while (true) {
    std::intptr_t fd = -1;
    {
      std::unique_lock<std::mutex> lk(queue_mu_);
      queue_cv_.wait(lk, [this] {
        return stop_.load(std::memory_order_acquire) || !conn_queue_.empty();
      });
      if (stop_.load(std::memory_order_acquire)) break;
      if (conn_queue_.empty()) continue;
      fd = conn_queue_.front();
      conn_queue_.pop_front();
    }
    handle_client_(fd);
  }
}

void LocalHttpServer::handle_client_(std::intptr_t client_fd) {
  const auto cfd = static_cast<NativeSocket>(client_fd);
  int one = 1;
  setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));

  std::string raw;
  raw.reserve(2048);
  char buf[4096];
  std::size_t hdr_end = std::string::npos;
  std::size_t expected_total = 0;

  int waited_ms = 0;
  while (raw.size() < kMaxRequestBytes && !stop_.load(std::memory_order_acquire)) {
    if (!wait_readable(cfd, 100)) {
      waited_ms += 100;
      if (waited_ms >= 1500) break;
      continue;
    }
    waited_ms = 0;
    const int n = static_cast<int>(::recv(cfd, buf, sizeof(buf), 0));
    if (n <= 0) break;
    raw.append(buf, static_cast<std::size_t>(n));
    if (hdr_end == std::string::npos) {
      hdr_end = raw.find("\r\n\r\n");
      if (hdr_end != std::string::npos) {
        const std::size_t cl = extract_content_length(std::string_view(raw.data(), hdr_end));
        expected_total = hdr_end + 4 + cl;
      }
    }
    if (hdr_end != std::string::npos && raw.size() >= expected_total) break;
  }

  HttpReply reply;
  if (auto req = parse_http_request(raw)) {
    if (req->method == "OPTIONS") {
      reply = {204, "text/plain", ""};
    } else if (handler_) {
      try {
        reply = handler_(*req);
      } catch (const std::exception& e) {
        reply = HttpReply::error(500, e.what());
      }
    } else {
      reply = HttpReply::error(404, "no handler");
    }
  } else {
    reply = HttpReply::error(400, "malformed HTTP request");
  }

  const std::string wire = serialize_http_reply(reply);
  std::size_t sent = 0;
  while (sent < wire.size()) {
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif
    const int n = static_cast<int>(::send(cfd, wire.data() + sent,
                                          static_cast<int>(wire.size() - sent), kFlags));
    if (n <= 0) break;
    sent += static_cast<std::size_t>(n);
  }
  close_sock(cfd);
}

}  // namespace quicktrade::control
