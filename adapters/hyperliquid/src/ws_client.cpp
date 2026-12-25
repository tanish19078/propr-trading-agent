#include "quicktrade/venue/ws_client.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <wincrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <mutex>

namespace quicktrade::venue {

namespace {

constexpr std::string_view kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::size_t kMaxFrameBytes = 16 * 1024 * 1024;  // 16 MiB safety cap

std::string base64_encode(const std::uint8_t* data, std::size_t len) {
  std::string out(((len + 2) / 3) * 4 + 1, '\0');
  const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                data, static_cast<int>(len));
  if (n < 0) return {};
  out.resize(static_cast<std::size_t>(n));
  return out;
}

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;

void ensure_winsock_init() {
  static std::once_flag once;
  std::call_once(once, []() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  });
}

void close_native_socket(NativeSocket s) noexcept {
  if (s != INVALID_SOCKET) closesocket(s);
}

void load_windows_root_certs(SSL_CTX* ctx) {
  X509_STORE* store = SSL_CTX_get_cert_store(ctx);
  if (!store) return;
  HCERTSTORE win_store = CertOpenSystemStoreA(0, "ROOT");
  if (!win_store) return;
  PCCERT_CONTEXT cert = nullptr;
  while ((cert = CertEnumCertificatesInStore(win_store, cert)) != nullptr) {
    const unsigned char* p = cert->pbCertEncoded;
    X509* x509 = d2i_X509(nullptr, &p, static_cast<long>(cert->cbCertEncoded));
    if (x509) {
      X509_STORE_add_cert(store, x509);
      X509_free(x509);
    }
  }
  CertCloseStore(win_store, 0);
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;

void ensure_winsock_init() {}

void close_native_socket(NativeSocket s) noexcept {
  if (s >= 0) ::close(s);
}
#endif

bool wait_socket_ready(NativeSocket fd, bool want_write, int timeout_ms) {
#ifdef _WIN32
  WSAPOLLFD pfd{};
  pfd.fd = fd;
  pfd.events = want_write ? POLLOUT : POLLIN;
  const int rc = WSAPoll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (want_write ? POLLOUT : (POLLIN | POLLHUP | POLLERR))) != 0);
#else
  struct pollfd pfd{};
  pfd.fd = fd;
  pfd.events = want_write ? POLLOUT : POLLIN;
  const int rc = ::poll(&pfd, 1, timeout_ms);
  return rc > 0 && ((pfd.revents & (want_write ? POLLOUT : (POLLIN | POLLHUP | POLLERR))) != 0);
#endif
}

bool set_socket_nonblocking(NativeSocket fd, bool nonblocking) {
#ifdef _WIN32
  u_long mode = nonblocking ? 1 : 0;
  return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(fd, F_SETFL, nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

NativeSocket connect_tcp(const std::string& host, std::uint16_t port, int timeout_ms) {
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  const std::string port_str = std::to_string(port);
  if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
    return kInvalidSock;
  }

  NativeSocket sock = kInvalidSock;
  for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
    NativeSocket s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (s == kInvalidSock) continue;

    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    set_socket_nonblocking(s, true);

    const int rc = ::connect(s, p->ai_addr, static_cast<socklen_t>(p->ai_addrlen));
    bool connected = (rc == 0);
    if (!connected) {
#ifdef _WIN32
      const int err = WSAGetLastError();
      const bool in_progress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
      const bool in_progress = (errno == EINPROGRESS);
#endif
      if (in_progress && wait_socket_ready(s, /*want_write=*/true, timeout_ms)) {
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == 0 &&
            so_err == 0) {
          connected = true;
        }
      }
    }

    if (connected) {
      set_socket_nonblocking(s, false);
      sock = s;
      break;
    }
    close_native_socket(s);
  }
  freeaddrinfo(res);
  return sock;
}

}  // namespace

// --- Pure RFC 6455 Helpers ---------------------------------------------------

