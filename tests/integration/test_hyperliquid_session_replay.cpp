// End-to-end deterministic live-venue replay suite driving the REAL production
// venue::HyperliquidSession (RiskEngine -> OrderManager -> Journal -> TrailingStopTracker ->
// HyperliquidExecutor -> HyperliquidWsFeed) against an in-process mock Hyperliquid L1 venue.
// Zero live network I/O; verifies cryptographic L1 signing, WAL crash recovery, orphan order
// sweeps, live trailing-stop amendments, WS disconnect/silence BLIND recovery, stale-mid
// kill-switch flattening, manual emergency kill, and REST fallback outage recovery.

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/strategy/strategy.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_session.h"
#include "quicktrade/venue/ws_client.h"

namespace {

using namespace quicktrade;
using namespace quicktrade::venue;

// Well-known Hardhat/Anvil test key #0 (never use with real funds).
constexpr const char* kTestPrivKey =
    "ac0974bec39a17e36ba4a6b4d238ff944bacb478cbed5efcae784d7bf4f2ff80";
constexpr const char* kTestAddress = "0xf39fd6e51aad88f6f4ce6ab8827279cfffb92266";

// Thread-safe atomic fake clock for multi-threaded WS feed + session replay.
class AtomicFakeClock final : public core::Clock {
 public:
  explicit AtomicFakeClock(core::Nanos initial_ns) noexcept : now_ns_(initial_ns) {}

  core::Nanos now_ns() const noexcept override {
    return now_ns_.load(std::memory_order_acquire);
  }
  void set(core::Nanos ns) noexcept { now_ns_.store(ns, std::memory_order_release); }
  void advance(core::Nanos delta_ns) noexcept {
    now_ns_.fetch_add(delta_ns, std::memory_order_acq_rel);
  }

 private:
  std::atomic<core::Nanos> now_ns_;
};

// Unique per-test SQLite WAL file cleaned up automatically (safe under parallel ctest).
struct ScopedTempDb {
  std::string path;

  explicit ScopedTempDb(std::string_view tag) {
    static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
    const auto pid = static_cast<std::uint64_t>(_getpid());
#else
    const auto pid = static_cast<std::uint64_t>(getpid());
#endif
    const auto seq = counter.fetch_add(1, std::memory_order_relaxed);
    const auto dir = std::filesystem::temp_directory_path();
    path = (dir / ("qt_hl_replay_" + std::string(tag) + "_" + std::to_string(pid) + "_" +
                   std::to_string(seq) + ".db"))
               .string();
    cleanup_();
  }

  ~ScopedTempDb() { cleanup_(); }

  ScopedTempDb(const ScopedTempDb&) = delete;
  ScopedTempDb& operator=(const ScopedTempDb&) = delete;

 private:
  void cleanup_() const {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path + "-wal", ec);
    std::filesystem::remove(path + "-shm", ec);
  }
};

// Scripted deterministic strategy that emits a single OpenLong intent once price meets a predicate.
class OneShotLongStrategy final : public strategy::Strategy {
 public:
  OneShotLongStrategy(std::string asset, core::Price stop_offset_micro, core::Price tp_offset_micro,
                      core::Qty qty_nano, std::function<bool(core::Price)> trigger_fn = nullptr)
      : asset_(std::move(asset)),
        stop_off_(stop_offset_micro),
        tp_off_(tp_offset_micro),
        qty_nano_(qty_nano),
        trigger_fn_(std::move(trigger_fn)) {}

  const char* name() const override { return "scripted_oneshot"; }
  bool on_init(const std::string& /*params_path*/) override { return true; }

  std::optional<schemas::v1::IntentV1> on_market(const strategy::MarketSnapshot& snap) override {
    if (emitted_) return std::nullopt;
    const auto* st = snap.find_asset(asset_);
    if (!st || st->mark <= 0) return std::nullopt;
    if (trigger_fn_ && !trigger_fn_(st->mark)) return std::nullopt;
    emitted_ = true;
    schemas::v1::IntentV1 i;
    i.strategy_name = name();
    i.kind = schemas::v1::IntentKindV1::OpenLong;
    i.asset_base = asset_;
    i.quantity_nano = qty_nano_;
    i.suggested_entry_price_micro = st->mark;
    i.stop_loss_price_micro = st->mark - stop_off_;
    if (tp_off_ > 0) i.take_profit_price_micro = st->mark + tp_off_;
    i.emitted_at_ns = snap.at_ns;
    return i;
  }

  void on_fill(const schemas::v1::FillV1& f) override { fills_notified.push_back(f); }

  std::vector<schemas::v1::FillV1> fills_notified;

 private:
  std::string asset_;
  core::Price stop_off_;
  core::Price tp_off_;
  core::Qty qty_nano_;
  std::function<bool(core::Price)> trigger_fn_;
  bool emitted_{false};
};

// Always-wants-to-enter strategy used to prove BLIND state strictly blocks entries.
class AlwaysLongStrategy final : public strategy::Strategy {
 public:
  explicit AlwaysLongStrategy(std::string asset) : asset_(std::move(asset)) {}
  const char* name() const override { return "always_long"; }
  bool on_init(const std::string& /*params_path*/) override { return true; }

  std::optional<schemas::v1::IntentV1> on_market(const strategy::MarketSnapshot& snap) override {
    const auto* st = snap.find_asset(asset_);
    if (!st || st->mark <= 0) return std::nullopt;
    schemas::v1::IntentV1 i;
    i.strategy_name = name();
    i.kind = schemas::v1::IntentKindV1::OpenLong;
    i.asset_base = asset_;
    i.quantity_nano = 10'000'000LL;
    i.suggested_entry_price_micro = st->mark;
    i.stop_loss_price_micro = st->mark - 1'000LL * core::kMicroPerUnit;
    i.emitted_at_ns = snap.at_ns;
    return i;
  }

