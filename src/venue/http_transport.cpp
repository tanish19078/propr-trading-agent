#include "quicktrade/venue/http_transport.h"

#include <curl/curl.h>

#include <algorithm>
#include <mutex>

namespace quicktrade::venue {

namespace {

void ensure_curl_global_init() {
  static std::once_flag once;
  std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::size_t write_body_cb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
  const std::size_t total = size * nmemb;
  auto* out = static_cast<std::string*>(userdata);
  out->append(ptr, total);
  return total;
}

}  // namespace

CurlHttpTransport::CurlHttpTransport() {
  ensure_curl_global_init();
  CURL* h = curl_easy_init();
  handle_ = h;
  if (!h) return;

  curl_slist* hdrs = nullptr;
  hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  hdrs = curl_slist_append(hdrs, "Accept: application/json");
  // Disable HTTP 100-continue handshake to avoid extra RTT on POST /exchange.
  hdrs = curl_slist_append(hdrs, "Expect:");
  headers_ = hdrs;

  curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(h, CURLOPT_POST, 1L);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_body_cb);
  curl_easy_setopt(h, CURLOPT_TCP_NODELAY, 1L);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
  curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
  curl_easy_setopt(h, CURLOPT_USERAGENT, "quicktrade/1.0");
}

CurlHttpTransport::~CurlHttpTransport() {
  if (handle_) {
    curl_easy_cleanup(static_cast<CURL*>(handle_));
    handle_ = nullptr;
  }
  if (headers_) {
    curl_slist_free_all(static_cast<curl_slist*>(headers_));
    headers_ = nullptr;
  }
}

HttpResponse CurlHttpTransport::post_json(std::string_view url,
                                          std::string_view body,
                                          long timeout_ms) {
  HttpResponse resp;
  std::lock_guard<std::mutex> lock(mu_);
  if (!handle_) {
    resp.error = "curl handle not initialized";
    return resp;
  }

  auto* h = static_cast<CURL*>(handle_);
  const std::string url_str(url);
  char errbuf[CURL_ERROR_SIZE] = {0};
  const long clamped_timeout = std::max(timeout_ms, 100L);

  resp.body.reserve(1024);
  curl_easy_setopt(h, CURLOPT_URL, url_str.c_str());
  curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.empty() ? "" : body.data());
  curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &resp.body);
  curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, clamped_timeout);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, std::min(clamped_timeout, 3000L));

  const CURLcode rc = curl_easy_perform(h);
  if (rc != CURLE_OK) {
    resp.error = errbuf[0] ? std::string(errbuf) : std::string(curl_easy_strerror(rc));
    return resp;
  }
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &resp.status);
  return resp;
}

}  // namespace quicktrade::venue