core::Result<WsUrl> parse_ws_url(std::string_view url) {
  WsUrl out;
  if (url.starts_with("wss://")) {
    out.tls = true;
    out.port = 443;
    url.remove_prefix(6);
  } else if (url.starts_with("ws://")) {
    out.tls = false;
    out.port = 80;
    url.remove_prefix(5);
  } else {
    return core::make_error(core::Error::Code::ParseError,
                            "WebSocket URL must start with wss:// or ws://");
  }

  const std::size_t slash = url.find('/');
  std::string_view hostport = (slash == std::string_view::npos) ? url : url.substr(0, slash);
  out.path = (slash == std::string_view::npos) ? "/" : std::string(url.substr(slash));
  if (hostport.empty()) {
    return core::make_error(core::Error::Code::ParseError, "WebSocket URL missing host");
  }

  const std::size_t colon = hostport.rfind(':');
  if (colon != std::string_view::npos) {
    out.host = std::string(hostport.substr(0, colon));
    std::string_view pstr = hostport.substr(colon + 1);
    if (pstr.empty()) {
      return core::make_error(core::Error::Code::ParseError, "WebSocket URL empty port");
    }
    unsigned long p = 0;
    for (char c : pstr) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        return core::make_error(core::Error::Code::ParseError, "invalid WebSocket port");
      }
      p = p * 10 + static_cast<unsigned long>(c - '0');
      if (p > 65535) {
        return core::make_error(core::Error::Code::ParseError, "WebSocket port out of range");
      }
    }
    if (p == 0) {
      return core::make_error(core::Error::Code::ParseError, "WebSocket port cannot be zero");
    }
    out.port = static_cast<std::uint16_t>(p);
  } else {
    out.host = std::string(hostport);
  }

  if (out.host.empty()) {
    return core::make_error(core::Error::Code::ParseError, "WebSocket URL missing host");
  }
  return out;
}

std::string ws_accept_key(std::string_view sec_websocket_key) {
  std::string combined;
  combined.reserve(sec_websocket_key.size() + kWsGuid.size());
  combined.append(sec_websocket_key);
  combined.append(kWsGuid);

  std::uint8_t digest[SHA_DIGEST_LENGTH];
  SHA1(reinterpret_cast<const unsigned char*>(combined.data()), combined.size(), digest);
  return base64_encode(digest, sizeof(digest));
}

std::vector<std::uint8_t> ws_encode_frame(WsOpcode opcode,
                                          std::string_view payload,
                                          bool mask,
                                          const std::uint8_t* explicit_mask) {
  const std::size_t n = payload.size();
  const std::size_t ext_len = (n <= 125) ? 0 : (n <= 65535 ? 2 : 8);
  const std::size_t mask_len = mask ? 4 : 0;
  std::vector<std::uint8_t> out(2 + ext_len + mask_len + n);
  std::size_t pos = 0;

  out[pos++] = static_cast<std::uint8_t>(0x80 | static_cast<std::uint8_t>(opcode));
  const std::uint8_t mask_bit = mask ? 0x80 : 0x00;
  if (n <= 125) {
    out[pos++] = static_cast<std::uint8_t>(mask_bit | n);
  } else if (n <= 65535) {
    out[pos++] = static_cast<std::uint8_t>(mask_bit | 126);
    out[pos++] = static_cast<std::uint8_t>((n >> 8) & 0xFF);
    out[pos++] = static_cast<std::uint8_t>(n & 0xFF);
  } else {
    out[pos++] = static_cast<std::uint8_t>(mask_bit | 127);
    const auto len64 = static_cast<std::uint64_t>(n);
    for (int i = 7; i >= 0; --i) {
      out[pos++] = static_cast<std::uint8_t>((len64 >> (i * 8)) & 0xFF);
    }
  }

  std::uint8_t key[4] = {0, 0, 0, 0};
  if (mask) {
    if (explicit_mask) {
      std::memcpy(key, explicit_mask, 4);
    } else if (RAND_bytes(key, 4) != 1) {
      key[0] = 0x5A;
      key[1] = 0xA5;
      key[2] = 0x3C;
      key[3] = 0xC3;
    }
    std::memcpy(out.data() + pos, key, 4);
    pos += 4;
  }

  for (std::size_t i = 0; i < n; ++i) {
    const auto b = static_cast<std::uint8_t>(payload[i]);
    out[pos + i] = mask ? static_cast<std::uint8_t>(b ^ key[i & 3]) : b;
  }
  return out;
}