 private:
  std::string asset_;
};

// In-process mock Hyperliquid L1 exchange implementing both HttpTransport and WsTransport.
class SimulatedHyperliquidVenue final : public HttpTransport, public WsTransport {
 public:
  struct MockPosition {
    std::string coin;
    std::string szi;  // positive long, negative short
    std::string entry_px;
    std::string margin_used{"300.0"};
    std::string upnl{"0.0"};
  };

  struct MockOpenOrder {
    std::string coin;
    std::uint64_t oid{0};
    std::string cloid;
    std::string side{"A"};
    bool reduce_only{true};
    bool is_trigger{true};
    std::string order_type{"Stop Market"};
    std::string trigger_px{"59000.0"};
    std::string limit_px{"58410.0"};
    std::string sz{"0.01"};
  };

  struct ScriptedWsStep {
    std::function<bool()> wait_until;    // optional predicate polled while holding mu
    std::function<void()> before_emit;   // optional state/clock mutation right before emit
    WsPollResult result;
  };

  struct RecordedExchangeAction {
    std::string type;
    nlohmann::json payload;
  };

  mutable std::mutex mu;
  std::condition_variable cv;

  // Clearinghouse / market state.
  std::string account_value{"10000.0"};
  std::map<std::string, std::string> mids{{"BTC", "60000.0"}, {"ETH", "3000.0"}};
  std::vector<MockPosition> positions;
  std::vector<MockOpenOrder> open_orders;
  std::uint64_t next_oid{6001};

  // Fault injection counters (REST).
  int fail_all_mids_remaining{0};
  int all_mids_calls{0};
  int clearinghouse_calls{0};
  std::atomic<int> clearinghouse_calls_atomic{0};
  int frontend_open_orders_calls{0};

  // Recorded /exchange actions.
  std::vector<RecordedExchangeAction> exchange_actions;
  std::function<void(const std::string& action_type)> on_exchange_post;
  std::string last_sl_cloid;
  std::uint64_t last_sl_oid{0};
  std::uint64_t last_entry_oid{0};

  // Scripted WebSocket queue.
  std::deque<ScriptedWsStep> ws_steps;
  std::atomic<bool> ws_connected{false};
  int ws_connect_count{0};

