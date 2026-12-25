#include "quicktrade/venue/hyperliquid_executor.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <string>

#include "quicktrade/core/decimal.h"
#include "quicktrade/log/logger.h"

namespace quicktrade::venue {

namespace {

// Truncate fractional digits beyond `max_scale` so exchange strings with sub-micro
// dust (e.g. "-0.00000012" uPnL) still parse via exact integer decimal routines.
std::string truncate_decimal_precision(std::string_view s, int max_scale) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  const std::size_t dot = s.find('.');
  if (dot == std::string_view::npos) return std::string(s);
  const std::size_t max_len = dot + 1 + static_cast<std::size_t>(max_scale);
  if (s.size() <= max_len) return std::string(s);
  return std::string(s.substr(0, max_len));
}

core::Result<core::Money> parse_hl_money(std::string_view s) {
  auto r = core::parse_money_micro(s);
  if (r.has_value()) return r;
  return core::parse_money_micro(truncate_decimal_precision(s, 6));
}

core::Result<core::Price> parse_hl_price(std::string_view s) {
  auto r = core::parse_price_micro(s);
  if (r.has_value()) return r;
  return core::parse_price_micro(truncate_decimal_precision(s, 6));
}

core::Result<core::Qty> parse_hl_qty(std::string_view s) {
  auto r = core::parse_qty_nano(s);
  if (r.has_value()) return r;
  return core::parse_qty_nano(truncate_decimal_precision(s, 9));
}

core::Price apply_slippage_bps(core::Price px, int bps, bool aggressive_buy) noexcept {
  if (px <= 0 || bps <= 0) return px;
  const __int128 factor = aggressive_buy ? (10000 + bps) : std::max(1, 10000 - bps);
  const __int128 adjusted = (static_cast<__int128>(px) * factor) / 10000;
  return std::max<core::Price>(1, static_cast<core::Price>(adjusted));
}

// Build ordered_json matching pack_order_action's exact MsgPack key order.
nlohmann::ordered_json order_wire_to_json(const HlOrderWire& o) {
  nlohmann::ordered_json j;
  j["a"] = o.asset;
  j["b"] = o.is_buy;
  j["p"] = o.price;
  j["s"] = o.size;
  j["r"] = o.reduce_only;
  nlohmann::ordered_json t;
  if (!o.is_trigger) {
    nlohmann::ordered_json lim;
    lim["tif"] = o.tif;
    t["limit"] = std::move(lim);
  } else {
    nlohmann::ordered_json trig;
    trig["isMarket"] = o.trigger_is_market;
    trig["triggerPx"] = o.trigger_px;
    trig["tpsl"] = o.tpsl;
    t["trigger"] = std::move(trig);
  }
  j["t"] = std::move(t);
  if (o.cloid.has_value()) {
    j["c"] = *o.cloid;
  }
  return j;
}

nlohmann::ordered_json build_exchange_envelope(nlohmann::ordered_json action,
                                               std::uint64_t nonce_ms,
                                               const HlSignature& sig,
                                               const std::string& vault_hex) {
  nlohmann::ordered_json env;
  env["action"] = std::move(action);
  env["nonce"] = nonce_ms;
  nlohmann::ordered_json sig_j;
  sig_j["r"] = sig.r;
  sig_j["s"] = sig.s;
  sig_j["v"] = sig.v;
  env["signature"] = std::move(sig_j);
  if (vault_hex.empty()) {
    env["vaultAddress"] = nullptr;
  } else {
    env["vaultAddress"] = vault_hex;
  }
  return env;
}

std::string resolve_base_url(bool mainnet, std::string_view override_url) {
  std::string out = override_url.empty()
                        ? std::string(mainnet ? kHyperliquidMainnetUrl : kHyperliquidTestnetUrl)
                        : std::string(override_url);
  while (!out.empty() && out.back() == '/') out.pop_back();
  return out;
}

core::Result<std::unordered_map<std::string, AssetMeta>> parse_meta_json(
    std::string_view body) {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(body);
  } catch (const std::exception& e) {
    return core::make_error(core::Error::Code::ParseError,
                            std::string("meta json parse failed: ") + e.what());
  }
  if (!j.is_object() || !j.contains("universe") || !j["universe"].is_array()) {
    return core::make_error(core::Error::Code::ParseError, "meta response missing universe array");
  }
  std::unordered_map<std::string, AssetMeta> out;
  const auto& uni = j["universe"];
  out.reserve(uni.size());
  for (std::size_t i = 0; i < uni.size(); ++i) {
    const auto& entry = uni[i];
    if (!entry.is_object() || !entry.contains("name") || !entry["name"].is_string()) continue;
    AssetMeta m;
    m.asset_index = static_cast<std::uint32_t>(i);
    if (entry.contains("szDecimals") && entry["szDecimals"].is_number_integer()) {
      m.sz_decimals = entry["szDecimals"].get<int>();
    }
    if (entry.contains("maxLeverage") && entry["maxLeverage"].is_number_integer()) {
      m.max_leverage = entry["maxLeverage"].get<int>();
    }
    out[entry["name"].get<std::string>()] = m;
  }
  return out;
}

core::Result<std::unordered_map<std::string, core::Price>> parse_mids_json(
    std::string_view body) {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(body);
  } catch (const std::exception& e) {
    return core::make_error(core::Error::Code::ParseError,
                            std::string("allMids json parse failed: ") + e.what());
  }
  if (!j.is_object()) {
    return core::make_error(core::Error::Code::ParseError, "allMids response is not an object");
  }
  std::unordered_map<std::string, core::Price> out;
  out.reserve(j.size());
  for (auto it = j.begin(); it != j.end(); ++it) {
    if (!it.value().is_string()) continue;
    const auto px = parse_hl_price(it.value().get_ref<const std::string&>());
    if (px.has_value() && *px > 0) {
      out[it.key()] = *px;
    }
  }
  return out;
}

