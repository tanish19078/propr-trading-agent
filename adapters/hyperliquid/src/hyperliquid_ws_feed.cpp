#include "quicktrade/venue/hyperliquid_ws_feed.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>

#include "quicktrade/core/decimal.h"
#include "quicktrade/log/logger.h"

namespace quicktrade::venue {

namespace {

std::string_view truncate_dec(std::string_view s, int max_scale) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  const std::size_t dot = s.find('.');
  if (dot == std::string_view::npos) return s;
  const std::size_t max_len = dot + 1 + static_cast<std::size_t>(max_scale);
  if (s.size() <= max_len) return s;
  return s.substr(0, max_len);
}

core::Result<core::Price> parse_ws_price(std::string_view s) {
  auto r = core::parse_price_micro(s);
  if (r.has_value()) return r;
  return core::parse_price_micro(truncate_dec(s, 6));
}

core::Result<core::Money> parse_ws_money(std::string_view s) {
  auto r = core::parse_money_micro(s);
  if (r.has_value()) return r;
  return core::parse_money_micro(truncate_dec(s, 6));
}

core::Result<core::Qty> parse_ws_qty(std::string_view s) {
  auto r = core::parse_qty_nano(s);
  if (r.has_value()) return r;
  return core::parse_qty_nano(truncate_dec(s, 9));
}

std::string jstr(const nlohmann::json& obj, const char* key) {
  const auto it = obj.find(key);
  if (it == obj.end() || it->is_null()) return {};
  if (it->is_string()) return it->get<std::string>();
  return it->dump();
}

// Strict RFC 8259 zero-DOM fast path for Hyperliquid `allMids` frames when `asset_filters`
// is small and non-empty. Scans and validates the entire JSON frame before emitting any TickV1;
// returns false (emitting 0 events) on any escape sequence, non-string value, unexpected key,
// non-allMids channel, or syntax error so caller falls back cleanly to nlohmann::json::parse.
bool try_parse_allmids_fast(std::string_view text,
                            const std::vector<std::string>& asset_filters,
                            core::Nanos now_ns,
                            core::EventBus& bus,
                            WsParseStats& stats) {
  constexpr std::size_t kMaxFastFilters = 64;
  if (asset_filters.empty() || asset_filters.size() > kMaxFastFilters) return false;

  const char* p = text.data();
  const char* const end = p + text.size();

  auto skip_ws = [&]() noexcept {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
  };
  auto expect_char = [&](char c) noexcept -> bool {
    skip_ws();
    if (p >= end || *p != c) return false;
    ++p;
    return true;
  };
  auto parse_plain_string = [&](std::string_view& out) noexcept -> bool {
    skip_ws();
    if (p >= end || *p != '"') return false;
    ++p;
    const char* const start = p;
    while (p < end) {
      const unsigned char ch = static_cast<unsigned char>(*p);
      if (ch == '"') {
        out = std::string_view(start, static_cast<std::size_t>(p - start));
        ++p;
        return true;
      }
      if (ch == '\\' || ch < 0x20 || ch >= 0x80) return false;  // defer escapes/non-ASCII to DOM
      ++p;
    }
    return false;
  };

  if (!expect_char('{')) return false;

  bool seen_channel = false;
  bool seen_data = false;
  bool is_allmids = false;
  bool seen_mids = false;
  std::array<std::string_view, kMaxFastFilters> matched_px{};
  std::array<bool, kMaxFastFilters> matched{};
  const std::size_t n_filters = asset_filters.size();

  skip_ws();
  if (p < end && *p == '}') return false;

  while (true) {
    std::string_view key;
    if (!parse_plain_string(key)) return false;
    if (!expect_char(':')) return false;

    if (key == "channel") {
      if (seen_channel) return false;
      seen_channel = true;
      std::string_view ch_val;
      if (!parse_plain_string(ch_val)) return false;
      if (ch_val != "allMids") return false;
      is_allmids = true;
    } else if (key == "data") {
      if (seen_data) return false;
      seen_data = true;
      if (!expect_char('{')) return false;
      skip_ws();
      if (p < end && *p == '}') {
        ++p;
      } else {
        while (true) {
          std::string_view dkey;
          if (!parse_plain_string(dkey)) return false;
          if (!expect_char(':')) return false;
          if (dkey != "mids" || seen_mids) return false;
          seen_mids = true;

          if (!expect_char('{')) return false;
          skip_ws();
          if (p < end && *p == '}') {
            ++p;
          } else {
            while (true) {
              std::string_view coin;
              std::string_view px_str;
              if (!parse_plain_string(coin)) return false;
              if (!expect_char(':')) return false;
              if (!parse_plain_string(px_str)) return false;

              for (std::size_t i = 0; i < n_filters; ++i) {
                if (coin == asset_filters[i]) {
                  matched[i] = true;
                  matched_px[i] = px_str;  // last-wins parity with nlohmann::json
                }
              }

              skip_ws();
              if (p < end && *p == ',') {
                ++p;
                continue;
              }
              if (p < end && *p == '}') {
                ++p;
                break;
              }
              return false;
            }
          }

          skip_ws();
          if (p < end && *p == ',') {
            ++p;
            continue;
          }
          if (p < end && *p == '}') {
            ++p;
            break;
          }
          return false;
        }
      }
    } else {
      return false;  // unexpected top-level key -> safe DOM fallback
    }

    skip_ws();
    if (p < end && *p == ',') {
      ++p;
      continue;
    }
    if (p < end && *p == '}') {
      ++p;
      break;
    }
    return false;
  }

  skip_ws();
  if (p != end || !is_allmids || !seen_mids) return false;

  // Whole frame validated cleanly: emit ticks strictly in asset_filters order.
  for (std::size_t i = 0; i < n_filters; ++i) {
    if (!matched[i]) continue;
    const auto px = parse_ws_price(matched_px[i]);
    if (!px.has_value() || *px <= 0) continue;
    schemas::v1::TickV1 tick;
    tick.base = asset_filters[i];
    tick.mark_micro = *px;
    tick.bid_micro = *px;
    tick.ask_micro = *px;
    tick.at_ns = now_ns;
    bus.publish(std::move(tick));
    ++stats.ticks_emitted;
  }
  return true;
}

}  // namespace