  // --- HttpTransport ---
  HttpResponse post_json(std::string_view url,
                         std::string_view body,
                         long /*timeout_ms*/) override {
    std::lock_guard<std::mutex> lock(mu);
    const auto j = nlohmann::json::parse(body);

    if (url.ends_with("/info")) {
      const std::string type = j.value("type", "");
      if (type == "meta") {
        return {200,
                R"({"universe":[{"name":"BTC","szDecimals":5,"maxLeverage":50},{"name":"ETH","szDecimals":4,"maxLeverage":50}]})",
                ""};
      }
      if (type == "allMids") {
        ++all_mids_calls;
        if (fail_all_mids_remaining > 0) {
          --fail_all_mids_remaining;
          return {503, "", "simulated allMids 503"};
        }
        nlohmann::json m = nlohmann::json::object();
        for (const auto& [k, v] : mids) m[k] = v;
        return {200, m.dump(), ""};
      }
      if (type == "clearinghouseState") {
        ++clearinghouse_calls;
        clearinghouse_calls_atomic.fetch_add(1, std::memory_order_release);
        nlohmann::json ap = nlohmann::json::array();
        for (const auto& p : positions) {
          ap.push_back({{"position",
                         {{"coin", p.coin},
                          {"szi", p.szi},
                          {"entryPx", p.entry_px},
                          {"unrealizedPnl", p.upnl},
                          {"marginUsed", p.margin_used},
                          {"leverage", {{"type", "isolated"}, {"value", 3}}}}}});
        }
        nlohmann::json resp = {
            {"marginSummary", {{"accountValue", account_value}, {"totalMarginUsed", "300.0"}}},
            {"withdrawable", account_value},
            {"assetPositions", std::move(ap)},
        };
        cv.notify_all();
        return {200, resp.dump(), ""};
      }
      if (type == "openOrders") {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& o : open_orders) {
          arr.push_back({{"coin", o.coin}, {"oid", o.oid}});
        }
        return {200, arr.dump(), ""};
      }
      if (type == "frontendOpenOrders") {
        ++frontend_open_orders_calls;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& o : open_orders) {
          arr.push_back({
              {"coin", o.coin},
              {"oid", o.oid},
              {"side", o.side},
              {"sz", o.sz},
              {"limitPx", o.limit_px},
              {"triggerPx", o.trigger_px},
              {"reduceOnly", o.reduce_only},
              {"isTrigger", o.is_trigger},
              {"orderType", o.order_type},
              {"cloid", o.cloid},
          });
        }
        return {200, arr.dump(), ""};
      }
      return {400, R"({"error":"unknown info type"})", ""};
    }

    if (url.ends_with("/exchange")) {
      const std::string atype = j["action"].value("type", "");
      exchange_actions.push_back({atype, j});

      if (atype == "order") {
        const auto& orders = j["action"]["orders"];
        nlohmann::json statuses = nlohmann::json::array();
        for (std::size_t idx = 0; idx < orders.size(); ++idx) {
          const auto& oj = orders[idx];
          const std::uint32_t asset = oj["a"].get<std::uint32_t>();
          const std::string coin = (asset == 1) ? "ETH" : "BTC";
          const bool is_buy = oj["b"].get<bool>();
          const std::string sz = oj["s"].get<std::string>();
          const bool reduce_only = oj["r"].get<bool>();
          const std::string px = oj["p"].get<std::string>();
          const std::string cloid = oj.contains("c") ? oj["c"].get<std::string>() : std::string{};
          const std::uint64_t oid = next_oid++;

          if (oj["t"].contains("limit")) {
            const std::string fill_px = mids.count(coin) ? mids[coin] : px;
            if (!reduce_only) {
              last_entry_oid = oid;
              // Open or update position on mock venue.
              positions.erase(
                  std::remove_if(positions.begin(), positions.end(),
                                 [&](const MockPosition& p) { return p.coin == coin; }),
                  positions.end());
              positions.push_back({coin, is_buy ? sz : ("-" + sz), fill_px, "300.0", "0.0"});
            } else {
              // Reduce-only close removes open position.
              positions.erase(
                  std::remove_if(positions.begin(), positions.end(),
                                 [&](const MockPosition& p) { return p.coin == coin; }),
                  positions.end());
            }
            statuses.push_back({{"filled", {{"totalSz", sz}, {"avgPx", fill_px}, {"oid", oid}}}});
          } else {
            const std::string tpsl = oj["t"]["trigger"].value("tpsl", "sl");
            const std::string trig = oj["t"]["trigger"].value("triggerPx", px);
            MockOpenOrder mo;
            mo.coin = coin;
            mo.oid = oid;
            mo.cloid = cloid;
            mo.side = is_buy ? "B" : "A";
            mo.reduce_only = reduce_only;
            mo.is_trigger = true;
            mo.order_type = (tpsl == "sl") ? "Stop Market" : "Take Profit Market";
            mo.trigger_px = trig;
            mo.limit_px = px;
            mo.sz = sz;
            open_orders.push_back(mo);
            if (tpsl == "sl") {
              last_sl_oid = oid;
              last_sl_cloid = cloid;
            }
            statuses.push_back({{"resting", {{"oid", oid}}}});
          }
        }
        if (on_exchange_post) on_exchange_post(atype);
        cv.notify_all();
        return {200,
                nlohmann::json{{"status", "ok"},
                               {"response", {{"type", "order"}, {"data", {{"statuses", statuses}}}}}}
                    .dump(),
                ""};
      }

      if (atype == "modify") {
        const std::uint64_t target_oid = j["action"]["oid"].get<std::uint64_t>();
        const auto& oj = j["action"]["order"];
        const std::string new_trig = oj["t"]["trigger"].value("triggerPx", "");
        const std::string new_px = oj.value("p", "");
        for (auto& o : open_orders) {
          if (o.oid == target_oid) {
            o.trigger_px = new_trig;
            o.limit_px = new_px;
          }
        }
        cv.notify_all();
        return {200, R"({"status":"ok","response":{"type":"default"}})", ""};
      }

      if (atype == "cancel") {
        open_orders.clear();
        cv.notify_all();
        return {200, R"({"status":"ok","response":{"type":"cancel"}})", ""};
      }
    }
    return {404, "not found", ""};
  }

  // --- WsTransport ---
  core::Result<bool> connect(std::string_view /*url*/, int /*connect_timeout_ms*/) override {
    std::lock_guard<std::mutex> lock(mu);
    ++ws_connect_count;
    ws_connected.store(true, std::memory_order_release);
    cv.notify_all();
    return true;
  }

  core::Result<bool> send_text(std::string_view /*text*/) override {
    if (!ws_connected.load(std::memory_order_acquire)) {
      return core::make_error(core::Error::Code::StateError, "not connected");
    }
    return true;
  }

  WsPollResult poll_message(int timeout_ms) override {
    std::unique_lock<std::mutex> lock(mu);
    if (!ws_steps.empty()) {
      auto& front = ws_steps.front();
      if (front.wait_until && !front.wait_until()) {
        cv.wait_for(lock, std::chrono::milliseconds(std::min(timeout_ms, 5)),
                    [&] { return ws_steps.empty() || !ws_steps.front().wait_until ||
                                 ws_steps.front().wait_until(); });
        if (ws_steps.empty() || (ws_steps.front().wait_until && !ws_steps.front().wait_until())) {
          return {WsPollResult::Status::Timeout, {}, {}};
        }
      }
      ScriptedWsStep step = std::move(ws_steps.front());
      ws_steps.pop_front();
      if (step.before_emit) step.before_emit();
      if (step.result.status == WsPollResult::Status::Closed ||
          step.result.status == WsPollResult::Status::Error) {
        ws_connected.store(false, std::memory_order_release);
      }
      return step.result;
    }
    cv.wait_for(lock, std::chrono::milliseconds(std::min(timeout_ms, 5)));
    return {WsPollResult::Status::Timeout, {}, {}};
  }

  void close() override {
    ws_connected.store(false, std::memory_order_release);
    cv.notify_all();
  }

  bool is_connected() const noexcept override {
    return ws_connected.load(std::memory_order_acquire);
  }
};

