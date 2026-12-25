#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/core/result.h"

namespace quicktrade::venue {

struct WsUrl {
  bool tls{true};
  std::string host;
  std::uint16_t port{443};
  std::string path{"/"};
};

enum class WsOpcode : std::uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

struct WsFrame {
  bool fin{true};
  WsOpcode opcode{WsOpcode::Text};
  std::string payload;
};

struct WsPollResult {
  enum class Status { Message, Timeout, Closed, Error };
  Status status{Status::Timeout};
  std::string text;
  std::string error;
};

// Pure RFC 6455 helpers (fully unit-testable with zero network I/O).
core::Result<WsUrl> parse_ws_url(std::string_view url);
std::string ws_accept_key(std::string_view sec_websocket_key);
std::vector<std::uint8_t> ws_encode_frame(WsOpcode opcode,
                                          std::string_view payload,
                                          bool mask = true,
                                          const std::uint8_t* explicit_mask = nullptr);
// Decode one complete frame from `buf` if available; removes consumed bytes from `buf`.
// Returns std::nullopt if more bytes are needed, or Error on protocol violation.
core::Result<std::optional<WsFrame>> ws_decode_frame(std::vector<std::uint8_t>& buf);

// Minimal WebSocket client transport boundary.
// Unit tests inject MockWsTransport; live runs use TlsWsTransport (OpenSSL + TCP socket).
class WsTransport {
 public:
  virtual ~WsTransport() = default;

  virtual core::Result<bool> connect(std::string_view url, int connect_timeout_ms = 5000) = 0;
  virtual core::Result<bool> send_text(std::string_view text) = 0;
  virtual WsPollResult poll_message(int timeout_ms) = 0;
  virtual void close() = 0;
  virtual bool is_connected() const noexcept = 0;
};

// Cross-platform RFC 6455 TLS WebSocket client over OpenSSL::SSL + native sockets.
// Handles strict TLS hostname/CA verification, masked client frames, automatic
// ping->pong replies, fragmented message reassembly, and timeout-bounded reads.
class TlsWsTransport final : public WsTransport {
 public:
  TlsWsTransport();
  ~TlsWsTransport() override;

  TlsWsTransport(const TlsWsTransport&) = delete;
  TlsWsTransport& operator=(const TlsWsTransport&) = delete;

  core::Result<bool> connect(std::string_view url, int connect_timeout_ms = 5000) override;
  core::Result<bool> send_text(std::string_view text) override;
  WsPollResult poll_message(int timeout_ms) override;
  void close() override;
  bool is_connected() const noexcept override {
    return connected_.load(std::memory_order_acquire);
  }

 private:
  bool write_all_(const std::uint8_t* data, std::size_t len);
  int read_some_(std::uint8_t* out, std::size_t cap, int timeout_ms);
  void cleanup_();

  std::atomic<bool> connected_{false};
  std::intptr_t sock_{-1};
  void* ssl_ctx_{nullptr};  // SSL_CTX*
  void* ssl_{nullptr};      // SSL*
  std::vector<std::uint8_t> rx_buf_;
  std::size_t rx_head_{0};
  std::string frag_buf_;
  bool in_fragment_{false};
};

}  // namespace quicktrade::venue
