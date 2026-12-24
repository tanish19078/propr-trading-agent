#include "quicktrade/schemas/sign.h"

#include <charconv>
#include <cstring>

#include "quicktrade/core/sha256.h"

namespace quicktrade::schemas {

namespace {

// Zero-heap 1 KiB stack writer with seamless overflow fallback to std::string.
class FastBuf {
 public:
  void append_kv(std::string_view label, std::string_view value) {
    const std::size_t need = label.size() + value.size() + 2;
    if (!overflow_ && len_ + need <= sizeof(stack_)) [[likely]] {
      char* dst = stack_ + len_;
      std::memcpy(dst, label.data(), label.size());
      dst += label.size();
      *dst++ = '=';
      if (!value.empty()) {
        std::memcpy(dst, value.data(), value.size());
        dst += value.size();
      }
      *dst = '\n';
      len_ += need;
      return;
    }
    ensure_heap();
    heap_.append(label);
    heap_.push_back('=');
    heap_.append(value);
    heap_.push_back('\n');
  }

  void append_kv(std::string_view label, long long value) {
    char num[24];
    auto [end, ec] = std::to_chars(num, num + sizeof(num), value);
    (void)ec;
    append_kv(label, std::string_view(num, static_cast<std::size_t>(end - num)));
  }

  std::string_view view() const noexcept {
    return overflow_ ? std::string_view{heap_} : std::string_view{stack_, len_};
  }

  std::string to_string() const {
    return overflow_ ? heap_ : std::string{stack_, len_};
  }

 private:
  void ensure_heap() {
    if (!overflow_) {
      heap_.reserve(2048);
      heap_.assign(stack_, len_);
      overflow_ = true;
    }
  }

  char stack_[1024];
  std::size_t len_{0};
  bool overflow_{false};
  std::string heap_;
};

void format_canonical(FastBuf& b, const v1::OrderCommandV1& c) {
  // Fixed field order. Any change here MUST bump kVersion.
  b.append_kv("v", static_cast<long long>(c.v));
  b.append_kv("command_uuid", c.command_uuid);
  b.append_kv("intent_uuid", c.intent_uuid);
  b.append_kv("order_group_id", c.order_group_id);
  b.append_kv("entry_intent_id", c.entry_intent_id);
  b.append_kv("stop_intent_id",
              c.stop_intent_id ? std::string_view{*c.stop_intent_id} : std::string_view{});
  b.append_kv("tp_intent_id",
              c.tp_intent_id ? std::string_view{*c.tp_intent_id} : std::string_view{});
  b.append_kv("asset_base", c.asset_base);
  b.append_kv("entry_side", c.entry_side);
  b.append_kv("position_side", c.position_side);
  b.append_kv("qty_nano", static_cast<long long>(c.quantity_nano));
  b.append_kv("entry_limit_price", static_cast<long long>(c.entry_limit_price_micro));
  b.append_kv("stop_trigger",
              static_cast<long long>(c.stop_trigger_price_micro.value_or(0)));
  b.append_kv("tp_price", static_cast<long long>(c.tp_price_micro.value_or(0)));
  b.append_kv("expected_delta",
              static_cast<long long>(c.expected_position_delta_micro));
  b.append_kv("max_slippage_bps", static_cast<long long>(c.max_slippage_bps));
  b.append_kv("issued_at_ns", static_cast<long long>(c.issued_at_ns));
  b.append_kv("expires_at_ns", static_cast<long long>(c.expires_at_ns));
}

}  // namespace

std::string canonical_for_hmac(const v1::OrderCommandV1& c) {
  FastBuf b;
  format_canonical(b, c);
  return b.to_string();
}

void sign_in_place(v1::OrderCommandV1& cmd, std::string_view secret) {
  FastBuf b;
  format_canonical(b, cmd);
  cmd.hmac_hex.resize(64);
  core::hmac_sha256_hex_buf(secret, b.view(), cmd.hmac_hex.data());
}

v1::OrderCommandV1 sign(const v1::OrderCommandV1& cmd, std::string_view secret) {
  auto c = cmd;
  sign_in_place(c, secret);
  return c;
}

bool verify(const v1::OrderCommandV1& cmd, std::string_view secret) {
  if (cmd.hmac_hex.size() != 64) return false;
  FastBuf b;
  format_canonical(b, cmd);
  char expected[64];
  core::hmac_sha256_hex_buf(secret, b.view(), expected);
  unsigned diff = 0;
  for (std::size_t i = 0; i < 64; ++i) {
    diff |= static_cast<unsigned>(static_cast<unsigned char>(expected[i])) ^
            static_cast<unsigned>(static_cast<unsigned char>(cmd.hmac_hex[i]));
  }
  return diff == 0;
}

}  // namespace quicktrade::schemas