config::RuntimeConfig make_test_runtime_cfg() {
  config::RuntimeConfig cfg;
  cfg.rules.initial_balance = core::usdc(10000);
  cfg.rules.profit_target = core::usdc(1000);
  cfg.rules.max_overall_dd = core::usdc(500);
  cfg.rules.max_daily_loss = core::usdc(300);
  cfg.limits.max_risk_per_trade_bps = 200;
  cfg.limits.max_daily_headroom_use_bps = 2500;
  cfg.limits.max_overall_headroom_use_bps = 1000;
  cfg.limits.max_leverage_btc_eth = 3;
  cfg.limits.max_leverage_other_crypto = 2;
  cfg.limits.floating_loss_trip_bps = 7000;
  cfg.limits.daily_loss_trip_bps = 7000;
  cfg.limits.ws_blind_mode_after_ms = 5000;
  cfg.limits.normal_rate_per_min = 600;
  cfg.limits.reserved_rate_per_min = 300;
  cfg.limits.round_trip_cost_bps = 26;
  cfg.limits.breakeven_trigger_r_bps = 12000;
  cfg.limits.trail_distance_r_bps = 12000;
  cfg.limits.max_open_positions = 3;
  cfg.limits.max_portfolio_open_risk_bps = 5000;
  cfg.limits.loss_streak_trigger = 2;
  cfg.limits.loss_streak_cooldown_s = 600;
  cfg.hmac_secret = "replay-hmac-secret";
  return cfg;
}

HyperliquidSessionConfig make_test_session_cfg(const std::string& journal_path,
                                               bool use_ws = true) {
  HyperliquidSessionConfig scfg;
  scfg.mainnet = false;
  scfg.allow_mainnet = false;
  scfg.dry_run = false;
  scfg.use_ws = use_ws;
  scfg.assets = {"BTC"};
  scfg.strategy_name = "scripted_oneshot";
  scfg.journal_path = journal_path;
  scfg.reconcile_ms = 10000;
  scfg.ws_wait_slice_ms = 5;
  scfg.ws_poll_slice_ms = 5;
  scfg.ws_reconnect_min_ms = 10;
  scfg.ws_reconnect_max_ms = 20;
  return scfg;
}

TEST(HyperliquidSessionReplayTest, StartupWalCrashRecoveryAndOrphanOrderSweep) {
  ScopedTempDb db("startup_recovery");
  // Same UTC day: 2026-12-25T10:00:00Z -> boot at 11:00:00Z.
  constexpr core::Nanos kEarlierNs = 1'798'192'800LL * 1'000'000'000LL;
  constexpr core::Nanos kBootNs = kEarlierNs + 3600LL * 1'000'000'000LL;

  const std::string live_ulid = "01JABCDEFGHJKMNPQRSTVWXYZ1";
  const std::string live_cloid = cloid_from_id(live_ulid);
  {
    persist::Journal seed(db.path);
    seed.write_snapshot({kEarlierNs, core::usdc(10150), 0, 0, core::usdc(10150),
                         core::usdc(10200), "daily_reset"});
    seed.record_trade_outcome({"BTC", "long", -core::usdc(25), core::usdc(1), "sl", kEarlierNs + 1000});
    seed.record_trade_outcome({"BTC", "long", -core::usdc(25), core::usdc(1), "sl", kEarlierNs + 2000});
    seed.write_intent({"INTENT_LIVE", "group_live",
                       R"({"entry":")" + live_ulid + R"("})", "pending",
                       kEarlierNs + 3000, std::nullopt});
    seed.write_intent({"INTENT_STALE", "group_stale", R"({"entry":"01JSTALEORDERID00000000000"})",
                       "pending", kEarlierNs + 4000, std::nullopt});
  }

  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  // Flat clearinghouse (0 positions) + 1 orphan open order carrying Hyperliquid's Keccak cloid.
  venue.account_value = "10000.0";
  venue.open_orders.push_back(
      {"BTC", 8888, live_cloid, "A", true, true, "Stop Market", "59000.0", "58410.0", "0.01"});

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};

  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(1'000'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60050.0"}}})", ""},
  });

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto scfg = make_test_session_cfg(db.path, /*use_ws=*/true);
  scfg.max_polls = 1;

  HyperliquidSession session(make_test_runtime_cfg(), scfg, std::move(*signer), venue, &venue,
                             clock);
  session.set_strategy_factory([](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<OneShotLongStrategy>(
        std::string(asset), 1'000LL * core::kMicroPerUnit, 5'000LL * core::kMicroPerUnit,
        10'000'000LL, [](core::Price) { return false; });
  });

  const auto summary = session.run(stop_req, kill_req);
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_EQ(summary.orphan_orders_swept, 1);
  EXPECT_EQ(summary.wal_reconciled_live, 1);
  EXPECT_EQ(summary.wal_abandoned, 1);
  EXPECT_EQ(summary.final_state, app::AppState::Live);

  // Verify orphan order cancel hit /exchange.
  bool saw_cancel = false;
  for (const auto& act : venue.exchange_actions) {
    if (act.type == "cancel") saw_cancel = true;
  }
  EXPECT_TRUE(saw_cancel);

  // Reopen WAL and verify preserved HWM ($10,200), 0 unresolved intents, and divergence event.
  persist::Journal verify_j(db.path);
  const auto rec = verify_j.reconstruct_state(clock.now_ns());
  EXPECT_EQ(rec.max_hwm_micro, core::usdc(10200));
  ASSERT_TRUE(rec.last_daily_reset.has_value());
  EXPECT_EQ(rec.last_daily_reset->equity, core::usdc(10150));
  EXPECT_TRUE(rec.unresolved_intents.empty());
  bool saw_divergence = false;
  for (const auto& ev : verify_j.tail(20)) {
    if (ev.kind == "reconcile_divergence") saw_divergence = true;
  }
  EXPECT_TRUE(saw_divergence);
}