std::vector<std::string> parse_asset_list(std::string_view csv) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= csv.size()) {
    const std::size_t comma = csv.find(',', pos);
    std::string_view tok =
        (comma == std::string_view::npos) ? csv.substr(pos) : csv.substr(pos, comma - pos);
    while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front()))) {
      tok.remove_prefix(1);
    }
    while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back()))) {
      tok.remove_suffix(1);
    }
    if (!tok.empty()) {
      std::string upper(tok);
      for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (std::find(out.begin(), out.end(), upper) == out.end()) {
        out.push_back(std::move(upper));
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return out;
}

WsParseStats parse_hl_ws_message(std::string_view text,
                                 const std::vector<std::string>& asset_filters,
                                 core::Nanos now_ns,
                                 core::EventBus& bus,
                                 std::unordered_set<std::uint64_t>* seen_tids) {
  WsParseStats stats;
  if (!asset_filters.empty() &&
      try_parse_allmids_fast(text, asset_filters, now_ns, bus, stats)) {
    return stats;
  }
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(text);
  } catch (const std::exception&) {
    return stats;
  }
  if (!j.is_object()) return stats;

  const std::string ch = jstr(j, "channel");
  if (ch == "pong") {
    stats.is_pong = true;
    return stats;
  }
  if (ch == "subscriptionResponse") {
    stats.is_subscription_ack = true;
    return stats;
  }

  const auto data_it = j.find("data");
  if (data_it == j.end()) return stats;

  if (ch == "orderUpdates") {
    if (!data_it->is_array()) return stats;
    for (const auto& item : *data_it) {
      if (!item.is_object() || !item.contains("order") || !item["order"].is_object()) continue;
      const auto& ord = item["order"];
      const std::string coin = jstr(ord, "coin");
      if (coin.empty()) continue;

      schemas::v1::OrderUpdateV1 u;
      u.asset_base = coin;
      const std::string raw_side = jstr(ord, "side");
      u.side = (raw_side == "B" || raw_side == "buy") ? "buy" : "sell";
      if (ord.contains("oid") && ord["oid"].is_number_unsigned()) {
        u.oid = ord["oid"].get<std::uint64_t>();
      }
      u.cloid = jstr(ord, "cloid");
      u.status = jstr(item, "status");
      if (const auto lp = parse_ws_price(jstr(ord, "limitPx")); lp.has_value()) {
        u.limit_px_micro = *lp;
      }
      if (const auto sz = parse_ws_qty(jstr(ord, "sz")); sz.has_value()) {
        u.remaining_qty_nano = *sz;
      }
      if (const auto osz = parse_ws_qty(jstr(ord, "origSz")); osz.has_value()) {
        u.orig_qty_nano = *osz;
      } else {
        u.orig_qty_nano = u.remaining_qty_nano;
      }
      u.reduce_only = ord.value("reduceOnly", false);
      if (item.contains("statusTimestamp") && item["statusTimestamp"].is_number_integer()) {
        u.at_ns = item["statusTimestamp"].get<std::int64_t>() * 1'000'000LL;
      } else if (ord.contains("timestamp") && ord["timestamp"].is_number_integer()) {
        u.at_ns = ord["timestamp"].get<std::int64_t>() * 1'000'000LL;
      } else {
        u.at_ns = now_ns;
      }
      bus.publish(std::move(u));
      ++stats.order_updates_emitted;
    }
    return stats;
  }

  if (!data_it->is_object()) return stats;
  const auto& data = *data_it;

  if (ch == "allMids") {
    const auto mids_it = data.find("mids");
    if (mids_it == data.end() || !mids_it->is_object()) return stats;
    const auto& mids = *mids_it;

    auto emit_mid = [&](const std::string& coin, const nlohmann::json& val) {
      if (!val.is_string()) return;
      const auto px = parse_ws_price(val.get_ref<const std::string&>());
      if (!px.has_value() || *px <= 0) return;
      schemas::v1::TickV1 tick;
      tick.base = coin;
      tick.mark_micro = *px;
      tick.bid_micro = *px;
      tick.ask_micro = *px;
      tick.at_ns = now_ns;
      bus.publish(std::move(tick));
      ++stats.ticks_emitted;
    };

    if (!asset_filters.empty()) {
      for (const auto& target : asset_filters) {
        if (const auto it = mids.find(target); it != mids.end()) {
          emit_mid(target, it.value());
        }
      }
    } else {
      for (auto it = mids.begin(); it != mids.end(); ++it) {
        emit_mid(it.key(), it.value());
      }
    }
    return stats;
  }

  if (ch == "userFills") {
    // Ignore historical replay snapshots sent immediately after subscribing.
    if (data.value("isSnapshot", false)) return stats;
    const auto fills_it = data.find("fills");
    if (fills_it == data.end() || !fills_it->is_array()) return stats;

    for (const auto& f : *fills_it) {
      if (!f.is_object()) continue;
      if (seen_tids && f.contains("tid") && f["tid"].is_number_unsigned()) {
        const auto tid = f["tid"].get<std::uint64_t>();
        if (seen_tids->size() >= 4096) seen_tids->clear();
        if (!seen_tids->insert(tid).second) continue;
      }

      const std::string coin = jstr(f, "coin");
      if (coin.empty()) continue;
      const auto px = parse_ws_price(jstr(f, "px"));
      const auto sz = parse_ws_qty(jstr(f, "sz"));
      if (!px.has_value() || !sz.has_value() || *px <= 0 || *sz <= 0) continue;

      schemas::v1::FillV1 fill;
      fill.trade_id = jstr(f, "tid");
      fill.order_id = jstr(f, "oid");
      fill.position_id = "hl-" + coin;
      fill.asset_base = coin;
      const std::string raw_side = jstr(f, "side");
      fill.side = (raw_side == "B" || raw_side == "buy") ? "buy" : "sell";
      fill.quantity_nano = *sz;
      fill.price_micro = *px;
      fill.mark_price_at_order_micro = *px;
      if (const auto fee = parse_ws_money(jstr(f, "fee")); fee.has_value()) {
        fill.fee_micro = *fee;
      }
      if (f.contains("time") && f["time"].is_number_integer()) {
        fill.at_ns = f["time"].get<std::int64_t>() * 1'000'000LL;
      } else {
        fill.at_ns = now_ns;
      }
      bus.publish(std::move(fill));
      ++stats.fills_emitted;
    }
    return stats;
  }

  return stats;
}

