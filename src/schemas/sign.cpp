#include "propr/schemas/sign.h"

#include <charconv>
#include <cstring>

#include "propr/core/sha256.h"

namespace propr::schemas {

namespace {

void append_kv(std::string& out, std::string_view label, std::string_view value) {
  out.append(label);
  out.push_back('=');
  out.append(value);
  out.push_back('\n');
}

void append_kv(std::string& out, std::string_view label, long long value) {
  out.append(label);
  out.push_back('=');
  char buf[24];
  auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  (void)ec;
  out.append(buf, static_cast<std::size_t>(end - buf));
  out.push_back('\n');
}

}  // namespace

std::string canonical_for_hmac(const v1::OrderCommandV1& c) {
  // Fixed field order. Any change here MUST bump kVersion.
  std::string out;
  out.reserve(384);
  append_kv(out, "v", static_cast<long long>(c.v));
  append_kv(out, "command_uuid", c.command_uuid);
  append_kv(out, "intent_uuid", c.intent_uuid);
  append_kv(out, "order_group_id", c.order_group_id);
  append_kv(out, "entry_intent_id", c.entry_intent_id);
  append_kv(out, "stop_intent_id",
            c.stop_intent_id ? std::string_view{*c.stop_intent_id} : std::string_view{});
  append_kv(out, "tp_intent_id",
            c.tp_intent_id ? std::string_view{*c.tp_intent_id} : std::string_view{});
  append_kv(out, "asset_base", c.asset_base);
  append_kv(out, "entry_side", c.entry_side);
  append_kv(out, "position_side", c.position_side);
  append_kv(out, "qty_nano", static_cast<long long>(c.quantity_nano));
  append_kv(out, "entry_limit_price", static_cast<long long>(c.entry_limit_price_micro));
  append_kv(out, "stop_trigger",
            static_cast<long long>(c.stop_trigger_price_micro.value_or(0)));
  append_kv(out, "tp_price", static_cast<long long>(c.tp_price_micro.value_or(0)));
  append_kv(out, "expected_delta",
            static_cast<long long>(c.expected_position_delta_micro));
  append_kv(out, "max_slippage_bps", static_cast<long long>(c.max_slippage_bps));
  append_kv(out, "issued_at_ns", static_cast<long long>(c.issued_at_ns));
  append_kv(out, "expires_at_ns", static_cast<long long>(c.expires_at_ns));
  return out;
}

v1::OrderCommandV1 sign(const v1::OrderCommandV1& cmd, std::string_view secret) {
  auto c = cmd;
  c.hmac_hex = core::hmac_sha256_hex(secret, canonical_for_hmac(c));
  return c;
}

bool verify(const v1::OrderCommandV1& cmd, std::string_view secret) {
  if (cmd.hmac_hex.size() != 64) return false;
  const std::string expected = core::hmac_sha256_hex(secret, canonical_for_hmac(cmd));
  unsigned diff = 0;
  for (std::size_t i = 0; i < 64; ++i) {
    diff |= static_cast<unsigned>(expected[i]) ^ static_cast<unsigned>(cmd.hmac_hex[i]);
  }
  return diff == 0;
}

}  // namespace propr::schemas