TEST(HyperliquidSessionReplayTest, FullTradeLifecycleEntryTrailingStopAmendAndWalPersistence) {
  ScopedTempDb db("trailing_lifecycle");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  venue.account_value = "10000.0";
  venue.mids["BTC"] = "60000.0";

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};
  std::atomic<int> ticks_observed{0};

  // Step 1: Tick at $60,000 triggers entry long 0.01 BTC (SL=$59,000, TP=$66,000 -> 1R=$1,000).
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(1'000'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60000.0"}}})", ""},
  });
  // Step 2: Once order POST hits /exchange, emit WS orderUpdates (binding SL oid) + userFills
  // with the SAME entry oid (proving fills are NOT double-counted, even across split fills!).
  venue.ws_steps.push_back({
      [&] { return venue.last_sl_oid > 0 && venue.last_entry_oid > 0; },
      [&] {
        clock.advance(100'000'000LL);
        const std::string ou =
            R"({"channel":"orderUpdates","data":[{"order":{"coin":"BTC","side":"A","limitPx":"58410.0","sz":"0.01","origSz":"0.01","oid":)" +
            std::to_string(venue.last_sl_oid) + R"(,"timestamp":1798196401000,"reduceOnly":true,"cloid":")" +
            venue.last_sl_cloid + R"("},"status":"open","statusTimestamp":1798196401100}]})";
        const std::string uf =
            R"({"channel":"userFills","data":{"isSnapshot":false,"fills":[{"coin":"BTC","px":"60000.0","sz":"0.005","side":"B","time":1798196401000,"oid":)" +
            std::to_string(venue.last_entry_oid) + R"(,"tid":9001,"fee":"0.12"},{"coin":"BTC","px":"60000.0","sz":"0.005","side":"B","time":1798196401001,"oid":)" +
            std::to_string(venue.last_entry_oid) + R"(,"tid":9002,"fee":"0.12"}]}})";
        // Push step 3+ right behind these two frames in order.
        std::deque<SimulatedHyperliquidVenue::ScriptedWsStep> rest = std::move(venue.ws_steps);
        venue.ws_steps.clear();
        venue.ws_steps.push_back(
            {nullptr, nullptr, {WsPollResult::Status::Message, ou, ""}});
        venue.ws_steps.push_back(
            {nullptr, nullptr, {WsPollResult::Status::Message, uf, ""}});
        // Rally to +1.25R ($61,250) -> breakeven promotion to $60,156.
        venue.ws_steps.push_back({
            nullptr,
            [&] {
              clock.advance(1'000'000'000LL);
              venue.mids["BTC"] = "61250.0";
            },
            {WsPollResult::Status::Message,
             R"({"channel":"allMids","data":{"mids":{"BTC":"61250.0"}}})", ""},
        });
        // Rally to +2.5R ($62,500) -> 1.2R trail behind $62,500 -> $61,300!
        venue.ws_steps.push_back({
            nullptr,
            [&] {
              clock.advance(1'000'000'000LL);
              venue.mids["BTC"] = "62500.0";
            },
            {WsPollResult::Status::Message,
             R"({"channel":"allMids","data":{"mids":{"BTC":"62500.0"}}})", ""},
        });
        // Pullback to $61,800 -> MUST NEVER widen stop!
        venue.ws_steps.push_back({
            nullptr,
            [&] {
              clock.advance(1'000'000'000LL);
              venue.mids["BTC"] = "61800.0";
            },
            {WsPollResult::Status::Message,
             R"({"channel":"allMids","data":{"mids":{"BTC":"61800.0"}}})", ""},
        });
        for (auto& s : rest) venue.ws_steps.push_back(std::move(s));
      },
      {WsPollResult::Status::Message, R"({"channel":"pong"})", ""},
  });

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto scfg = make_test_session_cfg(db.path, /*use_ws=*/true);
  scfg.max_polls = 4;  // 60000, 61250, 62500, 61800

  HyperliquidSessionCallbacks cbs;
  cbs.on_telemetry = [&](const HyperliquidSessionSnapshot& s) {
    ticks_observed.store(static_cast<int>(s.ticks), std::memory_order_release);
  };

  bool strategy_created = false;
  HyperliquidSession session(make_test_runtime_cfg(), scfg, std::move(*signer), venue, &venue,
                             clock, std::move(cbs));
  session.set_strategy_factory([&](std::string_view, std::string_view, std::string_view asset) {
    strategy_created = true;
    return std::make_unique<OneShotLongStrategy>(
        std::string(asset), 1'000LL * core::kMicroPerUnit, 6'000LL * core::kMicroPerUnit,
        10'000'000LL);
  });

  const auto summary = session.run(stop_req, kill_req);
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_EQ(summary.ticks_processed, 4u);
  EXPECT_EQ(summary.intents_sent, 1);
  EXPECT_EQ(summary.fills, 1) << "WS userFills for sync-filled oid must not double-count";
  EXPECT_EQ(summary.stops_amended, 2) << "1 breakeven promotion + 1 trailing stop ratchet";
  EXPECT_EQ(summary.final_state, app::AppState::Live);
  EXPECT_GE(ticks_observed.load(std::memory_order_acquire), 4);
  EXPECT_TRUE(strategy_created);

  // Verify the 2 /exchange modify actions tightened strictly from $60,156 -> $61,300
  // and carry valid EIP-712 signatures recoverable to kTestAddress.
  EXPECT_EQ(summary.signer_address, kTestAddress);
  std::vector<std::string> mod_triggers;
  for (const auto& act : venue.exchange_actions) {
    if (act.type == "modify") {
      const auto& oj = act.payload["action"]["order"];
      mod_triggers.push_back(oj["t"]["trigger"]["triggerPx"].get<std::string>());
      HlOrderWire w;
      w.asset = oj["a"].get<std::uint32_t>();
      w.is_buy = oj["b"].get<bool>();
      w.price = oj["p"].get<std::string>();
      w.size = oj["s"].get<std::string>();
      w.reduce_only = oj["r"].get<bool>();
      w.is_trigger = true;
      w.trigger_is_market = oj["t"]["trigger"]["isMarket"].get<bool>();
      w.trigger_px = oj["t"]["trigger"]["triggerPx"].get<std::string>();
      w.tpsl = oj["t"]["trigger"]["tpsl"].get<std::string>();
      if (oj.contains("c")) w.cloid = oj["c"].get<std::string>();
      const auto mp = pack_modify_action(act.payload["action"]["oid"].get<std::uint64_t>(), w);
      const auto digest = eip712_phantom_agent_digest(
          l1_action_hash(mp, act.payload["nonce"].get<std::uint64_t>()), /*is_mainnet=*/false);
      HlSignature sig{
          .r = act.payload["signature"]["r"].get<std::string>(),
          .s = act.payload["signature"]["s"].get<std::string>(),
          .v = act.payload["signature"]["v"].get<int>(),
      };
      EXPECT_TRUE(HyperliquidSigner::verify_digest(digest, sig, kTestAddress));
    }
  }
  ASSERT_EQ(mod_triggers.size(), 2u);
  EXPECT_EQ(mod_triggers[0], "60156");
  EXPECT_EQ(mod_triggers[1], "61300");

  // Reopen SQLite WAL and verify persisted trailing_stops watermark & stop_amended events.
  persist::Journal verify_j(db.path);
  auto blob = verify_j.get_strategy_state("trailing_stops");
  ASSERT_TRUE(blob.has_value());
  risk::TrailingStopTracker restored;
  ASSERT_TRUE(restored.deserialize_json(*blob));
  const auto st = restored.get("BTC");
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->current_stop_micro, 61'300LL * core::kMicroPerUnit);
  EXPECT_TRUE(st->breakeven_armed);
  EXPECT_EQ(st->sl_oid, venue.last_sl_oid);

  int stop_amended_events = 0;
  for (const auto& ev : verify_j.tail(20)) {
    if (ev.kind == "stop_amended") ++stop_amended_events;
  }
  EXPECT_EQ(stop_amended_events, 2);
}