WsParseStats parse_hl_ws_message(std::string_view text,
                                 std::string_view asset_filter,
                                 core::Nanos now_ns,
                                 core::EventBus& bus,
                                 std::unordered_set<std::uint64_t>* seen_tids) {
  std::vector<std::string> filters;
  if (!asset_filter.empty()) filters = parse_asset_list(asset_filter);
  return parse_hl_ws_message(text, filters, now_ns, bus, seen_tids);
}

HyperliquidWsFeed::HyperliquidWsFeed(HyperliquidWsConfig cfg,
                                     WsTransport& transport,
                                     core::EventBus& bus,
                                     const core::Clock& clock)
    : cfg_(std::move(cfg)),
      ws_(transport),
      bus_(bus),
      clock_(clock),
      url_(cfg_.url_override.empty()
               ? std::string(cfg_.mainnet ? kHyperliquidMainnetWsUrl : kHyperliquidTestnetWsUrl)
               : cfg_.url_override) {}

HyperliquidWsFeed::~HyperliquidWsFeed() { stop(); }

void HyperliquidWsFeed::start() {
  if (worker_.joinable()) return;
  stop_.store(false, std::memory_order_release);
  worker_ = std::thread([this] { loop_(); });
}

void HyperliquidWsFeed::stop() {
  stop_.store(true, std::memory_order_release);
  if (worker_.joinable()) {
    worker_.join();
  }
  ws_.close();
  connected_.store(false, std::memory_order_release);
}

