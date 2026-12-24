#pragma once

#include <mutex>
#include <string>
#include <string_view>

namespace quicktrade::venue {

struct HttpResponse {
  long status{0};
  std::string body;
  std::string error;  // non-empty on transport/TLS/timeout failure

  bool ok() const noexcept { return error.empty() && status >= 200 && status < 300; }
};

// Minimal HTTP POST JSON transport boundary.
// Unit tests inject an in-process mock; live sessions use CurlHttpTransport.
class HttpTransport {
 public:
  virtual ~HttpTransport() = default;

  virtual HttpResponse post_json(std::string_view url,
                                 std::string_view body,
                                 long timeout_ms = 5000) = 0;
};

// Persistent HTTP/2 + TLS keep-alive libcurl transport (thread-safe).
class CurlHttpTransport final : public HttpTransport {
 public:
  CurlHttpTransport();
  ~CurlHttpTransport() override;

  CurlHttpTransport(const CurlHttpTransport&) = delete;
  CurlHttpTransport& operator=(const CurlHttpTransport&) = delete;

  HttpResponse post_json(std::string_view url,
                         std::string_view body,
                         long timeout_ms = 5000) override;

 private:
  std::mutex mu_;
  void* handle_{nullptr};   // CURL*
  void* headers_{nullptr};  // curl_slist*
};

}  // namespace quicktrade::venue