std::string json_string_field(const nlohmann::json& obj, const char* key) {
  const auto it = obj.find(key);
  if (it == obj.end() || it->is_null()) return {};
  if (it->is_string()) return it->get<std::string>();
  return it->dump();
}

}  // namespace

core::Result<std::unique_ptr<HyperliquidExecutor>> HyperliquidExecutor::create(
    HyperliquidConfig cfg,
    HyperliquidSigner signer,
    HttpTransport& http,
    const core::Clock& clock) {
  if (cfg.mainnet && !cfg.allow_mainnet) {
    return core::make_error(
        core::Error::Code::StateError,
        "mainnet execution blocked: set allow_mainnet=true (--i-understand-mainnet / "
        "QUICKTRADE_ALLOW_MAINNET=1) to explicitly enable mainnet");
  }

  std::string user_addr = signer.address_hex();
  if (!cfg.account_address.empty()) {
    auto parsed = parse_eth_address(cfg.account_address);
    if (!parsed.has_value()) {
      return core::make_error(core::Error::Code::ParseError,
                              "invalid account_address: " + parsed.error().message);
    }
    user_addr = bytes_to_hex_0x(parsed->data(), parsed->size());
  }

  std::optional<Address20> vault_bytes;
  std::string vault_hex;
  if (!cfg.vault_address.empty()) {
    auto parsed = parse_eth_address(cfg.vault_address);
    if (!parsed.has_value()) {
      return core::make_error(core::Error::Code::ParseError,
                              "invalid vault_address: " + parsed.error().message);
    }
    vault_bytes = *parsed;
    vault_hex = bytes_to_hex_0x(parsed->data(), parsed->size());
  }

  std::string base = resolve_base_url(cfg.mainnet, cfg.base_url_override);
  return std::unique_ptr<HyperliquidExecutor>(new HyperliquidExecutor(
      std::move(cfg), std::move(signer), http, clock, std::move(base),
      std::move(user_addr), vault_bytes, std::move(vault_hex)));
}

HyperliquidExecutor::HyperliquidExecutor(HyperliquidConfig cfg,
                                         HyperliquidSigner signer,
                                         HttpTransport& http,
                                         const core::Clock& clock,
                                         std::string base_url,
                                         std::string user_address,
                                         std::optional<Address20> vault_bytes,
                                         std::string vault_hex)
    : cfg_(std::move(cfg)),
      signer_(std::move(signer)),
      http_(http),
      clock_(clock),
      base_url_(std::move(base_url)),
      info_url_(base_url_ + "/info"),
      exchange_url_(base_url_ + "/exchange"),
      user_address_(std::move(user_address)),
      vault_bytes_(vault_bytes),
      vault_hex_(std::move(vault_hex)) {}

core::Result<PublicMarketInfo> HyperliquidExecutor::fetch_public_market_info(
    HttpTransport& http,
    bool mainnet,
    long timeout_ms,
    std::string_view base_url_override) {
  PublicMarketInfo info;
  info.base_url = resolve_base_url(mainnet, base_url_override);
  const std::string info_url = info.base_url + "/info";

  const HttpResponse meta_resp = http.post_json(info_url, R"({"type":"meta"})", timeout_ms);
  if (!meta_resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "POST /info meta failed: " +
            (meta_resp.error.empty() ? ("HTTP " + std::to_string(meta_resp.status))
                                     : meta_resp.error));
  }
  auto parsed_meta = parse_meta_json(meta_resp.body);
  if (!parsed_meta.has_value()) return parsed_meta.error();
  info.meta = std::move(*parsed_meta);

  const HttpResponse mids_resp = http.post_json(info_url, R"({"type":"allMids"})", timeout_ms);
  if (!mids_resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "POST /info allMids failed: " +
            (mids_resp.error.empty() ? ("HTTP " + std::to_string(mids_resp.status))
                                     : mids_resp.error));
  }
  auto parsed_mids = parse_mids_json(mids_resp.body);
  if (!parsed_mids.has_value()) return parsed_mids.error();
  info.mids = std::move(*parsed_mids);
  return info;
}