namespace {

core::Result<std::optional<WsFrame>> ws_decode_frame_at(const std::uint8_t* data,
                                                        std::size_t size,
                                                        std::size_t& consumed) {
  consumed = 0;
  if (size < 2) return std::optional<WsFrame>{std::nullopt};

  const std::uint8_t b0 = data[0];
  const std::uint8_t b1 = data[1];
  const bool fin = (b0 & 0x80) != 0;
  const auto opcode = static_cast<WsOpcode>(b0 & 0x0F);
  const bool masked = (b1 & 0x80) != 0;
  std::uint64_t len = b1 & 0x7F;
  std::size_t pos = 2;

  if (len == 126) {
    if (size < pos + 2) return std::optional<WsFrame>{std::nullopt};
    len = (static_cast<std::uint64_t>(data[pos]) << 8) | data[pos + 1];
    pos += 2;
  } else if (len == 127) {
    if (size < pos + 8) return std::optional<WsFrame>{std::nullopt};
    len = 0;
    for (int i = 0; i < 8; ++i) {
      len = (len << 8) | data[pos + static_cast<std::size_t>(i)];
    }
    pos += 8;
  }

  if (len > kMaxFrameBytes) {
    return core::make_error(core::Error::Code::ParseError, "WebSocket frame exceeds max size");
  }

  std::uint8_t mask_key[4] = {0, 0, 0, 0};
  if (masked) {
    if (size < pos + 4) return std::optional<WsFrame>{std::nullopt};
    std::memcpy(mask_key, data + pos, 4);
    pos += 4;
  }

  const auto plen = static_cast<std::size_t>(len);
  if (size < pos + plen) return std::optional<WsFrame>{std::nullopt};

  WsFrame frame;
  frame.fin = fin;
  frame.opcode = opcode;
  if (!masked) {
    frame.payload.assign(reinterpret_cast<const char*>(data + pos), plen);
  } else {
    frame.payload.resize(plen);
    for (std::size_t i = 0; i < plen; ++i) {
      frame.payload[i] = static_cast<char>(data[pos + i] ^ mask_key[i & 3]);
    }
  }

  consumed = pos + plen;
  return std::optional<WsFrame>{std::move(frame)};
}

}  // namespace