TEST(HyperliquidSessionReplayTest, WsDisconnectAndSilenceBlindModeBlocksEntriesAndRecovers) {
  ScopedTempDb db("blind_recovery");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  venue.account_value = "10000.0";

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};
  std::atomic<bool> saw_blind{false};
  std::atomic<bool> tick1_drained{false};
  std::atomic<bool> tick2_drained{false};
  std::atomic<bool> saw_recovered{false};
  std::atomic<bool> in_silence_phase{false};
  std::atomic<int> ch_after_tick1{0};
  std::atomic<int> ch_at_silence_start{0};

  // Phase 1: Drop WS right after connect -> LIVE -> BLIND (blocks entries!).
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(500'000'000LL); },
      {WsPollResult::Status::Closed, "", "simulated ws drop"},
  });
  // Phase 2a: After BLIND is observed AND WS has reconnected, emit live tick #1 (no clock jump race).
  venue.ws_steps.push_back({
      [&] { return saw_blind.load(std::memory_order_acquire) && venue.ws_connect_count >= 2; },
      nullptr,
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60000.0"}}})", ""},
  });
  // Phase 2b: Strictly after tick #1 drained AND post-tick reconcile #1 completed
  // (guaranteed consecutive_clean_reconciles == 1), emit tick #2 (clock advances on session thread).
  venue.ws_steps.push_back({
      [&] {
        return tick1_drained.load(std::memory_order_acquire) &&
               venue.clearinghouse_calls >= ch_after_tick1.load(std::memory_order_acquire) + 1;
      },
      nullptr,
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60010.0"}}})", ""},
  });
  // Phase 3: Once recovered to LIVE, advance clock > 5000ms with ZERO ticks -> silence BLIND!
  venue.ws_steps.push_back({
      [&] { return saw_recovered.load(std::memory_order_acquire); },
      [&] {
        ch_at_silence_start.store(venue.clearinghouse_calls, std::memory_order_release);
        in_silence_phase.store(true, std::memory_order_release);
        clock.advance(6'000'000'000LL);
      },
      {WsPollResult::Status::Message, R"({"channel":"pong"})", ""},
  });

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto scfg = make_test_session_cfg(db.path, /*use_ws=*/true);
  scfg.reconcile_ms = 2000;

  HyperliquidSessionCallbacks cbs;
  cbs.on_telemetry = [&](const HyperliquidSessionSnapshot& s) {
    if (s.app_state == app::AppState::Blind) {
      if (!saw_blind.load(std::memory_order_acquire)) {
        saw_blind.store(true, std::memory_order_release);
        venue.cv.notify_all();
      }
      if (s.ticks >= 1 && !tick1_drained.load(std::memory_order_acquire)) {
        ch_after_tick1.store(venue.clearinghouse_calls_atomic.load(std::memory_order_acquire),
                             std::memory_order_release);
        tick1_drained.store(true, std::memory_order_release);
        // Advance clock on the session thread by 2.1s (>= 2s reconcile, << 5s silence timeout)
        // so post-tick reconcile #1 fires deterministically right after this batch.
        clock.advance(2'100'000'000LL);
        venue.cv.notify_all();
      } else if (s.ticks >= 2 && !tick2_drained.load(std::memory_order_acquire)) {
        tick2_drained.store(true, std::memory_order_release);
        // Advance clock on the session thread by 2.1s (tick #2 just refreshed last_good_tick_ns)
        // so post-tick reconcile #2 fires deterministically and recovers BLIND -> LIVE.
        clock.advance(2'100'000'000LL);
        venue.cv.notify_all();
      } else if (in_silence_phase.load(std::memory_order_acquire)) {
        // Drive 2 full post-silence reconciles and prove session stays BLIND without flapping.
        const int post_silence_ch = venue.clearinghouse_calls_atomic.load(std::memory_order_acquire) -
                                    ch_at_silence_start.load(std::memory_order_acquire);
        if (post_silence_ch >= 2) {
          stop_req.store(true, std::memory_order_release);
        } else {
          clock.advance(2'500'000'000LL);
        }
      }
    } else if (s.app_state == app::AppState::Live && saw_blind.load(std::memory_order_acquire) &&
               !saw_recovered.load(std::memory_order_acquire)) {
      saw_recovered.store(true, std::memory_order_release);
      venue.cv.notify_all();
    }
  };

  HyperliquidSession session(make_test_runtime_cfg(), scfg, std::move(*signer), venue, &venue,
                             clock, std::move(cbs));
  // Strategy attempts to trade only before recovery (while BLIND) to verify BLIND blocks entries.
  session.set_strategy_factory([&](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<OneShotLongStrategy>(
        std::string(asset), 1'000LL * core::kMicroPerUnit, 0, 10'000'000LL,
        [&](core::Price) { return !saw_recovered.load(std::memory_order_acquire); });
  });

  const auto summary = session.run(stop_req, kill_req);
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_GE(summary.blind_transitions, 2) << "1 from WS drop + 1 from WS silence";
  EXPECT_EQ(summary.blind_recoveries, 1) << "recovered once after 2 clean reconciles with live ticks";
  EXPECT_EQ(summary.intents_sent, 0) << "BLIND state must block all new strategy entries";
  EXPECT_EQ(summary.final_state, app::AppState::Blind)
      << "silent WS must stay BLIND and never flap back to LIVE";
}

TEST(HyperliquidSessionReplayTest, AdverseDrawdownTripsKillSwitchAndFlattensAtLiveWsMid) {
  ScopedTempDb db("kill_live_mid");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  // Boot with open 0.1 BTC long @ $60,000 and $10,000 equity.
  // Deliberately keep REST venue.mids["BTC"] STALE at $60,000 so close() MUST use live WS mid!
  venue.account_value = "10000.0";
  venue.mids["BTC"] = "60000.0";
  venue.positions.push_back({"BTC", "0.1", "60000.0", "2000.0", "0.0"});
  venue.open_orders.push_back(
      {"BTC", 7777, "0xsl1", "A", true, true, "Stop Market", "58000.0", "57420.0", "0.1"});

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};
  std::atomic<int> ticks_seen{0};

  // Step 1: Stream live WS allMids moving BTC +8% to $64,800 (updates HyperliquidExecutor::last_mids_!).
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(1'000'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"64800.0"}}})", ""},
  });
  // Step 2: After Step 1 drains, advance clock past reconcile_ms and drop clearinghouse equity
  // to $9,550 while emitting a fresh live WS $64,800 mid (0ms age -> no REST mid refresh!).
  venue.ws_steps.push_back({
      [&] { return ticks_seen.load(std::memory_order_acquire) >= 1; },
      [&] {
        venue.account_value = "9550.0";
        venue.positions[0].upnl = "-450.0";
        clock.advance(11'000'000'000LL);
      },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"64800.0"}}})", ""},
  });

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  HyperliquidSessionCallbacks cbs;
  cbs.on_telemetry = [&](const HyperliquidSessionSnapshot& s) {
    ticks_seen.store(static_cast<int>(s.ticks), std::memory_order_release);
    venue.cv.notify_all();
  };

  HyperliquidSession session(make_test_runtime_cfg(), make_test_session_cfg(db.path, true),
                             std::move(*signer), venue, &venue, clock, std::move(cbs));
  session.set_strategy_factory([](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<AlwaysLongStrategy>(std::string(asset));
  });

  const auto summary = session.run(stop_req, kill_req);
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_TRUE(summary.kill_switch_armed);
  EXPECT_EQ(summary.final_state, app::AppState::Halted);

  // Verify flatten_all sent cancel + reduce-only IOC sell priced off LIVE WS mid ($64,800 * 0.97 = $62,856),
  // NOT boot mid ($60,000 * 0.97 = $58,200)!
  bool saw_cancel = false;
  bool saw_close_at_live_mid = false;
  for (const auto& act : venue.exchange_actions) {
    if (act.type == "cancel") saw_cancel = true;
    if (act.type == "order") {
      const auto& o = act.payload["action"]["orders"][0];
      if (o["r"].get<bool>() && !o["b"].get<bool>()) {
        const double px = std::stod(o["p"].get<std::string>());
        if (px > 62000.0 && px < 64000.0) {
          saw_close_at_live_mid = true;
        }
      }
    }
  }
  EXPECT_TRUE(saw_cancel);
  EXPECT_TRUE(saw_close_at_live_mid)
      << "Emergency kill-switch close() MUST price off live WS mid ($64,800), not boot mid ($60,000)";
  EXPECT_TRUE(venue.positions.empty());

  persist::Journal verify_j(db.path);
  bool saw_ks_event = false;
  for (const auto& ev : verify_j.tail(20)) {
    if (ev.kind == "kill_switch_trip") saw_ks_event = true;
  }
  EXPECT_TRUE(saw_ks_event);
}

