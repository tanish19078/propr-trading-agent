#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace quicktrade::control {

struct HttpRequest {
  std::string method;  // "GET", "POST", "OPTIONS"
  std::string path;    // "/api/status" (query string stripped)
  std::string query;
  std::string body;
};

struct HttpReply {
  int status{200};
  std::string content_type{"application/json; charset=utf-8"};
  std::string body;

  static HttpReply json(int code, std::string payload) {
    return {code, "application/json; charset=utf-8", std::move(payload)};
  }
  static HttpReply html(int code, std::string payload) {
    return {code, "text/html; charset=utf-8", std::move(payload)};
  }
  static HttpReply error(int code, std::string_view msg);
};

// Pure HTTP/1.1 request parser and response serializer (zero network I/O, unit-testable).
std::optional<HttpRequest> parse_http_request(std::string_view raw);
std::string serialize_http_reply(const HttpReply& reply);

// Minimal, zero-dependency, loopback-first HTTP/1.1 server for the local control plane.
// Supports ephemeral port 0 (actual bound port available via bound_port()).
class LocalHttpServer {
 public:
  using Handler = std::function<HttpReply(const HttpRequest&)>;

  LocalHttpServer(std::string bind_addr, std::uint16_t port, Handler handler);
  ~LocalHttpServer();

  LocalHttpServer(const LocalHttpServer&) = delete;
  LocalHttpServer& operator=(const LocalHttpServer&) = delete;

  bool start();
  void stop();

  bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
  std::uint16_t bound_port() const noexcept { return bound_port_.load(std::memory_order_acquire); }
  const std::string& bind_addr() const noexcept { return bind_addr_; }

 private:
  void serve_loop_();
  void worker_loop_();
  void handle_client_(std::intptr_t client_fd);

  std::string bind_addr_;
  std::uint16_t requested_port_{8080};
  Handler handler_;
  std::intptr_t listen_fd_{-1};
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<std::uint16_t> bound_port_{0};
  std::thread accept_thread_;
  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::deque<std::intptr_t> conn_queue_;
  std::vector<std::thread> workers_;
};

}  // namespace quicktrade::control