void HyperliquidWsFeed::sleep_interruptible_ms_(int ms) const {
  constexpr int kSlice = 50;
  int rem = std::max(0, ms);
  while (rem > 0 && !stop_.load(std::memory_order_acquire)) {
    const int step = std::min(rem, kSlice);
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    rem -= step;
  }
}

void HyperliquidWsFeed::loop_() {
  int backoff_ms = std::max(100, cfg_.reconnect_min_ms);
  const int max_backoff_ms = std::max(backoff_ms, cfg_.reconnect_max_ms);
  const int slice_ms = std::clamp(cfg_.poll_slice_ms, 10, 1000);
  const std::int64_t ping_ns =
      static_cast<std::int64_t>(std::max(1000, cfg_.ping_interval_ms)) * 1'000'000LL;

  std::unordered_set<std::uint64_t> seen_tids;
  const std::vector<std::string> resolved_filters =
      !cfg_.asset_filters.empty()
          ? cfg_.asset_filters
          : (cfg_.asset_filter.empty() ? std::vector<std::string>{}
                                       : parse_asset_list(cfg_.asset_filter));
  bool ever_connected = false;

  while (!stop_.load(std::memory_order_acquire)) {
    auto conn = ws_.connect(url_, 5000);
    if (!conn.has_value()) {
      QUICKTRADE_LOG_WARN("hyperliquid_ws connect failed ({}): {}; retrying in {} ms",
                     url_, conn.error().message, backoff_ms);
      sleep_interruptible_ms_(backoff_ms);
      backoff_ms = std::min(backoff_ms * 2, max_backoff_ms);
      continue;
    }

    // Subscribe to allMids (+ userFills & orderUpdates when user address provided).
    auto sub1 = ws_.send_text(R"({"method":"subscribe","subscription":{"type":"allMids"}})");
    bool sub_ok = sub1.has_value();
    if (sub_ok && !cfg_.user_address.empty()) {
      const std::string uf =
          R"({"method":"subscribe","subscription":{"type":"userFills","user":")" +
          cfg_.user_address + R"("}})";
      sub_ok = ws_.send_text(uf).has_value();
    }
    if (sub_ok && !cfg_.user_address.empty()) {
      const std::string ou =
          R"({"method":"subscribe","subscription":{"type":"orderUpdates","user":")" +
          cfg_.user_address + R"("}})";
      sub_ok = ws_.send_text(ou).has_value();
    }
    if (!sub_ok) {
      ws_.close();
      sleep_interruptible_ms_(backoff_ms);
      backoff_ms = std::min(backoff_ms * 2, max_backoff_ms);
      continue;
    }

    if (ever_connected) {
      reconnects_.fetch_add(1, std::memory_order_relaxed);
    }
    ever_connected = true;
    backoff_ms = std::max(100, cfg_.reconnect_min_ms);
    connected_.store(true, std::memory_order_release);
    bus_.publish(schemas::v1::WsStatusV1{
        .ws_name = "hyperliquid_ws",
        .connected = true,
        .at_ns = clock_.now_ns(),
    });
    QUICKTRADE_LOG_INFO("hyperliquid_ws connected & subscribed ({})", url_);

    core::Nanos last_ping_ns = clock_.now_ns();

    while (!stop_.load(std::memory_order_acquire)) {
      const core::Nanos now_ns = clock_.now_ns();
      if (now_ns - last_ping_ns >= ping_ns) {
        if (!ws_.send_text(R"({"method":"ping"})").has_value()) {
          QUICKTRADE_LOG_WARN("hyperliquid_ws ping send failed");
          break;
        }
        last_ping_ns = now_ns;
      }

      const WsPollResult res = ws_.poll_message(slice_ms);
      if (res.status == WsPollResult::Status::Message) {
        messages_received_.fetch_add(1, std::memory_order_relaxed);
        const auto st =
            parse_hl_ws_message(res.text, resolved_filters, clock_.now_ns(), bus_, &seen_tids);
        if (st.ticks_emitted > 0) {
          ticks_published_.fetch_add(st.ticks_emitted, std::memory_order_relaxed);
        }
        if (st.fills_emitted > 0) {
          fills_published_.fetch_add(st.fills_emitted, std::memory_order_relaxed);
        }
        if (st.order_updates_emitted > 0) {
          order_updates_published_.fetch_add(st.order_updates_emitted, std::memory_order_relaxed);
        }
      } else if (res.status == WsPollResult::Status::Timeout) {
        continue;
      } else {
        QUICKTRADE_LOG_WARN("hyperliquid_ws disconnected: {}", res.error);
        break;
      }
    }

    ws_.close();
    connected_.store(false, std::memory_order_release);
    bus_.publish(schemas::v1::WsStatusV1{
        .ws_name = "hyperliquid_ws",
        .connected = false,
        .at_ns = clock_.now_ns(),
    });

    if (!stop_.load(std::memory_order_acquire)) {
      sleep_interruptible_ms_(backoff_ms);
      backoff_ms = std::min(backoff_ms * 2, max_backoff_ms);
    }
  }
}

}  // namespace quicktrade::venue