TEST(HyperliquidSessionReplayTest, ManualEmergencyKillRequestFlattensAndHaltsPromptly) {
  ScopedTempDb db("manual_kill");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  venue.account_value = "10000.0";
  venue.positions.push_back({"BTC", "0.05", "60000.0", "1000.0", "0.0"});

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};

  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(1'000'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60100.0"}}})", ""},
  });

  HyperliquidSessionCallbacks cbs;
  cbs.on_telemetry = [&](const HyperliquidSessionSnapshot& s) {
    if (s.ticks >= 1) {
      kill_req.store(true, std::memory_order_release);
    }
  };

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  const auto t0 = std::chrono::steady_clock::now();
  HyperliquidSession session(make_test_runtime_cfg(), make_test_session_cfg(db.path, true),
                             std::move(*signer), venue, &venue, clock, std::move(cbs));
  session.set_strategy_factory([](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<OneShotLongStrategy>(
        std::string(asset), 1'000LL * core::kMicroPerUnit, 0, 10'000'000LL,
        [](core::Price) { return false; });
  });

  const auto summary = session.run(stop_req, kill_req, []() { return std::string("ui_emergency_kill"); });
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();

  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_TRUE(summary.kill_switch_armed);
  EXPECT_EQ(summary.kill_reason, "manual_halt:ui_emergency_kill");
  EXPECT_EQ(summary.final_state, app::AppState::Halted);
  EXPECT_TRUE(venue.positions.empty());
  EXPECT_LT(elapsed_ms, 2000);
}

