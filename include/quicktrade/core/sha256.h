#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace quicktrade::core {

// Standalone SHA-256 (zero external crypto dependency; uses x86 SHA-NI when
// compiled with -march=native on supported CPUs, with portable C++20 fallback).
class Sha256 {
 public:
  static constexpr std::size_t kDigestSize = 32;

  Sha256() noexcept;
  void update(const void* data, std::size_t len) noexcept;
  void update(std::string_view s) noexcept { update(s.data(), s.size()); }
  std::array<std::uint8_t, kDigestSize> finalize() noexcept;

  static std::array<std::uint8_t, kDigestSize> digest(std::string_view s) noexcept;
  static std::string hex(std::string_view s);

 private:
  void transform_(const std::uint8_t* block) noexcept;
  std::uint32_t state_[8];
  std::uint64_t bit_count_{0};
  std::uint8_t buf_[64];
  std::size_t buf_len_{0};
};

// Zero-heap HMAC-SHA256 writing 64 lowercase hex characters into `out`.
void hmac_sha256_hex_buf(std::string_view key, std::string_view message,
                         char out[64]) noexcept;

// HMAC-SHA256 with a binary key. Output is lowercase hex-encoded (64 chars).
std::string hmac_sha256_hex(std::string_view key, std::string_view message);

// Lowercase hex of an arbitrary byte buffer.
std::string to_hex(const std::uint8_t* data, std::size_t n);

}  // namespace quicktrade::core
