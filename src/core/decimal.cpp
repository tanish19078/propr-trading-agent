#include "propr/core/decimal.h"

#include <cctype>
#include <charconv>
#include <limits>

namespace propr::core {

namespace {

constexpr std::int64_t pow10(int n) noexcept {
  std::int64_t out = 1;
  for (int i = 0; i < n; ++i) out *= 10;
  return out;
}

Result<std::int64_t> parse_scaled(std::string_view s, int scale) {
  std::size_t i = 0;
  std::size_t end = s.size();
  while (i < end && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  while (end > i && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
  if (i == end) {
    return make_error(Error::Code::JsonParseError, "empty decimal string");
  }
  bool negative = false;
  if (s[i] == '+' || s[i] == '-') {
    negative = (s[i] == '-');
    ++i;
    if (i == end) {
      return make_error(Error::Code::JsonParseError, "lone sign");
    }
  }
  std::int64_t whole = 0;
  bool seen_digit = false;
  while (i < end && std::isdigit(static_cast<unsigned char>(s[i]))) {
    seen_digit = true;
    const int d = s[i] - '0';
    if (whole > (std::numeric_limits<std::int64_t>::max() / 10) - 1) {
      return make_error(Error::Code::JsonParseError, "decimal overflow");
    }
    whole = whole * 10 + d;
    ++i;
  }
  std::int64_t frac = 0;
  int frac_digits = 0;
  if (i < end && s[i] == '.') {
    ++i;
    while (i < end && std::isdigit(static_cast<unsigned char>(s[i]))) {
      seen_digit = true;
      if (frac_digits < scale) {
        frac = frac * 10 + (s[i] - '0');
      } else if (s[i] != '0') {
        return make_error(Error::Code::JsonParseError,
                          "more fractional digits than scale supports");
      }
      ++frac_digits;
      ++i;
    }
  }
  if (i != end) {
    return make_error(Error::Code::JsonParseError, "trailing junk in decimal");
  }
  if (!seen_digit) {
    return make_error(Error::Code::JsonParseError, "no digits in decimal");
  }
  if (frac_digits < scale) {
    frac *= pow10(scale - frac_digits);
  }
  const __int128 product = static_cast<__int128>(whole) * pow10(scale) + frac;
  if (product > std::numeric_limits<std::int64_t>::max()) {
    return make_error(Error::Code::JsonParseError, "decimal overflow after scale");
  }
  auto total = static_cast<std::int64_t>(product);
  return negative ? -total : total;
}

std::string format_scaled(std::int64_t v, int scale) {
  char buf[40];
  char* p = buf;
  std::uint64_t mag = 0;
  if (v < 0) {
    *p++ = '-';
    mag = static_cast<std::uint64_t>(-(v + 1)) + 1ULL;
  } else {
    mag = static_cast<std::uint64_t>(v);
  }
  const auto div = static_cast<std::uint64_t>(pow10(scale));
  const std::uint64_t whole = mag / div;
  std::uint64_t frac = mag % div;

  auto [end_whole, ec] = std::to_chars(p, buf + sizeof(buf), whole);
  (void)ec;
  p = end_whole;
  if (frac == 0) {
    return std::string(buf, static_cast<std::size_t>(p - buf));
  }

  *p++ = '.';
  char fbuf[12];
  for (int i = scale - 1; i >= 0; --i) {
    fbuf[i] = static_cast<char>('0' + (frac % 10));
    frac /= 10;
  }
  int len = scale;
  while (len > 0 && fbuf[len - 1] == '0') --len;
  for (int i = 0; i < len; ++i) *p++ = fbuf[i];
  return std::string(buf, static_cast<std::size_t>(p - buf));
}

}  // namespace

Result<Money> parse_money_micro(std::string_view s) { return parse_scaled(s, 6); }
Result<Price> parse_price_micro(std::string_view s) { return parse_scaled(s, 6); }
Result<Qty> parse_qty_nano(std::string_view s) { return parse_scaled(s, 9); }

std::string format_money_micro(Money v) { return format_scaled(v, 6); }
std::string format_price_micro(Price v) { return format_scaled(v, 6); }
std::string format_qty_nano(Qty v) { return format_scaled(v, 9); }

}  // namespace propr::core