TEST(HyperliquidSessionReplayTest, RestFallbackModeSurvivesTransientOutageAndPersistsCheckpoint) {
  ScopedTempDb db("rest_fallback");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  venue.account_value = "10000.0";

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};

  auto scfg = make_test_session_cfg(db.path, /*use_ws=*/false);
  scfg.poll_ms = 3000;
  scfg.reconcile_every = 1;
  scfg.max_polls = 6;

  // Fail allMids on polls 2 & 3 (crossing 5000ms silence -> BLIND), then succeed on 4..6 -> LIVE.
  int sleep_calls = 0;
  HyperliquidSessionCallbacks cbs;
  cbs.sleep_fn = [&](int ms, const std::atomic<bool>&, const std::atomic<bool>&) {
    ++sleep_calls;
    clock.advance(static_cast<core::Nanos>(ms) * 1'000'000LL);
    if (sleep_calls == 1) {
      venue.fail_all_mids_remaining = 2;
    }
  };

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  HyperliquidSession session(make_test_runtime_cfg(), scfg, std::move(*signer), venue, nullptr,
                             clock, std::move(cbs));
  session.set_strategy_factory([](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<OneShotLongStrategy>(
        std::string(asset), 1'000LL * core::kMicroPerUnit, 0, 10'000'000LL,
        [](core::Price) { return false; });
  });

  const auto summary = session.run(stop_req, kill_req);
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_EQ(summary.ticks_processed, 4u);  // 6 polls - 2 failed polls
  EXPECT_GE(summary.blind_transitions, 1);
  EXPECT_GE(summary.blind_recoveries, 1);
  EXPECT_EQ(summary.final_state, app::AppState::Live);

  persist::Journal verify_j(db.path);
  const auto cp = verify_j.last_snapshot("checkpoint");
  ASSERT_TRUE(cp.has_value());
  EXPECT_EQ(cp->equity, core::usdc(10000));
}

TEST(HyperliquidSessionReplayTest, OptimisticPositionMirrorBlocksSameBatchStackingAndFlattens) {
  ScopedTempDb db("optimistic_mirror");
  constexpr core::Nanos kBootNs = 1'798'196'400LL * 1'000'000'000LL;
  AtomicFakeClock clock{kBootNs};
  SimulatedHyperliquidVenue venue;
  venue.account_value = "10000.0";
  venue.mids["BTC"] = "60000.0";

  std::atomic<bool> stop_req{false};
  std::atomic<bool> kill_req{false};
  std::atomic<bool> entry_filled{false};

  // Arm kill_req right when the entry order returns Filled, BEFORE perform_reconcile() can run!
  // On the very next tick in the same EventBus batch, trigger_manual_kill() must flatten the
  // optimistically mirrored live position without stacking a second entry.
  venue.on_exchange_post = [&](const std::string& action_type) {
    if (action_type == "order" && !entry_filled.exchange(true, std::memory_order_acq_rel)) {
      kill_req.store(true, std::memory_order_release);
    }
  };

  // Deliver 3 rapid ticks back-to-back into a single EventBus batch right after WS connect.
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(100'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60000.0"}}})", ""},
  });
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(100'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60005.0"}}})", ""},
  });
  venue.ws_steps.push_back({
      nullptr,
      [&] { clock.advance(100'000'000LL); },
      {WsPollResult::Status::Message,
       R"({"channel":"allMids","data":{"mids":{"BTC":"60010.0"}}})", ""},
  });

  auto signer = HyperliquidSigner::from_hex_key(kTestPrivKey);
  ASSERT_TRUE(signer.has_value());

  auto scfg = make_test_session_cfg(db.path, true);
  scfg.reconcile_ms = 60000;

  HyperliquidSession session(make_test_runtime_cfg(), scfg, std::move(*signer), venue, &venue,
                             clock);
  session.set_strategy_factory([](std::string_view, std::string_view, std::string_view asset) {
    return std::make_unique<AlwaysLongStrategy>(std::string(asset));
  });

  const auto summary = session.run(stop_req, kill_req, []() { return std::string("batch_kill"); });
  ASSERT_TRUE(summary.ok) << summary.error;
  EXPECT_EQ(summary.intents_sent, 1)
      << "back-to-back ticks in one batch must NEVER stack duplicate entries";
  EXPECT_TRUE(summary.kill_switch_armed);
  EXPECT_EQ(summary.final_state, app::AppState::Halted);
  EXPECT_EQ(venue.clearinghouse_calls, 1)
      << "kill triggered before any post-entry REST reconcile";
  EXPECT_TRUE(venue.positions.empty())
      << "flatten_all before REST reconcile must still close optimistically-mirrored live position";
}

}  // namespace