core::Result<std::vector<HlCandle>> HyperliquidExecutor::fetch_candles(
    HttpTransport& http,
    std::string_view coin,
    std::string_view interval,
    std::int64_t start_ms,
    std::int64_t end_ms,
    bool mainnet,
    long timeout_ms,
    std::string_view base_url_override) {
  if (coin.empty() || interval.empty() || end_ms <= start_ms) {
    return core::make_error(core::Error::Code::ParseError,
                            "fetch_candles requires non-empty coin, interval, and end_ms > start_ms");
  }
  const std::string info_url = resolve_base_url(mainnet, base_url_override) + "/info";
  std::vector<HlCandle> out;
  std::int64_t cursor = start_ms;

  for (int page = 0; page < 20 && cursor < end_ms; ++page) {
    nlohmann::json req = {
        {"type", "candleSnapshot"},
        {"req",
         {
             {"coin", std::string(coin)},
             {"interval", std::string(interval)},
             {"startTime", cursor},
             {"endTime", end_ms},
         }},
    };
    const HttpResponse resp = http.post_json(info_url, req.dump(), timeout_ms);
    if (!resp.ok()) {
      return core::make_error(
          core::Error::Code::NetworkError,
          "POST /info candleSnapshot failed: " +
              (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
    }

    nlohmann::json j;
    try {
      j = nlohmann::json::parse(resp.body);
    } catch (const std::exception& e) {
      return core::make_error(core::Error::Code::ParseError,
                              std::string("candleSnapshot json parse failed: ") + e.what());
    }
    if (!j.is_array()) {
      return core::make_error(core::Error::Code::ParseError,
                              "candleSnapshot response is not an array");
    }
    if (j.empty()) break;

    std::size_t added = 0;
    std::int64_t last_close_ms = cursor;
    for (const auto& row : j) {
      if (!row.is_object()) continue;
      if (!row.contains("t") || !row.contains("c")) continue;
      HlCandle c;
      c.open_ms = row.value("t", std::int64_t{0});
      c.close_ms = row.value("T", c.open_ms);
      c.coin = row.value("s", std::string(coin));
      c.trades = row.value("n", std::int64_t{0});

      const auto pc = parse_hl_price(row.value("c", std::string{}));
      if (!pc.has_value() || *pc <= 0) continue;
      c.close_micro = *pc;
      const auto po = parse_hl_price(row.value("o", std::string{}));
      const auto ph = parse_hl_price(row.value("h", std::string{}));
      const auto pl = parse_hl_price(row.value("l", std::string{}));
      const auto pv = parse_hl_qty(row.value("v", std::string{}));
      c.open_micro = po.has_value() ? *po : c.close_micro;
      c.high_micro = ph.has_value() ? *ph : c.close_micro;
      c.low_micro = pl.has_value() ? *pl : c.close_micro;
      c.volume_nano = pv.has_value() ? *pv : 0;

      if (!out.empty() && c.close_ms <= out.back().close_ms) continue;
      last_close_ms = std::max(last_close_ms, c.close_ms);
      out.push_back(std::move(c));
      ++added;
    }

    if (j.size() < 4900 || added == 0 || last_close_ms <= cursor) break;
    cursor = last_close_ms + 1;
  }

  return out;
}

std::uint64_t HyperliquidExecutor::next_nonce_ms() {
  std::lock_guard<std::mutex> lock(nonce_mu_);
  const auto now = static_cast<std::uint64_t>(std::max<std::int64_t>(1, clock_.now_ms()));
  const std::uint64_t next = (now > last_nonce_ms_) ? now : (last_nonce_ms_ + 1);
  last_nonce_ms_ = next;
  return next;
}

std::size_t HyperliquidExecutor::meta_count() const {
  std::lock_guard<std::mutex> lock(meta_mu_);
  return meta_.size();
}

std::optional<AssetMeta> HyperliquidExecutor::asset_meta(std::string_view coin) const {
  std::lock_guard<std::mutex> lock(meta_mu_);
  const auto it = meta_.find(std::string(coin));
  if (it == meta_.end()) return std::nullopt;
  return it->second;
}

core::Result<std::size_t> HyperliquidExecutor::refresh_meta() {
  const HttpResponse resp = http_.post_json(info_url_, R"({"type":"meta"})", cfg_.http_timeout_ms);
  if (!resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "refresh_meta failed: " +
            (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
  }
  auto parsed = parse_meta_json(resp.body);
  if (!parsed.has_value()) return parsed.error();
  const std::size_t n = parsed->size();
  {
    std::lock_guard<std::mutex> lock(meta_mu_);
    meta_ = std::move(*parsed);
  }
  return n;
}

core::Result<std::unordered_map<std::string, core::Price>>
HyperliquidExecutor::fetch_all_mids() {
  const HttpResponse resp =
      http_.post_json(info_url_, R"({"type":"allMids"})", cfg_.http_timeout_ms);
  if (!resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "fetch_all_mids failed: " +
            (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
  }
  auto parsed = parse_mids_json(resp.body);
  if (!parsed.has_value()) return parsed.error();
  const core::Nanos now_ns = clock_.now_ns();
  {
    std::lock_guard<std::mutex> lock(mids_mu_);
    for (const auto& [coin, px] : *parsed) {
      last_mids_[coin] = MidSample{px, now_ns};
    }
  }
  return parsed;
}

void HyperliquidExecutor::update_mid(std::string_view coin,
                                     core::Price mid_micro,
                                     core::Nanos at_ns) {
  if (coin.empty() || mid_micro <= 0) return;
  const core::Nanos ts = (at_ns > 0) ? at_ns : clock_.now_ns();
  std::lock_guard<std::mutex> lock(mids_mu_);
  last_mids_[std::string(coin)] = MidSample{mid_micro, ts};
}

core::Result<ClearinghouseSummary> HyperliquidExecutor::fetch_clearinghouse_state(
    account::Account& mirror) {
  nlohmann::ordered_json req;
  req["type"] = "clearinghouseState";
  req["user"] = user_address_;

  const HttpResponse resp = http_.post_json(info_url_, req.dump(), cfg_.http_timeout_ms);
  if (!resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "fetch_clearinghouse_state failed: " +
            (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(resp.body);
  } catch (const std::exception& e) {
    return core::make_error(core::Error::Code::ParseError,
                            std::string("clearinghouseState json parse failed: ") + e.what());
  }
  if (!j.is_object() || !j.contains("marginSummary") || !j["marginSummary"].is_object()) {
    return core::make_error(core::Error::Code::ParseError,
                            "clearinghouseState missing marginSummary");
  }

  const auto& ms = j["marginSummary"];
  auto acct_val = parse_hl_money(json_string_field(ms, "accountValue"));
  if (!acct_val.has_value()) {
    return core::make_error(core::Error::Code::ParseError,
                            "invalid marginSummary.accountValue: " + acct_val.error().message);
  }

  core::Money withdrawable = 0;
  if (const std::string w = json_string_field(j, "withdrawable"); !w.empty()) {
    if (auto pw = parse_hl_money(w); pw.has_value()) withdrawable = *pw;
  }

  core::Money total_upnl = 0;
  core::Money iso_margin = 0;
  core::Money cross_margin = 0;
  std::vector<account::Position> parsed_positions;

  if (j.contains("assetPositions") && j["assetPositions"].is_array()) {
    for (const auto& ap : j["assetPositions"]) {
      if (!ap.is_object() || !ap.contains("position") || !ap["position"].is_object()) continue;
      const auto& p = ap["position"];
      const std::string coin = json_string_field(p, "coin");
      if (coin.empty()) continue;

      auto szi = parse_hl_qty(json_string_field(p, "szi"));
      if (!szi.has_value() || *szi == 0) continue;

      account::Position pos;
      pos.id.value = "hl-" + coin;
      pos.asset.base = coin;
      pos.side = (*szi > 0) ? core::PositionSide::Long : core::PositionSide::Short;
      pos.quantity = (*szi > 0) ? *szi : -(*szi);

      if (auto ep = parse_hl_price(json_string_field(p, "entryPx")); ep.has_value()) {
        pos.entry_price = *ep;
      }
      pos.mark_price = pos.entry_price;
      if (auto up = parse_hl_money(json_string_field(p, "unrealizedPnl")); up.has_value()) {
        pos.unrealized_pnl = *up;
      }
      if (auto mu = parse_hl_money(json_string_field(p, "marginUsed")); mu.has_value()) {
        pos.margin_used = *mu;
      }

      bool is_isolated = false;
      if (p.contains("leverage") && p["leverage"].is_object()) {
        is_isolated = (json_string_field(p["leverage"], "type") == "isolated");
      }
      if (is_isolated) {
        iso_margin += pos.margin_used;
      } else {
        cross_margin += pos.margin_used;
      }
      total_upnl += pos.unrealized_pnl;
      parsed_positions.push_back(std::move(pos));
    }
  }

  // Stamp live marks only for actually open positions (avoids cloning 200+ mids when flat).
  if (!parsed_positions.empty()) {
    std::lock_guard<std::mutex> lock(mids_mu_);
    for (auto& pos : parsed_positions) {
      if (const auto mit = last_mids_.find(pos.asset.base);
          mit != last_mids_.end() && mit->second.price_micro > 0) {
        pos.mark_price = mit->second.price_micro;
      }
    }
  }

  // Account::equity() == balance + total_upnl + isolated_margin.
  // Solve balance so Account::equity() matches Hyperliquid's authoritative accountValue exactly.
  const core::Money balance = *acct_val - total_upnl - iso_margin;
  const core::Money new_hwm = std::max(mirror.high_water_mark(), *acct_val);

  mirror.set_id(core::AccountId{user_address_});
  mirror.clear_positions();
  for (auto& pos : parsed_positions) {
    mirror.upsert_position(std::move(pos));
  }
  mirror.apply_account_update(balance, total_upnl, iso_margin, cross_margin, new_hwm);

  return ClearinghouseSummary{
      .account_value_micro = *acct_val,
      .withdrawable_micro = withdrawable,
      .total_margin_used_micro = iso_margin + cross_margin,
      .total_upnl_micro = total_upnl,
      .open_positions = parsed_positions.size(),
  };
}

core::Result<std::vector<HlCancelWire>> HyperliquidExecutor::fetch_open_orders() {
  nlohmann::ordered_json req;
  req["type"] = "openOrders";
  req["user"] = user_address_;

  const HttpResponse resp = http_.post_json(info_url_, req.dump(), cfg_.http_timeout_ms);
  if (!resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "fetch_open_orders failed: " +
            (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(resp.body);
  } catch (const std::exception& e) {
    return core::make_error(core::Error::Code::ParseError,
                            std::string("openOrders json parse failed: ") + e.what());
  }
  if (!j.is_array()) {
    return core::make_error(core::Error::Code::ParseError, "openOrders response is not an array");
  }

  if (meta_count() == 0 && !j.empty()) {
    (void)refresh_meta();
  }

  std::vector<HlCancelWire> cancels;
  cancels.reserve(j.size());
  for (const auto& item : j) {
    if (!item.is_object()) continue;
    const std::string coin = json_string_field(item, "coin");
    if (coin.empty() || !item.contains("oid") || !item["oid"].is_number_unsigned()) continue;
    const auto meta = asset_meta(coin);
    if (!meta.has_value()) continue;
    cancels.push_back(HlCancelWire{
        .asset = meta->asset_index,
        .oid = item["oid"].get<std::uint64_t>(),
    });
  }
  return cancels;
}

core::Result<std::vector<HlOpenOrder>> HyperliquidExecutor::fetch_open_orders_detailed() {
  nlohmann::ordered_json req;
  req["type"] = "frontendOpenOrders";
  req["user"] = user_address_;

  const HttpResponse resp = http_.post_json(info_url_, req.dump(), cfg_.http_timeout_ms);
  if (!resp.ok()) {
    return core::make_error(
        core::Error::Code::NetworkError,
        "fetch_open_orders_detailed failed: " +
            (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(resp.body);
  } catch (const std::exception& e) {
    return core::make_error(core::Error::Code::ParseError,
                            std::string("frontendOpenOrders json parse failed: ") + e.what());
  }
  if (!j.is_array()) {
    return core::make_error(core::Error::Code::ParseError,
                            "frontendOpenOrders response is not an array");
  }
  if (meta_count() == 0 && !j.empty()) {
    (void)refresh_meta();
  }

  std::vector<HlOpenOrder> out;
  out.reserve(j.size());
  for (const auto& item : j) {
    if (!item.is_object()) continue;
    const std::string coin = json_string_field(item, "coin");
    if (coin.empty() || !item.contains("oid") || !item["oid"].is_number_unsigned()) continue;
    HlOpenOrder o;
    o.coin = coin;
    if (const auto m = asset_meta(coin); m.has_value()) o.asset = m->asset_index;
    o.oid = item["oid"].get<std::uint64_t>();
    const std::string side = json_string_field(item, "side");
    o.is_buy = (side == "B" || side == "buy");
    o.reduce_only = item.value("reduceOnly", false);
    o.is_trigger = item.value("isTrigger", false);
    o.order_type = json_string_field(item, "orderType");
    if (const auto lp = parse_hl_price(json_string_field(item, "limitPx")); lp.has_value()) {
      o.limit_px_micro = *lp;
    }
    if (const auto tp = parse_hl_price(json_string_field(item, "triggerPx")); tp.has_value()) {
      o.trigger_px_micro = *tp;
    }
    if (const auto sz = parse_hl_qty(json_string_field(item, "sz")); sz.has_value()) {
      o.size_nano = *sz;
    }
    o.cloid = json_string_field(item, "cloid");
    out.push_back(std::move(o));
  }
  return out;
}

core::Result<std::uint64_t> HyperliquidExecutor::amend_stop_loss(
    std::string_view asset_base,
    core::PositionSide side,
    core::Qty quantity_nano,
    core::Price new_stop_micro,
    std::optional<std::uint64_t> known_sl_oid,
    std::string_view sl_cloid) {
  if (asset_base.empty() || quantity_nano <= 0 || new_stop_micro <= 0) {
    return core::make_error(core::Error::Code::ParseError,
                            "amend_stop_loss requires positive qty and stop price");
  }
  auto meta = resolve_asset_(asset_base);
  if (!meta.has_value()) return meta.error();

  const std::string sz_str = format_hl_size(quantity_nano, meta->sz_decimals);
  if (sz_str == "0") {
    return core::make_error(core::Error::Code::ParseError,
                            "amend_stop_loss size truncated to zero");
  }
  const core::Qty wire_qty_nano = parse_hl_qty(sz_str).value_or(quantity_nano);
  const bool exit_is_buy = (side == core::PositionSide::Short);

  HlOrderWire sl;
  sl.asset = meta->asset_index;
  sl.is_buy = exit_is_buy;
  const core::Price sl_limit =
      apply_slippage_bps(new_stop_micro, cfg_.sl_slippage_bps, exit_is_buy);
  sl.price = format_hl_price(sl_limit, meta->sz_decimals, /*round_up=*/exit_is_buy);
  sl.size = sz_str;
  sl.reduce_only = true;
  sl.is_trigger = true;
  sl.trigger_is_market = true;
  sl.trigger_px = format_hl_price(new_stop_micro, meta->sz_decimals, /*round_up=*/exit_is_buy);
  sl.tpsl = "sl";
  if (!sl_cloid.empty()) {
    sl.cloid = std::string(sl_cloid);
  }

  std::uint64_t target_oid = known_sl_oid.value_or(0);
  if (target_oid == 0) {
    if (auto open = fetch_open_orders_detailed(); open.has_value()) {
      for (const auto& o : *open) {
        if (o.coin != asset_base || !o.reduce_only || !o.is_trigger) continue;
        const bool looks_like_stop =
            (o.order_type.find("Stop") != std::string::npos) ||
            (o.order_type.find("stop") != std::string::npos) ||
            (o.order_type.empty() && o.is_buy == exit_is_buy);
        if (looks_like_stop) {
          target_oid = o.oid;
          break;
        }
      }
    }
  }

  if (target_oid > 0) {
    const auto action_mp = pack_modify_action(target_oid, sl);
    const std::uint64_t nonce = next_nonce_ms();
    auto sig = signer_.sign_l1_action(action_mp, nonce, cfg_.mainnet, vault_bytes_);
    if (!sig.has_value()) return sig.error();

    nlohmann::ordered_json action_j;
    action_j["type"] = "modify";
    action_j["oid"] = target_oid;
    action_j["order"] = order_wire_to_json(sl);
    const std::string body =
        build_exchange_envelope(std::move(action_j), nonce, *sig, vault_hex_).dump();

    if (cfg_.dry_run) {
      QUICKTRADE_LOG_INFO("hyperliquid dry_run modify SL {} oid={} triggerPx={} (nonce={}): {}",
                          asset_base, target_oid, sl.trigger_px, nonce, body);
      return target_oid;
    }

    const HttpResponse resp = http_.post_json(exchange_url_, body, cfg_.http_timeout_ms);
    if (!resp.ok()) {
      return core::make_error(
          core::Error::Code::NetworkError,
          "modify SL failed: " +
              (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error));
    }

    try {
      const auto rj = nlohmann::json::parse(resp.body);
      if (json_string_field(rj, "status") == "ok") {
        // Check if nested response.data.statuses[0] carries a new resting oid or error.
        if (rj.contains("response") && rj["response"].is_object() &&
            rj["response"].contains("data") && rj["response"]["data"].is_object() &&
            rj["response"]["data"].contains("statuses") &&
            rj["response"]["data"]["statuses"].is_array() &&
            !rj["response"]["data"]["statuses"].empty()) {
          const auto& st0 = rj["response"]["data"]["statuses"][0];
          if (st0.is_object() && st0.contains("resting") && st0["resting"].is_object() &&
              st0["resting"].contains("oid") && st0["resting"]["oid"].is_number_unsigned()) {
            return st0["resting"]["oid"].get<std::uint64_t>();
          }
          if (st0.is_object() && st0.contains("error")) {
            QUICKTRADE_LOG_WARN("hyperliquid modify SL {} oid={} rejected ({}); falling back to fresh positionTpsl",
                                asset_base, target_oid, json_string_field(st0, "error"));
            target_oid = 0;  // fall through to place fresh protective SL
          } else {
            return target_oid;
          }
        } else {
          return target_oid;
        }
      } else {
        QUICKTRADE_LOG_WARN("hyperliquid modify SL {} returned non-ok ({}); falling back to fresh positionTpsl",
                            asset_base, resp.body);
        target_oid = 0;
      }
    } catch (const std::exception& e) {
      return core::make_error(core::Error::Code::ParseError,
                              std::string("modify SL response parse error: ") + e.what());
    }
  }

  // Fallback when no resting SL oid exists yet: place a fresh reduce-only trigger stop.
  const auto rep = submit_orders_({sl}, "positionTpsl", "", "", wire_qty_nano);
  if (rep.status == schemas::v1::ExecutionStatusV1::Accepted ||
      rep.status == schemas::v1::ExecutionStatusV1::Filled ||
      rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled) {
    // Parse "resting oid=..." if present.
    const std::string_view prefix = "resting oid=";
    if (rep.detail.rfind(prefix, 0) == 0) {
      try {
        return std::stoull(rep.detail.substr(prefix.size()));
      } catch (const std::exception&) {
      }
    }
    return std::uint64_t{0};
  }
  return core::make_error(core::Error::Code::NetworkError,
                          "fallback SL placement failed: " + rep.detail);
}

core::Result<AssetMeta> HyperliquidExecutor::resolve_asset_(std::string_view coin) {
  if (auto m = asset_meta(coin); m.has_value()) return *m;
  auto refreshed = refresh_meta();
  if (!refreshed.has_value()) return refreshed.error();
  if (auto m = asset_meta(coin); m.has_value()) return *m;
  return core::make_error(core::Error::Code::NotFound,
                          "asset not found in Hyperliquid meta: " + std::string(coin));
}

schemas::v1::ExecutionReportV1 HyperliquidExecutor::submit_orders_(
    const std::vector<HlOrderWire>& orders,
    std::string_view grouping,
    std::string_view command_uuid,
    std::string_view intent_uuid,
    core::Qty expected_wire_qty_nano) {
  using namespace schemas::v1;
  ExecutionReportV1 rep;
  rep.command_uuid = std::string(command_uuid);
  rep.intent_uuid = std::string(intent_uuid);
  rep.at_ns = clock_.now_ns();

  const auto action_mp = pack_order_action(orders, grouping);
  const std::uint64_t nonce = next_nonce_ms();
  auto sig = signer_.sign_l1_action(action_mp, nonce, cfg_.mainnet, vault_bytes_);
  if (!sig.has_value()) {
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = "L1 signing failed: " + sig.error().message;
    return rep;
  }

  nlohmann::ordered_json action_j;
  action_j["type"] = "order";
  nlohmann::ordered_json orders_j = nlohmann::ordered_json::array();
  for (const auto& o : orders) orders_j.push_back(order_wire_to_json(o));
  action_j["orders"] = std::move(orders_j);
  action_j["grouping"] = std::string(grouping);

  const std::string body =
      build_exchange_envelope(std::move(action_j), nonce, *sig, vault_hex_).dump();

  if (cfg_.dry_run) {
    QUICKTRADE_LOG_INFO("hyperliquid dry_run order ({} leg(s), grouping={}, nonce={}): {}",
                   orders.size(), grouping, nonce, body);
    rep.status = ExecutionStatusV1::Accepted;
    rep.detail = "dry_run";
    return rep;
  }

  const HttpResponse resp = http_.post_json(exchange_url_, body, cfg_.http_timeout_ms);
  if (!resp.ok()) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error;
    return rep;
  }

  nlohmann::json rj;
  try {
    rj = nlohmann::json::parse(resp.body);
  } catch (const std::exception& e) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = std::string("exchange response parse error: ") + e.what();
    return rep;
  }

  if (json_string_field(rj, "status") != "ok") {
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = rj.contains("response") ? rj["response"].dump() : resp.body;
    return rep;
  }

  if (!rj.contains("response") || !rj["response"].is_object() ||
      !rj["response"].contains("data") || !rj["response"]["data"].is_object() ||
      !rj["response"]["data"].contains("statuses") ||
      !rj["response"]["data"]["statuses"].is_array() ||
      rj["response"]["data"]["statuses"].empty()) {
    rep.status = ExecutionStatusV1::Accepted;
    rep.detail = "ok (no statuses array)";
    return rep;
  }

  const auto& st0 = rj["response"]["data"]["statuses"][0];
  if (st0.is_object() && st0.contains("filled") && st0["filled"].is_object()) {
    const auto& f = st0["filled"];
    if (auto sz = parse_hl_qty(json_string_field(f, "totalSz")); sz.has_value()) {
      rep.filled_quantity_nano = *sz;
    }
    if (auto px = parse_hl_price(json_string_field(f, "avgPx")); px.has_value()) {
      rep.average_fill_price_micro = *px;
    }
    const bool full = (expected_wire_qty_nano <= 0) ||
                      (rep.filled_quantity_nano >= expected_wire_qty_nano);
    rep.status = full ? ExecutionStatusV1::Filled : ExecutionStatusV1::PartiallyFilled;
    rep.detail = "oid=" + json_string_field(f, "oid");
    return rep;
  }
  if (st0.is_object() && st0.contains("resting") && st0["resting"].is_object()) {
    rep.status = ExecutionStatusV1::Accepted;
    rep.detail = "resting oid=" + json_string_field(st0["resting"], "oid");
    return rep;
  }
  if (st0.is_object() && st0.contains("error")) {
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = json_string_field(st0, "error");
    return rep;
  }

  rep.status = ExecutionStatusV1::Accepted;
  rep.detail = st0.dump();
  return rep;
}

schemas::v1::ExecutionReportV1 HyperliquidExecutor::place(
    const schemas::v1::OrderCommandV1& cmd) {
  using namespace schemas::v1;
  auto meta = resolve_asset_(cmd.asset_base);
  if (!meta.has_value()) {
    ExecutionReportV1 rep;
    rep.command_uuid = cmd.command_uuid;
    rep.intent_uuid = cmd.intent_uuid;
    rep.status = (meta.error().code == core::Error::Code::NetworkError)
                     ? ExecutionStatusV1::NetworkError
                     : ExecutionStatusV1::Cancelled;
    rep.detail = meta.error().message;
    rep.at_ns = clock_.now_ns();
    return rep;
  }

  const std::string sz_str = format_hl_size(cmd.quantity_nano, meta->sz_decimals);
  if (sz_str == "0") {
    ExecutionReportV1 rep;
    rep.command_uuid = cmd.command_uuid;
    rep.intent_uuid = cmd.intent_uuid;
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = "size truncated to zero for szDecimals=" + std::to_string(meta->sz_decimals);
    rep.at_ns = clock_.now_ns();
    return rep;
  }
  const core::Qty wire_qty_nano = parse_hl_qty(sz_str).value_or(cmd.quantity_nano);

  const bool is_buy = (cmd.entry_side == "buy");
  const core::Price entry_px_micro =
      apply_slippage_bps(cmd.entry_limit_price_micro, cmd.max_slippage_bps, is_buy);

  std::vector<HlOrderWire> orders;
  orders.reserve(3);

  HlOrderWire entry;
  entry.asset = meta->asset_index;
  entry.is_buy = is_buy;
  entry.price = format_hl_price(entry_px_micro, meta->sz_decimals, /*round_up=*/is_buy);
  entry.size = sz_str;
  entry.reduce_only = false;
  entry.is_trigger = false;
  entry.tif = "Ioc";
  if (!cmd.entry_intent_id.empty()) {
    entry.cloid = cloid_from_id(cmd.entry_intent_id);
  }
  orders.push_back(std::move(entry));

  // Optional atomic normalTpsl bracket legs (reduce-only trigger market orders).
  const bool exit_is_buy = !is_buy;
  if (cmd.stop_trigger_price_micro.has_value() && *cmd.stop_trigger_price_micro > 0) {
    HlOrderWire sl;
    sl.asset = meta->asset_index;
    sl.is_buy = exit_is_buy;
    const core::Price sl_limit =
        apply_slippage_bps(*cmd.stop_trigger_price_micro, cfg_.sl_slippage_bps, exit_is_buy);
    sl.price = format_hl_price(sl_limit, meta->sz_decimals, /*round_up=*/exit_is_buy);
    sl.size = sz_str;
    sl.reduce_only = true;
    sl.is_trigger = true;
    sl.trigger_is_market = true;
    sl.trigger_px =
        format_hl_price(*cmd.stop_trigger_price_micro, meta->sz_decimals, /*round_up=*/exit_is_buy);
    sl.tpsl = "sl";
    if (cmd.stop_intent_id.has_value() && !cmd.stop_intent_id->empty()) {
      sl.cloid = cloid_from_id(*cmd.stop_intent_id);
    }
    orders.push_back(std::move(sl));
  }

  if (cmd.tp_price_micro.has_value() && *cmd.tp_price_micro > 0) {
    HlOrderWire tp;
    tp.asset = meta->asset_index;
    tp.is_buy = exit_is_buy;
    const core::Price tp_limit =
        apply_slippage_bps(*cmd.tp_price_micro, cfg_.close_slippage_bps, exit_is_buy);
    tp.price = format_hl_price(tp_limit, meta->sz_decimals, /*round_up=*/exit_is_buy);
    tp.size = sz_str;
    tp.reduce_only = true;
    tp.is_trigger = true;
    tp.trigger_is_market = true;
    tp.trigger_px =
        format_hl_price(*cmd.tp_price_micro, meta->sz_decimals, /*round_up=*/is_buy);
    tp.tpsl = "tp";
    if (cmd.tp_intent_id.has_value() && !cmd.tp_intent_id->empty()) {
      tp.cloid = cloid_from_id(*cmd.tp_intent_id);
    }
    orders.push_back(std::move(tp));
  }

  const std::string_view grouping = (orders.size() > 1) ? "normalTpsl" : "na";
  return submit_orders_(orders, grouping, cmd.command_uuid, cmd.intent_uuid, wire_qty_nano);
}

schemas::v1::ExecutionReportV1 HyperliquidExecutor::cancel_all() {
  using namespace schemas::v1;
  ExecutionReportV1 rep;
  rep.at_ns = clock_.now_ns();

  auto open = fetch_open_orders();
  if (!open.has_value()) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = open.error().message;
    return rep;
  }
  if (open->empty()) {
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = "no open orders";
    return rep;
  }

  const auto action_mp = pack_cancel_action(*open);
  const std::uint64_t nonce = next_nonce_ms();
  auto sig = signer_.sign_l1_action(action_mp, nonce, cfg_.mainnet, vault_bytes_);
  if (!sig.has_value()) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = "cancel signing failed: " + sig.error().message;
    return rep;
  }

  nlohmann::ordered_json action_j;
  action_j["type"] = "cancel";
  nlohmann::ordered_json cancels_j = nlohmann::ordered_json::array();
  for (const auto& c : *open) {
    nlohmann::ordered_json cj;
    cj["a"] = c.asset;
    cj["o"] = c.oid;
    cancels_j.push_back(std::move(cj));
  }
  action_j["cancels"] = std::move(cancels_j);

  const std::string body =
      build_exchange_envelope(std::move(action_j), nonce, *sig, vault_hex_).dump();

  if (cfg_.dry_run) {
    QUICKTRADE_LOG_INFO("hyperliquid dry_run cancel_all ({} order(s), nonce={}): {}",
                   open->size(), nonce, body);
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = "dry_run cancel_all (" + std::to_string(open->size()) + ")";
    return rep;
  }

  const HttpResponse resp = http_.post_json(exchange_url_, body, cfg_.http_timeout_ms);
  if (!resp.ok()) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error;
    return rep;
  }

  try {
    const auto rj = nlohmann::json::parse(resp.body);
    if (json_string_field(rj, "status") == "ok") {
      rep.status = ExecutionStatusV1::Cancelled;
      rep.detail = "cancelled " + std::to_string(open->size()) + " order(s)";
      return rep;
    }
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = rj.contains("response") ? rj["response"].dump() : resp.body;
  } catch (const std::exception& e) {
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = std::string("cancel response parse error: ") + e.what();
  }
  return rep;
}

schemas::v1::ExecutionReportV1 HyperliquidExecutor::close(const std::string& asset_base,
                                                          const std::string& position_side,
                                                          core::Qty quantity_nano) {
  using namespace schemas::v1;
  auto meta = resolve_asset_(asset_base);
  if (!meta.has_value()) {
    ExecutionReportV1 rep;
    rep.status = (meta.error().code == core::Error::Code::NetworkError)
                     ? ExecutionStatusV1::NetworkError
                     : ExecutionStatusV1::Cancelled;
    rep.detail = meta.error().message;
    rep.at_ns = clock_.now_ns();
    return rep;
  }

  const std::string sz_str = format_hl_size(quantity_nano, meta->sz_decimals);
  if (sz_str == "0") {
    ExecutionReportV1 rep;
    rep.status = ExecutionStatusV1::Cancelled;
    rep.detail = "close size truncated to zero";
    rep.at_ns = clock_.now_ns();
    return rep;
  }
  const core::Qty wire_qty_nano = parse_hl_qty(sz_str).value_or(quantity_nano);

  constexpr core::Nanos kMaxCloseMidAgeNs = 5'000'000'000LL;
  const core::Nanos now_ns = clock_.now_ns();
  core::Price mark = 0;
  core::Nanos mid_at_ns = 0;
  {
    std::lock_guard<std::mutex> lock(mids_mu_);
    if (const auto it = last_mids_.find(asset_base); it != last_mids_.end()) {
      mark = it->second.price_micro;
      mid_at_ns = it->second.at_ns;
    }
  }
  const bool mid_stale = (mid_at_ns > 0 && now_ns > mid_at_ns &&
                          (now_ns - mid_at_ns) > kMaxCloseMidAgeNs);
  if (mark <= 0 || mid_stale) {
    auto mids = fetch_all_mids();
    if (mids.has_value()) {
      if (const auto it = mids->find(asset_base); it != mids->end()) {
        mark = it->second;
      }
    } else if (mark <= 0) {
      ExecutionReportV1 rep;
      rep.status = ExecutionStatusV1::NetworkError;
      rep.detail = "close failed to fetch mark: " + mids.error().message;
      rep.at_ns = now_ns;
      return rep;
    } else {
      QUICKTRADE_LOG_WARN("close({}) stale-mid refresh failed ({}); falling back to cached mark",
                          asset_base, mids.error().message);
    }
  }
  if (mark <= 0) {
    ExecutionReportV1 rep;
    rep.status = ExecutionStatusV1::NetworkError;
    rep.detail = "no mark price available to close " + asset_base;
    rep.at_ns = clock_.now_ns();
    return rep;
  }

  const bool is_buy = (position_side == "short");
  const core::Price close_px = apply_slippage_bps(mark, cfg_.close_slippage_bps, is_buy);

  HlOrderWire wire;
  wire.asset = meta->asset_index;
  wire.is_buy = is_buy;
  wire.price = format_hl_price(close_px, meta->sz_decimals, /*round_up=*/is_buy);
  wire.size = sz_str;
  wire.reduce_only = true;
  wire.is_trigger = false;
  wire.tif = "Ioc";
  return submit_orders_({wire}, "na", /*command_uuid=*/"", /*intent_uuid=*/"", wire_qty_nano);
}

}  // namespace quicktrade::venue