core::Result<std::optional<WsFrame>> ws_decode_frame(std::vector<std::uint8_t>& buf) {
  std::size_t consumed = 0;
  auto res = ws_decode_frame_at(buf.data(), buf.size(), consumed);
  if (res.has_value() && res->has_value() && consumed > 0) {
    if (consumed == buf.size()) {
      buf.clear();
    } else {
      buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
  }
  return res;
}

// Process-wide immutable TLS client context (loaded once; avoids re-enumerating
// the Windows ROOT CA store on every WebSocket reconnect).
SSL_CTX* shared_tls_client_ctx() {
  struct Holder {
    SSL_CTX* ctx{nullptr};
    Holder() {
      ctx = SSL_CTX_new(TLS_client_method());
      if (!ctx) return;
      SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
      SSL_CTX_set_default_verify_paths(ctx);
#ifdef _WIN32
      load_windows_root_certs(ctx);
#endif
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
    }
    ~Holder() {
      if (ctx) SSL_CTX_free(ctx);
    }
  };
  static Holder holder;
  return holder.ctx;
}

// --- TlsWsTransport ----------------------------------------------------------

TlsWsTransport::TlsWsTransport() { ensure_winsock_init(); }

TlsWsTransport::~TlsWsTransport() { close(); }

void TlsWsTransport::cleanup_() {
  connected_.store(false, std::memory_order_release);
  if (ssl_) {
    auto* s = static_cast<SSL*>(ssl_);
    SSL_shutdown(s);
    SSL_free(s);
    ssl_ = nullptr;
  }
  if (sock_ != -1) {
    close_native_socket(static_cast<NativeSocket>(sock_));
    sock_ = -1;
  }
  rx_buf_.clear();
  rx_head_ = 0;
  frag_buf_.clear();
  in_fragment_ = false;
}

void TlsWsTransport::close() {
  if (connected_.load(std::memory_order_acquire)) {
    const auto close_frame = ws_encode_frame(WsOpcode::Close, "", /*mask=*/true);
    (void)write_all_(close_frame.data(), close_frame.size());
  }
  cleanup_();
}

bool TlsWsTransport::write_all_(const std::uint8_t* data, std::size_t len) {
  std::size_t sent = 0;
  while (sent < len) {
    int n = 0;
    if (ssl_) {
      n = SSL_write(static_cast<SSL*>(ssl_), data + sent, static_cast<int>(len - sent));
    } else if (sock_ != -1) {
#ifdef MSG_NOSIGNAL
      constexpr int kFlags = MSG_NOSIGNAL;
#else
      constexpr int kFlags = 0;
#endif
      n = static_cast<int>(::send(static_cast<NativeSocket>(sock_),
                                  reinterpret_cast<const char*>(data + sent),
                                  static_cast<int>(len - sent), kFlags));
    }
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

int TlsWsTransport::read_some_(std::uint8_t* out, std::size_t cap, int timeout_ms) {
  if (sock_ == -1) return -1;
  if (ssl_) {
    auto* s = static_cast<SSL*>(ssl_);
    if (SSL_pending(s) == 0) {
      if (!wait_socket_ready(static_cast<NativeSocket>(sock_), /*want_write=*/false, timeout_ms)) {
        return 0;  // timeout
      }
    }
    const int n = SSL_read(s, out, static_cast<int>(cap));
    if (n > 0) return n;
    const int err = SSL_get_error(s, n);
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return 0;
    return -1;
  }
  if (!wait_socket_ready(static_cast<NativeSocket>(sock_), /*want_write=*/false, timeout_ms)) {
    return 0;
  }
  const int n = static_cast<int>(::recv(static_cast<NativeSocket>(sock_),
                                        reinterpret_cast<char*>(out),
                                        static_cast<int>(cap), 0));
  return (n > 0) ? n : -1;
}

core::Result<bool> TlsWsTransport::connect(std::string_view url_sv, int connect_timeout_ms) {
  cleanup_();
  auto parsed = parse_ws_url(url_sv);
  if (!parsed.has_value()) return parsed.error();

  NativeSocket s = connect_tcp(parsed->host, parsed->port, connect_timeout_ms);
  if (s == kInvalidSock) {
    return core::make_error(core::Error::Code::NetworkError,
                            "TCP connect failed to " + parsed->host + ":" +
                                std::to_string(parsed->port));
  }
  sock_ = static_cast<std::intptr_t>(s);

  if (parsed->tls) {
    SSL_CTX* ctx = shared_tls_client_ctx();
    if (!ctx) {
      cleanup_();
      return core::make_error(core::Error::Code::NetworkError, "SSL_CTX_new failed");
    }

    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
      cleanup_();
      return core::make_error(core::Error::Code::NetworkError, "SSL_new failed");
    }
    ssl_ = ssl;
    SSL_set_tlsext_host_name(ssl, parsed->host.c_str());
    SSL_set1_host(ssl, parsed->host.c_str());
    SSL_set_fd(ssl, static_cast<int>(s));

    if (SSL_connect(ssl) != 1) {
      cleanup_();
      return core::make_error(core::Error::Code::NetworkError,
                              "TLS handshake / certificate verification failed for " +
                                  parsed->host);
    }
  }

  // RFC 6455 HTTP/1.1 Upgrade handshake.
  std::uint8_t nonce[16];
  if (RAND_bytes(nonce, sizeof(nonce)) != 1) {
    cleanup_();
    return core::make_error(core::Error::Code::Unknown, "RAND_bytes failed");
  }
  const std::string ws_key = base64_encode(nonce, sizeof(nonce));
  const std::string expected_accept = ws_accept_key(ws_key);

  const std::string host_hdr =
      ((parsed->tls && parsed->port == 443) || (!parsed->tls && parsed->port == 80))
          ? parsed->host
          : (parsed->host + ":" + std::to_string(parsed->port));
  const std::string req =
      "GET " + parsed->path + " HTTP/1.1\r\n"
      "Host: " + host_hdr + "\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: " + ws_key + "\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "User-Agent: quicktrade/1.0\r\n"
      "\r\n";

  if (!write_all_(reinterpret_cast<const std::uint8_t*>(req.data()), req.size())) {
    cleanup_();
    return core::make_error(core::Error::Code::NetworkError, "failed to send WS upgrade request");
  }

  // Read HTTP response headers until "\r\n\r\n".
  std::string hdrs;
  hdrs.reserve(512);
  std::uint8_t tmp[4096];
  std::size_t hdr_end = std::string::npos;
  while (hdr_end == std::string::npos && hdrs.size() < 16384) {
    const int n = read_some_(tmp, sizeof(tmp), connect_timeout_ms);
    if (n <= 0) {
      cleanup_();
      return core::make_error(core::Error::Code::NetworkError,
                              "timeout/EOF reading WS upgrade response");
    }
    hdrs.append(reinterpret_cast<const char*>(tmp), static_cast<std::size_t>(n));
    hdr_end = hdrs.find("\r\n\r\n");
  }
  if (hdr_end == std::string::npos) {
    cleanup_();
    return core::make_error(core::Error::Code::NetworkError, "malformed WS upgrade headers");
  }

  // Preserve any WebSocket frame bytes that arrived immediately after "\r\n\r\n".
  const std::size_t body_start = hdr_end + 4;
  if (body_start < hdrs.size()) {
    rx_buf_.insert(rx_buf_.end(),
                   reinterpret_cast<const std::uint8_t*>(hdrs.data() + body_start),
                   reinterpret_cast<const std::uint8_t*>(hdrs.data() + hdrs.size()));
  }

  const std::string_view header_block(hdrs.data(), hdr_end);
  const std::string header_lower = to_lower_ascii(header_block);
  if (header_block.find("101") == std::string_view::npos ||
      header_lower.find("sec-websocket-accept:") == std::string::npos ||
      header_block.find(expected_accept) == std::string_view::npos) {
    cleanup_();
    return core::make_error(core::Error::Code::NetworkError,
                            "WS upgrade rejected or invalid Sec-WebSocket-Accept");
  }

  connected_.store(true, std::memory_order_release);
  return true;
}

core::Result<bool> TlsWsTransport::send_text(std::string_view text) {
  if (!is_connected()) {
    return core::make_error(core::Error::Code::StateError, "WebSocket not connected");
  }
  const auto frame = ws_encode_frame(WsOpcode::Text, text, /*mask=*/true);
  if (!write_all_(frame.data(), frame.size())) {
    cleanup_();
    return core::make_error(core::Error::Code::NetworkError, "WebSocket write failed");
  }
  return true;
}

WsPollResult TlsWsTransport::poll_message(int timeout_ms) {
  if (!is_connected()) {
    return {WsPollResult::Status::Closed, {}, "not connected"};
  }

  bool first_wait = true;
  while (true) {
    // Drain any already-buffered complete frames via cursor (avoids O(N) erase per frame).
    std::size_t consumed = 0;
    auto decoded =
        ws_decode_frame_at(rx_buf_.data() + rx_head_, rx_buf_.size() - rx_head_, consumed);
    if (!decoded.has_value()) {
      cleanup_();
      return {WsPollResult::Status::Error, {}, decoded.error().message};
    }
    if (decoded->has_value()) {
      rx_head_ += consumed;
      if (rx_head_ == rx_buf_.size()) {
        rx_buf_.clear();
        rx_head_ = 0;
      } else if (rx_head_ >= 65536 || (rx_head_ >= 4096 && rx_head_ * 2 >= rx_buf_.size())) {
        const std::size_t rem = rx_buf_.size() - rx_head_;
        std::memmove(rx_buf_.data(), rx_buf_.data() + rx_head_, rem);
        rx_buf_.resize(rem);
        rx_head_ = 0;
      }
      WsFrame f = std::move(**decoded);
      if (f.opcode == WsOpcode::Ping) {
        const auto pong = ws_encode_frame(WsOpcode::Pong, f.payload, /*mask=*/true);
        if (!write_all_(pong.data(), pong.size())) {
          cleanup_();
          return {WsPollResult::Status::Error, {}, "failed to send WS pong"};
        }
        continue;
      }
      if (f.opcode == WsOpcode::Pong) {
        continue;
      }
      if (f.opcode == WsOpcode::Close) {
        cleanup_();
        return {WsPollResult::Status::Closed, {}, "server closed WebSocket"};
      }
      if (f.opcode == WsOpcode::Text || f.opcode == WsOpcode::Binary) {
        if (f.fin) {
          in_fragment_ = false;
          frag_buf_.clear();
          return {WsPollResult::Status::Message, std::move(f.payload), {}};
        }
        frag_buf_ = std::move(f.payload);
        in_fragment_ = true;
        continue;
      }
      if (f.opcode == WsOpcode::Continuation && in_fragment_) {
        frag_buf_.append(f.payload);
        if (f.fin) {
          in_fragment_ = false;
          std::string msg = std::move(frag_buf_);
          frag_buf_.clear();
          return {WsPollResult::Status::Message, std::move(msg), {}};
        }
        continue;
      }
      continue;
    }

    // Need more bytes from socket.
    std::uint8_t tmp[16384];
    const int wait_ms = first_wait ? timeout_ms : 50;
    first_wait = false;
    const int n = read_some_(tmp, sizeof(tmp), wait_ms);
    if (n == 0) {
      return {WsPollResult::Status::Timeout, {}, {}};
    }
    if (n < 0) {
      cleanup_();
      return {WsPollResult::Status::Closed, {}, "socket EOF/error"};
    }
    rx_buf_.insert(rx_buf_.end(), tmp, tmp + n);
  }
}

}  // namespace quicktrade::venue
