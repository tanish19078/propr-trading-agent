#include "quicktrade/venue/hyperliquid_session.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/preflight.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/exec/order_manager.h"
#include "quicktrade/log/logger.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/risk_engine.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_ws_feed.h"

namespace quicktrade::venue {

namespace {

void default_sleep_interruptible(int total_ms,
                                 const std::atomic<bool>& stop_req,
                                 const std::atomic<bool>& kill_req) {
  constexpr int kSliceMs = 50;
  int rem = std::max(0, total_ms);
  while (rem > 0 && !stop_req.load(std::memory_order_acquire) &&
         !kill_req.load(std::memory_order_acquire)) {
    const int step = std::min(rem, kSliceMs);
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    rem -= step;
  }
}

std::string join_coins_csv(const std::vector<std::string>& coins) {
  std::string out;
  for (std::size_t i = 0; i < coins.size(); ++i) {
    if (i > 0) out.push_back(',');
    out.append(coins[i]);
  }
  return out;
}

bool is_stop_trigger_order(const HlOpenOrder& o) {
  return o.reduce_only && o.is_trigger &&
         (o.order_type.find("Stop") != std::string::npos ||
          o.order_type.find("stop") != std::string::npos);
}

}  // namespace

HyperliquidSession::HyperliquidSession(config::RuntimeConfig runtime_cfg,
                                       HyperliquidSessionConfig session_cfg,
                                       HyperliquidSigner signer,
                                       HttpTransport& http,
                                       WsTransport* ws_transport,
                                       const core::Clock& clock,
                                       HyperliquidSessionCallbacks callbacks)
    : runtime_cfg_(std::move(runtime_cfg)),
      session_cfg_(std::move(session_cfg)),
      signer_(std::move(signer)),
      http_(http),
      ws_transport_(ws_transport),
      clock_(clock),
      callbacks_(std::move(callbacks)) {}

HyperliquidSessionSummary HyperliquidSession::run(
    const std::atomic<bool>& stop_req,
    const std::atomic<bool>& kill_req,
    const std::function<std::string()>& kill_reason_fn) {
  HyperliquidSessionSummary summary;

  auto emit_event = [&](std::string_view level, std::string_view msg) {
    if (callbacks_.on_event) callbacks_.on_event(level, msg);
  };

  if (session_cfg_.mainnet && !session_cfg_.allow_mainnet) {
    summary.error =
        "mainnet execution blocked: requires explicit allow_mainnet authorization";
    summary.final_state = app::AppState::Halted;
    emit_event("error", summary.error);
    return summary;
  }

  if (session_cfg_.use_ws && ws_transport_ == nullptr) {
    summary.error = "WebSocket mode requires a non-null WsTransport";
    summary.final_state = app::AppState::Halted;
    emit_event("error", summary.error);
    return summary;
  }

  HyperliquidConfig hl_cfg;
  hl_cfg.mainnet = session_cfg_.mainnet;
  hl_cfg.allow_mainnet = session_cfg_.allow_mainnet;
  hl_cfg.dry_run = session_cfg_.dry_run;
  hl_cfg.account_address = session_cfg_.account_address;
  hl_cfg.vault_address = session_cfg_.vault_address;

  auto exec_res = HyperliquidExecutor::create(hl_cfg, std::move(signer_), http_, clock_);
  if (!exec_res.has_value()) {
    summary.error = "failed to initialize HyperliquidExecutor: " + exec_res.error().message;
    summary.final_state = app::AppState::Halted;
    emit_event("error", summary.error);
    return summary;
  }
  auto& exec = **exec_res;
  summary.base_url = exec.base_url();
  summary.signer_address = exec.signer_address();
  summary.user_address = exec.user_address();

  const auto default_entry = std::find_if(
      runtime_cfg_.strategies.begin(), runtime_cfg_.strategies.end(),
      [](const auto& s) { return s.enabled; });
  const std::string strat_name =
      !session_cfg_.strategy_name.empty()
          ? session_cfg_.strategy_name
          : (default_entry != runtime_cfg_.strategies.end() ? default_entry->name : "adaptive");
  const std::string params_path =
      !session_cfg_.params_path.empty()
          ? session_cfg_.params_path
          : (default_entry != runtime_cfg_.strategies.end() ? default_entry->params_path : "");

  std::vector<std::string> coins = session_cfg_.assets;
  if (coins.empty()) coins.push_back("BTC");
  const std::string coins_csv = join_coins_csv(coins);

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  for (const auto& coin : coins) {
    std::unique_ptr<strategy::Strategy> s =
        strategy_factory_ ? strategy_factory_(strat_name, params_path, coin)
                          : strategy::load_strategy(strat_name, params_path, coin);
    if (!s) {
      summary.error = "failed to load strategy '" + strat_name + "' for " + coin;
      summary.final_state = app::AppState::Halted;
      emit_event("error", summary.error);
      return summary;
    }
    if (summary.display_strategy_name.empty()) {
      summary.display_strategy_name = s->name();
    }
    strategies.emplace(coin, std::move(s));
  }

  const std::string jpath =
      !session_cfg_.journal_path.empty()
          ? session_cfg_.journal_path
          : (session_cfg_.dry_run ? ":memory:" : runtime_cfg_.paths.journal_path);
  persist::Journal journal(jpath);
  account::Account account(/*thread_safe=*/true);

  app::StateMachine sm;
  sm.transition(app::AppState::Reconciling);

  std::map<std::string, core::Price> latest_prices;
  core::Price last_primary_px = 0;

  auto emit_telemetry = [&](std::uint64_t ticks_cnt, bool ws_up, std::uint64_t reconnects,
                            int orders_cnt, int fills_cnt, int amended_cnt,
                            const risk::KillSwitch* ks) {
    if (!callbacks_.on_telemetry) return;
    const auto asnap = account.snapshot();
    HyperliquidSessionSnapshot snap_out;
    snap_out.app_state = sm.state();
    snap_out.kill_switch_armed = ks ? ks->armed() : false;
    snap_out.kill_reason = (ks && ks->armed()) ? ks->reason() : std::string{};
    snap_out.ws_connected = ws_up;
    snap_out.ws_reconnects = reconnects;
    snap_out.ticks = ticks_cnt;
    snap_out.orders_sent = orders_cnt;
    snap_out.fills = fills_cnt;
    snap_out.stops_amended = amended_cnt;
    snap_out.equity_micro = asnap.equity;
    snap_out.balance_micro = asnap.balance;
    snap_out.hwm_micro = asnap.high_water_mark;
    snap_out.primary_price_micro =
        latest_prices.count(coins.front()) ? latest_prices[coins.front()] : last_primary_px;
    snap_out.asset_prices_micro = latest_prices;
    snap_out.open_positions = account.open_positions();
    callbacks_.on_telemetry(snap_out);
  };

  emit_telemetry(0, false, 0, 0, 0, 0, nullptr);

  // 1. Initial REST reconciliation: universe meta, initial mids, clearinghouse state.
  auto meta_n = exec.refresh_meta();
  if (!meta_n.has_value()) {
    summary.error = "initial meta fetch failed: " + meta_n.error().message;
    sm.transition(app::AppState::Halted);
    summary.final_state = sm.state();
    emit_event("error", summary.error);
    emit_telemetry(0, false, 0, 0, 0, 0, nullptr);
    return summary;
  }
  summary.meta_assets = *meta_n;

  auto init_mids = exec.fetch_all_mids();
  if (!init_mids.has_value()) {
    summary.error = "initial allMids fetch failed: " + init_mids.error().message;
    sm.transition(app::AppState::Halted);
    summary.final_state = sm.state();
    emit_event("error", summary.error);
    emit_telemetry(0, false, 0, 0, 0, 0, nullptr);
    return summary;
  }
  for (const auto& coin : coins) {
    if (const auto it = init_mids->find(coin); it != init_mids->end()) {
      latest_prices[coin] = it->second;
    }
  }
  if (latest_prices.count(coins.front())) {
    last_primary_px = latest_prices[coins.front()];
  }

  auto init_state = exec.fetch_clearinghouse_state(account);
  if (!init_state.has_value()) {
    summary.error = "initial clearinghouseState fetch failed: " + init_state.error().message;
    sm.transition(app::AppState::Halted);
    summary.final_state = sm.state();
    emit_event("error", summary.error);
    emit_telemetry(0, false, 0, 0, 0, 0, nullptr);
    return summary;
  }
  summary.initial_open_positions = init_state->open_positions;

  // 2. Startup WAL crash recovery & orphan-order reconciliation.
  const core::Nanos boot_ns = clock_.now_ns();
  const auto wal_recovery = journal.reconstruct_state(boot_ns);
  if (wal_recovery.max_hwm_micro > 0) {
    account.raise_high_water_mark(wal_recovery.max_hwm_micro);
  }

  risk::TrailingStopTracker trail(risk::TrailingStopTracker::Config{
      .breakeven_trigger_r_bps = runtime_cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = runtime_cfg_.limits.trail_distance_r_bps,
      .round_trip_cost_bps = runtime_cfg_.limits.round_trip_cost_bps,
      .min_amend_bps = 10,
  });
  if (auto blob = journal.get_strategy_state("trailing_stops"); blob.has_value()) {
    (void)trail.deserialize_json(*blob);
  }

  std::unordered_set<std::string> live_order_ids;
  std::unordered_map<std::string, HlOpenOrder> live_stops_by_coin;
  if (auto open_orders = exec.fetch_open_orders_detailed(); open_orders.has_value()) {
    for (const auto& o : *open_orders) {
      if (!o.cloid.empty()) live_order_ids.insert(o.cloid);
      if (is_stop_trigger_order(o)) {
        live_stops_by_coin[o.coin] = o;
      }
    }
    if (init_state->open_positions == 0 && !open_orders->empty()) {
      QUICKTRADE_LOG_WARN("reconcile: {} orphan open order(s) found while account is flat",
                          open_orders->size());
      emit_event("warn", "Found " + std::to_string(open_orders->size()) +
                             " orphan open order(s) while flat");
      journal.write_event(
          boot_ns, "reconcile_divergence",
          R"({"field":"open_orders","orphan_count":)" + std::to_string(open_orders->size()) + "}");
      if (!session_cfg_.dry_run) {
        const auto crep = exec.cancel_all();
        if (crep.status != schemas::v1::ExecutionStatusV1::Cancelled) {
          summary.error = "failed to sweep " + std::to_string(open_orders->size()) +
                          " startup orphan open order(s): " + crep.detail;
          QUICKTRADE_LOG_ERROR("reconcile: {}", summary.error);
          sm.transition(app::AppState::Halted);
          summary.final_state = sm.state();
          emit_event("error", summary.error);
          emit_telemetry(0, false, 0, 0, 0, 0, nullptr);
          return summary;
        }
        summary.orphan_orders_swept = static_cast<int>(open_orders->size());
        QUICKTRADE_LOG_INFO("reconcile: swept orphan open orders (status={} detail={})",
                            static_cast<int>(crep.status), crep.detail);
        emit_event("warn", "Swept " + std::to_string(open_orders->size()) +
                               " orphan open order(s)");
      }
    }
  } else {
    QUICKTRADE_LOG_WARN("initial frontendOpenOrders check failed: {}", open_orders.error().message);
  }

  std::vector<std::uint8_t> last_persisted_trail_blob;
  bool has_persisted_trail_blob = false;
  bool has_checkpoint = false;
  account::Account::Snapshot last_checkpoint_snap{};
  core::Nanos last_checkpoint_ns = 0;
  core::Nanos last_open_orders_sweep_ns = boot_ns;
  constexpr core::Nanos kCheckpointHeartbeatNs = 300LL * 1'000'000'000LL;
  constexpr core::Nanos kFlatOpenOrderSweepNs = 60LL * 1'000'000'000LL;

  auto persist_trail_if_dirty = [&](core::Nanos at_ns) {
    auto blob = trail.serialize_json();
    if (!has_persisted_trail_blob || blob != last_persisted_trail_blob) {
      journal.put_strategy_state("trailing_stops", blob, at_ns);
      last_persisted_trail_blob = std::move(blob);
      has_persisted_trail_blob = true;
    }
  };

  auto maybe_write_checkpoint = [&](core::Nanos at_ns) {
    const auto as = account.snapshot();
    const bool changed = !has_checkpoint ||
                         as.balance != last_checkpoint_snap.balance ||
                         as.unrealized_pnl != last_checkpoint_snap.unrealized_pnl ||
                         as.isolated_margin != last_checkpoint_snap.isolated_margin ||
                         as.equity != last_checkpoint_snap.equity ||
                         as.high_water_mark != last_checkpoint_snap.high_water_mark;
    if (changed || (at_ns - last_checkpoint_ns) >= kCheckpointHeartbeatNs) {
      journal.write_snapshot({at_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                              as.equity, as.high_water_mark, "checkpoint"});
      last_checkpoint_snap = as;
      last_checkpoint_ns = at_ns;
      has_checkpoint = true;
    }
  };

  auto sync_trail_and_account_stops = [&](bool persist_blob) {
    const auto positions = account.open_positions();
    std::vector<std::string> open_names;
    open_names.reserve(positions.size());
    for (const auto& p : positions) {
      open_names.push_back(p.asset.base);
      std::optional<core::Price> venue_stop;
      std::optional<std::uint64_t> venue_oid;
      std::string venue_cloid;
      if (const auto sit = live_stops_by_coin.find(p.asset.base); sit != live_stops_by_coin.end()) {
        if (sit->second.trigger_px_micro > 0) venue_stop = sit->second.trigger_px_micro;
        if (sit->second.oid > 0) venue_oid = sit->second.oid;
        venue_cloid = sit->second.cloid;
      }
      trail.reconcile_position(p.asset.base, p.side, p.quantity, p.entry_price,
                               venue_stop, venue_oid, venue_cloid);
      if (const auto ts = trail.get(p.asset.base); ts.has_value() && ts->current_stop_micro > 0) {
        account.set_position_stop(p.asset.base, ts->current_stop_micro);
      }
    }
    trail.prune_except(open_names);
    if (persist_blob) {
      persist_trail_if_dirty(clock_.now_ns());
    }
  };
  sync_trail_and_account_stops(/*persist_blob=*/false);

  bool dry_run_shadow_equity = false;
  if (account.equity() <= 0 && session_cfg_.dry_run) {
    dry_run_shadow_equity = true;
    account.apply_account_update(runtime_cfg_.rules.initial_balance, 0, 0, 0,
                                 runtime_cfg_.rules.initial_balance);
    QUICKTRADE_LOG_WARN("dry_run wallet has $0 testnet equity; using shadow equity=${}",
                        core::format_money_micro(runtime_cfg_.rules.initial_balance));
  }

  const core::Money start_equity = account.equity();
  account::ChallengeRules rules;
  rules.initial_balance = start_equity > 0 ? start_equity : runtime_cfg_.rules.initial_balance;
  rules.profit_target_abs = runtime_cfg_.rules.profit_target;
  rules.max_overall_dd_abs = std::min(runtime_cfg_.rules.max_overall_dd, rules.initial_balance);
  rules.max_daily_loss_abs = std::min(runtime_cfg_.rules.max_daily_loss, rules.initial_balance);
  rules.drawdown_type = "static";

  core::Ulid ulid{static_cast<std::uint64_t>(boot_ns)};
  risk::RateLimiter rate(runtime_cfg_.limits.normal_rate_per_min,
                         runtime_cfg_.limits.reserved_rate_per_min, clock_);
  risk::LeverageCap lev(runtime_cfg_.limits.max_leverage_btc_eth,
                        runtime_cfg_.limits.max_leverage_other_crypto);
  risk::SizingPolicy sizing(risk::SizingPolicy::Caps{
      .max_risk_per_trade_bps = runtime_cfg_.limits.max_risk_per_trade_bps,
      .max_daily_headroom_use_bps = runtime_cfg_.limits.max_daily_headroom_use_bps,
      .max_overall_headroom_use_bps = runtime_cfg_.limits.max_overall_headroom_use_bps,
      .drawdown_throttle_start_bps = runtime_cfg_.limits.drawdown_throttle_start_bps,
      .drawdown_min_scale_bps = runtime_cfg_.limits.drawdown_min_scale_bps,
  });
  risk::KillSwitch kill(
      risk::KillSwitch::Tunables{
          .floating_loss_trip_bps = runtime_cfg_.limits.floating_loss_trip_bps,
          .daily_loss_trip_bps = runtime_cfg_.limits.daily_loss_trip_bps,
          .ws_blind_mode_after_ms = runtime_cfg_.limits.ws_blind_mode_after_ms,
      },
      clock_);

  const std::string secret =
      runtime_cfg_.hmac_secret.empty() ? ("hl-session-" + ulid.next()) : runtime_cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock_, secret,
                          {.max_slippage_bps = runtime_cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = runtime_cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = runtime_cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps =
                               runtime_cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = runtime_cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = runtime_cfg_.limits.loss_streak_cooldown_s});

  // Preserve today's UTC daily-reset baseline and active loss-streak cooldown across restarts.
  if (wal_recovery.daily_reset_matches_utc_day(boot_ns) &&
      wal_recovery.last_daily_reset->equity > 0) {
    engine.set_daily_snapshot(wal_recovery.last_daily_reset->equity);
    QUICKTRADE_LOG_INFO("WAL recovery: restored today's daily_snapshot=${}, HWM=${}, loss_streak={}",
                        core::format_money_micro(wal_recovery.last_daily_reset->equity),
                        core::format_money_micro(account.high_water_mark()),
                        wal_recovery.consecutive_losses);
  } else {
    engine.set_daily_snapshot(account.equity());
    const auto s = account.snapshot();
    journal.write_snapshot({boot_ns, s.balance, s.unrealized_pnl, s.isolated_margin,
                            s.equity, s.high_water_mark, "daily_reset"});
  }
  engine.restore_loss_streak(wal_recovery.consecutive_losses, wal_recovery.last_loss_ns);

  // Map venue 128-bit hex cloids back to raw WAL ULIDs so OrderManager::reconcile_unresolved
  // (which remains venue-agnostic in quicktrade_core) can match live Hyperliquid orders.
  if (!live_order_ids.empty()) {
    for (const auto& rec : wal_recovery.unresolved_intents) {
      if (!rec.intent_uuid.empty() && live_order_ids.contains(cloid_from_id(rec.intent_uuid))) {
        live_order_ids.insert(rec.intent_uuid);
      }
      if (!rec.order_group_id.empty() &&
          live_order_ids.contains(cloid_from_id(rec.order_group_id))) {
        live_order_ids.insert(rec.order_group_id);
      }
      if (!rec.intent_ids_json.empty()) {
        try {
          const auto j = nlohmann::json::parse(rec.intent_ids_json);
          if (j.is_object()) {
            for (auto it = j.begin(); it != j.end(); ++it) {
              if (it->is_string()) {
                const std::string raw_id = it->get<std::string>();
                if (!raw_id.empty() && live_order_ids.contains(cloid_from_id(raw_id))) {
                  live_order_ids.insert(raw_id);
                }
              }
            }
          }
        } catch (const std::exception&) {
        }
      }
    }
  }

  exec::OrderManager order_manager(exec, journal, sm, clock_, secret);
  const auto rec_sum = order_manager.reconcile_unresolved(live_order_ids);
  summary.wal_reconciled_live = static_cast<int>(rec_sum.reconciled_live);
  summary.wal_abandoned = static_cast<int>(rec_sum.abandoned);
  if (rec_sum.reconciled_live > 0 || rec_sum.abandoned > 0) {
    QUICKTRADE_LOG_INFO("WAL recovery: reconciled_live={}, abandoned_on_boot={}",
                        rec_sum.reconciled_live, rec_sum.abandoned);
  }

  // 3. Preflight green-check gates before entering LIVE.
  app::Preflight preflight;
  std::string missing_asset;
  preflight.add("assets_in_meta",
                [&] {
                  for (const auto& coin : coins) {
                    if (!exec.asset_meta(coin).has_value()) {
                      missing_asset = coin;
                      return false;
                    }
                  }
                  return true;
                },
                [&] { return "asset not listed in Hyperliquid meta: " + missing_asset; });
  preflight.add("rules_loaded",
                [&] { return rules.max_overall_dd_abs > 0 && rules.max_daily_loss_abs > 0; });
  preflight.add("equity_positive", [&] { return account.equity() > 0; },
                [&] { return "account equity is $0 (fund testnet wallet or use --dry-run)"; });
  preflight.add("daily_snapshot_present", [&] { return engine.daily_snapshot() > 0; });
  preflight.add("kill_switch_clean", [&] { return !kill.armed(); });

  if (auto fail = preflight.run()) {
    summary.error = "preflight gate '" + fail->gate + "' failed" +
                    (fail->detail.empty() ? "" : ": " + fail->detail);
    sm.transition(app::AppState::Halted);
    summary.final_state = sm.state();
    emit_event("error", summary.error);
    emit_telemetry(0, false, 0, 0, 0, 0, &kill);
    return summary;
  }

  sm.transition(app::AppState::Live);
  emit_telemetry(0, false, 0, 0, 0, 0, &kill);
  emit_event("ok", "Hyperliquid LIVE (" +
                       std::string(exec.is_mainnet() ? "MAINNET" : "TESTNET") +
                       (exec.is_dry_run() ? " DRY-RUN" : "") + ", " + coins_csv + ", equity=$" +
                       core::format_money_micro(account.equity()) + ")");

  // 4. Shared risk/strategy/reconcile helpers used identically in WS and REST modes.
  strategy::MarketSnapshot snap;
  core::Nanos last_good_tick_ns = clock_.now_ns();
  bool saw_tick_since_connect = false;
  core::Nanos next_day_ns = core::Clock::next_utc_midnight_ns(last_good_tick_ns);
  std::uint64_t ticks_processed = 0;
  int intents_sent = 0;
  int fills = 0;
  int stops_amended = 0;
  std::unordered_set<std::string> sync_filled_oids;
  constexpr std::size_t kMaxSyncFilledOids = 4096;
  bool need_reconcile = false;
  bool halted = false;

  auto trigger_manual_kill = [&]() -> bool {
    if (!kill_req.load(std::memory_order_acquire)) return false;
    std::string reason = kill_reason_fn ? kill_reason_fn() : std::string{};
    if (reason.empty()) reason = "manual_halt";
    kill.force_arm(schemas::v1::KillSwitchReasonV1::ManualHalt, reason);
    journal.write_event(clock_.now_ns(), "kill_switch_trip",
                        nlohmann::json{{"detail", reason}}.dump());
    sm.transition(app::AppState::Flattening);
    order_manager.flatten_all(account);
    sm.transition(app::AppState::Halted);
    emit_event("error", "Emergency flatten submitted (" + reason + ") -> HALTED");
    halted = true;
    return true;
  };

  auto check_kill_and_midnight = [&](core::Nanos now_ns) -> bool {
    const auto m = account.fast_metrics();
    snap.at_ns = now_ns;
    snap.equity = m.equity;
    snap.overall_headroom =
        std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
    snap.daily_headroom =
        std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

    if (now_ns >= next_day_ns) {
      engine.set_daily_snapshot(m.equity);
      next_day_ns = core::Clock::next_utc_midnight_ns(now_ns);
      const auto as = account.snapshot();
      journal.write_snapshot({now_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                              as.equity, as.high_water_mark, "daily_reset"});
      journal.write_event(now_ns, "daily_reset",
                          R"({"equity_micro":)" + std::to_string(m.equity) + "}");
    }

    auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
    if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
    if (trip) {
      QUICKTRADE_LOG_ERROR("KILL SWITCH TRIPPED ({}) -> FLATTENING", trip->detail);
      journal.write_event(trip->at_ns, "kill_switch_trip",
                          nlohmann::json{{"detail", trip->detail}}.dump());
      sm.transition(app::AppState::Flattening);
      order_manager.flatten_all(account);
      sm.transition(app::AppState::Halted);
      emit_event("error", "KillSwitch tripped (" + trip->detail + ") -> HALTED");
      halted = true;
      return true;
    }
    return false;
  };

  auto on_price_tick = [&](const std::string& coin, core::Price mid_micro,
                           core::Nanos now_ns) -> bool {
    latest_prices[coin] = mid_micro;
    if (coin == coins.front()) last_primary_px = mid_micro;

    auto& st = snap.asset(coin);
    st.push(mid_micro, now_ns);
    st.bid = mid_micro;
    st.ask = mid_micro;
    ++ticks_processed;

    if (check_kill_and_midnight(now_ns)) return true;

    // Live monotonic breakeven promotion & trailing-stop on-exchange amendment.
    if (sm.allows_new_entries()) {
      if (const auto new_stop = trail.evaluate_mark(coin, mid_micro); new_stop.has_value()) {
        if (const auto ts = trail.get(coin); ts.has_value()) {
          auto amend_res = exec.amend_stop_loss(
              coin, ts->side, ts->quantity_nano, *new_stop,
              ts->sl_oid > 0 ? std::optional<std::uint64_t>{ts->sl_oid} : std::nullopt,
              ts->sl_cloid);
          if (amend_res.has_value()) {
            ++stops_amended;
            trail.confirm_stop_amended(coin, *new_stop, *amend_res);
            account.set_position_stop(coin, *new_stop);
            persist_trail_if_dirty(now_ns);
            journal.write_event(
                now_ns, "stop_amended",
                R"({"asset_base":")" + coin + R"(","new_stop_micro":)" +
                    std::to_string(*new_stop) + R"(,"oid":)" + std::to_string(*amend_res) + "}");
            QUICKTRADE_LOG_INFO("hyperliquid stop amended {} -> ${} (oid={})",
                                coin, core::format_price_micro(*new_stop), *amend_res);
            emit_event("ok", "SL trailed " + coin + " -> $" +
                                 core::format_price_micro(*new_stop));
          } else {
            QUICKTRADE_LOG_WARN("hyperliquid stop amend failed for {}: {}",
                                coin, amend_res.error().message);
          }
        }
      }
    }

    const auto sit = strategies.find(coin);
    if (sit != strategies.end() && !need_reconcile && sm.allows_new_entries() &&
        !account.has_open_position(coin)) {
      if (auto intent = sit->second->on_market(snap)) {
        if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
        auto decision = engine.evaluate(*intent);
        if (decision.outcome != schemas::v1::RiskOutcomeV1::Reject &&
            decision.command.has_value()) {
          ++intents_sent;
          const auto& cmd = *decision.command;
          const auto rep = order_manager.execute(cmd);
          QUICKTRADE_LOG_INFO("hyperliquid exec coin={} status={} filled={} avg_px={} detail={}",
                              coin,
                              static_cast<int>(rep.status),
                              core::format_qty_nano(rep.filled_quantity_nano),
                              core::format_price_micro(rep.average_fill_price_micro),
                              rep.detail);
          emit_event("info", "Order submitted " + coin + " (" + rep.detail + ")");
          if (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
              rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled) {
            ++fills;
            if (session_cfg_.use_ws && rep.detail.rfind("oid=", 0) == 0 && rep.detail.size() > 4) {
              if (sync_filled_oids.size() >= kMaxSyncFilledOids) sync_filled_oids.clear();
              sync_filled_oids.insert(rep.detail.substr(4));
            }
            const auto pos_side = (cmd.position_side == "short") ? core::PositionSide::Short
                                                                 : core::PositionSide::Long;
            const core::Price entry_px = rep.average_fill_price_micro > 0
                                             ? rep.average_fill_price_micro
                                             : mid_micro;
            const std::string sl_cloid =
                (cmd.stop_intent_id.has_value() && !cmd.stop_intent_id->empty())
                    ? cloid_from_id(*cmd.stop_intent_id)
                    : std::string{};
            // Optimistically mirror the filled position into Account immediately so subsequent
            // ticks in the same batch cannot stack duplicates and an emergency flatten_all()
            // before the next REST reconcile still sees and closes this live position.
            account::Position opt_pos;
            opt_pos.id = core::PositionId{"hl-" + coin};
            opt_pos.asset = core::Asset{coin};
            opt_pos.side = pos_side;
            opt_pos.quantity = rep.filled_quantity_nano;
            opt_pos.entry_price = entry_px;
            opt_pos.mark_price = mid_micro;
            if (cmd.stop_trigger_price_micro.has_value()) {
              opt_pos.stop_price = *cmd.stop_trigger_price_micro;
            }
            account.upsert_position(std::move(opt_pos));

            trail.register_position(coin, pos_side, rep.filled_quantity_nano, entry_px,
                                    cmd.stop_trigger_price_micro.value_or(0), 0, sl_cloid);
            persist_trail_if_dirty(now_ns);
            need_reconcile = true;
          } else {
            need_reconcile = true;
          }
        }
      }
    }
    return false;
  };

  auto perform_reconcile = [&](core::Nanos now_ns, bool event_triggered, bool feed_healthy,
                               int& consecutive_clean_reconciles) -> bool {
    auto ch = exec.fetch_clearinghouse_state(account);
    if (!ch.has_value()) {
      consecutive_clean_reconciles = 0;
      QUICKTRADE_LOG_WARN("clearinghouse reconcile failed: {}", ch.error().message);
      return false;
    }

    const bool need_open_orders =
        ch->open_positions > 0 || !trail.empty() || event_triggered ||
        sm.state() == app::AppState::Blind ||
        (now_ns - last_open_orders_sweep_ns) >= kFlatOpenOrderSweepNs;
    live_stops_by_coin.clear();
    if (need_open_orders) {
      last_open_orders_sweep_ns = now_ns;
      if (auto open_det = exec.fetch_open_orders_detailed(); open_det.has_value()) {
        for (const auto& o : *open_det) {
          if (is_stop_trigger_order(o)) {
            live_stops_by_coin[o.coin] = o;
          }
        }
        if (ch->open_positions == 0 && !open_det->empty()) {
          QUICKTRADE_LOG_WARN("reconcile: {} orphan open order(s) found while flat",
                              open_det->size());
          journal.write_event(now_ns, "reconcile_divergence",
                              R"({"field":"open_orders","orphan_count":)" +
                                  std::to_string(open_det->size()) + "}");
          if (!session_cfg_.dry_run) {
            const auto crep = exec.cancel_all();
            if (crep.status == schemas::v1::ExecutionStatusV1::Cancelled) {
              summary.orphan_orders_swept += static_cast<int>(open_det->size());
              live_stops_by_coin.clear();
              emit_event("warn", "Swept " + std::to_string(open_det->size()) +
                                     " runtime orphan open order(s)");
            } else {
              QUICKTRADE_LOG_ERROR("reconcile: failed to sweep runtime orphan orders: {}",
                                   crep.detail);
            }
          }
        }
      } else {
        QUICKTRADE_LOG_WARN("periodic frontendOpenOrders fetch failed: {}",
                            open_det.error().message);
      }
    }

    sync_trail_and_account_stops(/*persist_blob=*/true);
    maybe_write_checkpoint(now_ns);

    // Evaluate KillSwitch on freshly reconciled equity BEFORE considering BLIND -> LIVE recovery.
    if (check_kill_and_midnight(now_ns)) {
      return true;
    }

    const core::Nanos cur_silence_ms = (clock_.now_ns() - last_good_tick_ns) / 1'000'000LL;
    const bool has_fresh_post_connect_tick = !session_cfg_.use_ws || saw_tick_since_connect;
    if (feed_healthy && has_fresh_post_connect_tick &&
        cur_silence_ms < runtime_cfg_.limits.ws_blind_mode_after_ms) {
      ++consecutive_clean_reconciles;
      if (sm.state() == app::AppState::Blind && consecutive_clean_reconciles >= 2) {
        QUICKTRADE_LOG_INFO("reconcile clean ({}x) -> recovering BLIND -> LIVE",
                            consecutive_clean_reconciles);
        sm.transition(app::AppState::Live);
        ++summary.blind_recoveries;
        emit_event("ok", "Reconcile clean -> recovered BLIND -> LIVE");
      }
    } else {
      consecutive_clean_reconciles = 0;
    }

    return true;
  };

  std::uint64_t ws_reconnects = 0;

  if (session_cfg_.use_ws) {
    core::EventBus bus;
    HyperliquidWsConfig wcfg;
    wcfg.mainnet = session_cfg_.mainnet;
    wcfg.asset_filters = coins;
    wcfg.user_address = exec.user_address();
    wcfg.poll_slice_ms = std::max(1, session_cfg_.ws_poll_slice_ms);
    wcfg.reconnect_min_ms = std::max(1, session_cfg_.ws_reconnect_min_ms);
    wcfg.reconnect_max_ms = std::max(wcfg.reconnect_min_ms, session_cfg_.ws_reconnect_max_ms);

    HyperliquidWsFeed feed(wcfg, *ws_transport_, bus, clock_);
    feed.start();

    bool ws_connected = false;
    bool ever_connected = false;
    int consecutive_clean_reconciles = 0;
    const core::Nanos reconcile_ns =
        static_cast<core::Nanos>(std::max(100, session_cfg_.reconcile_ms)) * 1'000'000LL;
    const int wait_slice_ms = std::max(1, session_cfg_.ws_wait_slice_ms);
    core::Nanos last_reconcile_ns = clock_.now_ns();

    while (!halted && !stop_req.load(std::memory_order_acquire) &&
           (session_cfg_.max_polls <= 0 ||
            ticks_processed < static_cast<std::uint64_t>(session_cfg_.max_polls))) {
      if (trigger_manual_kill()) break;

      bool batch_dirty = false;
      bus.wait_and_drain(
          [&](core::Event& ev) {
            if (halted ||
                (session_cfg_.max_polls > 0 &&
                 ticks_processed >= static_cast<std::uint64_t>(session_cfg_.max_polls))) {
              return;
            }
            if (trigger_manual_kill()) return;

            std::visit(
                [&](auto&& e) {
                  using T = std::decay_t<decltype(e)>;
                  if constexpr (std::is_same_v<T, schemas::v1::WsStatusV1>) {
                    ws_connected = e.connected;
                    saw_tick_since_connect = false;
                    batch_dirty = true;
                    if (!e.connected) {
                      consecutive_clean_reconciles = 0;
                      if (sm.state() == app::AppState::Live) {
                        QUICKTRADE_LOG_ERROR("hyperliquid_ws dropped -> entering BLIND state");
                        sm.transition(app::AppState::Blind);
                        ++summary.blind_transitions;
                        emit_event("warn", "WebSocket disconnected -> BLIND");
                      }
                    } else {
                      if (ever_connected || sm.state() == app::AppState::Blind) {
                        need_reconcile = true;
                      }
                      ever_connected = true;
                      emit_event("ok", "WebSocket connected (" + feed.url() + ")");
                    }
                  } else if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                    if (e.order_id.empty() || !sync_filled_oids.contains(e.order_id)) {
                      ++fills;
                    }
                    batch_dirty = true;
                    QUICKTRADE_LOG_INFO("hyperliquid_ws fill {} {} qty={} px={} fee={}",
                                        e.side, e.asset_base,
                                        core::format_qty_nano(e.quantity_nano),
                                        core::format_price_micro(e.price_micro),
                                        core::format_money_micro(e.fee_micro));
                    if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                      sit->second->on_fill(e);
                    }
                    need_reconcile = true;
                    emit_event("ok", "Fill: " + e.side + " " + e.asset_base + " " +
                                         core::format_qty_nano(e.quantity_nano) + " @ $" +
                                         core::format_price_micro(e.price_micro));
                  } else if constexpr (std::is_same_v<T, schemas::v1::OrderUpdateV1>) {
                    QUICKTRADE_LOG_INFO("hyperliquid_ws order_update {} {} oid={} status={}",
                                        e.asset_base, e.side, e.oid, e.status);
                    if (e.reduce_only && e.oid > 0 && e.status == "open") {
                      if (const auto ts = trail.get(e.asset_base); ts.has_value()) {
                        if (!ts->sl_cloid.empty() && e.cloid == ts->sl_cloid) {
                          trail.set_sl_oid(e.asset_base, e.oid, e.cloid);
                        }
                      }
                    }
                    if (e.status == "filled" || e.status == "triggered" ||
                        e.status == "canceled" || e.status == "rejected") {
                      need_reconcile = true;
                      batch_dirty = true;
                      emit_event("info", "Order " + e.asset_base + " " + e.status +
                                             " (oid=" + std::to_string(e.oid) + ")");
                    }
                  } else if constexpr (std::is_same_v<T, schemas::v1::TickV1>) {
                    exec.update_mid(e.base, e.mark_micro, e.at_ns);
                    if (strategies.find(e.base) != strategies.end()) {
                      last_good_tick_ns = e.at_ns;
                      saw_tick_since_connect = true;
                      batch_dirty = true;
                      if (on_price_tick(e.base, e.mark_micro, e.at_ns)) {
                        halted = true;
                      } else if (dry_run_shadow_equity && ws_connected &&
                                 sm.state() == app::AppState::Blind) {
                        sm.transition(app::AppState::Live);
                        ++summary.blind_recoveries;
                        emit_event("ok", "WS ticks resumed -> recovered BLIND -> LIVE");
                      }
                    }
                  }
                },
                ev);
          },
          std::chrono::milliseconds(wait_slice_ms));

      if (batch_dirty) {
        emit_telemetry(ticks_processed, ws_connected, feed.reconnects(), intents_sent, fills,
                       stops_amended, &kill);
      }
      if (halted || trigger_manual_kill()) break;

      const core::Nanos now_ns = clock_.now_ns();
      const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
      if (silence_ms >= runtime_cfg_.limits.ws_blind_mode_after_ms &&
          sm.state() == app::AppState::Live) {
        QUICKTRADE_LOG_ERROR("WS feed silent for {} ms -> entering BLIND state", silence_ms);
        consecutive_clean_reconciles = 0;
        sm.transition(app::AppState::Blind);
        ++summary.blind_transitions;
        emit_event("warn",
                   "WS feed silent for " + std::to_string(silence_ms) + " ms -> BLIND");
        emit_telemetry(ticks_processed, ws_connected, feed.reconnects(), intents_sent, fills,
                       stops_amended, &kill);
      }

      const core::Nanos due_ns =
          (sm.state() == app::AppState::Blind)
              ? std::min<core::Nanos>(reconcile_ns, 2'000'000'000LL)
              : reconcile_ns;
      if (!dry_run_shadow_equity &&
          (need_reconcile || (now_ns - last_reconcile_ns) >= due_ns)) {
        const bool event_triggered = need_reconcile;
        need_reconcile = false;
        last_reconcile_ns = now_ns;
        if (perform_reconcile(now_ns, event_triggered, ws_connected,
                              consecutive_clean_reconciles)) {
          emit_telemetry(ticks_processed, ws_connected, feed.reconnects(), intents_sent, fills,
                         stops_amended, &kill);
        }
      }
    }

    feed.stop();
    ws_reconnects = feed.reconnects();
  } else {
    // REST polling fallback loop (--rest-only).
    const int poll_ms = std::max(1, session_cfg_.poll_ms);
    const int reconcile_every = std::max(1, session_cfg_.reconcile_every);
    int consecutive_clean_reconciles = 0;
    int polls = 0;

    auto do_sleep = [&](int ms) {
      if (callbacks_.sleep_fn) {
        callbacks_.sleep_fn(ms, stop_req, kill_req);
      } else {
        default_sleep_interruptible(ms, stop_req, kill_req);
      }
    };

    while (!halted && !stop_req.load(std::memory_order_acquire) &&
           (session_cfg_.max_polls <= 0 || polls < session_cfg_.max_polls)) {
      if (trigger_manual_kill()) break;

      ++polls;
      const core::Nanos now_ns = clock_.now_ns();

      auto mids = exec.fetch_all_mids();
      if (!mids.has_value()) {
        QUICKTRADE_LOG_WARN("hyperliquid allMids poll {} failed: {}", polls, mids.error().message);
        consecutive_clean_reconciles = 0;
        const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
        if (silence_ms >= runtime_cfg_.limits.ws_blind_mode_after_ms &&
            sm.state() == app::AppState::Live) {
          QUICKTRADE_LOG_ERROR("feed silent for {} ms -> entering BLIND state", silence_ms);
          sm.transition(app::AppState::Blind);
          ++summary.blind_transitions;
          emit_event("warn",
                     "REST feed silent for " + std::to_string(silence_ms) + " ms -> BLIND");
          emit_telemetry(ticks_processed, false, 0, intents_sent, fills, stops_amended, &kill);
        }
        do_sleep(poll_ms);
        continue;
      }

      last_good_tick_ns = now_ns;
      if (dry_run_shadow_equity && sm.state() == app::AppState::Blind) {
        sm.transition(app::AppState::Live);
        ++summary.blind_recoveries;
        emit_event("ok", "REST ticks resumed -> recovered BLIND -> LIVE");
      }
      if (!dry_run_shadow_equity &&
          (need_reconcile || polls % reconcile_every == 0 || sm.state() == app::AppState::Blind)) {
        const bool event_triggered = need_reconcile;
        need_reconcile = false;
        (void)perform_reconcile(now_ns, event_triggered, /*feed_healthy=*/true,
                                consecutive_clean_reconciles);
        if (halted) break;
      }

      for (const auto& coin : coins) {
        if (const auto pit = mids->find(coin); pit != mids->end()) {
          if (on_price_tick(coin, pit->second, now_ns)) {
            halted = true;
            break;
          }
        }
      }
      emit_telemetry(ticks_processed, false, 0, intents_sent, fills, stops_amended, &kill);
      if (halted) break;

      if (session_cfg_.max_polls <= 0 || polls < session_cfg_.max_polls) {
        do_sleep(poll_ms);
      }
    }
  }

  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  {
    const core::Nanos end_ns = clock_.now_ns();
    const auto as = account.snapshot();
    journal.write_snapshot({end_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                            as.equity, as.high_water_mark, "checkpoint"});
    journal.put_strategy_state("trailing_stops", trail.serialize_json(), end_ns);
  }

  emit_telemetry(ticks_processed, false, ws_reconnects, intents_sent, fills, stops_amended, &kill);
  emit_event("info", "Hyperliquid session stopped (state=" +
                         std::string(app::to_string(sm.state())) + ")");

  summary.ok = true;
  summary.final_state = sm.state();
  summary.kill_switch_armed = kill.armed();
  summary.kill_reason = kill.armed() ? kill.reason() : std::string{};
  summary.ticks_processed = ticks_processed;
  summary.intents_sent = intents_sent;
  summary.fills = fills;
  summary.stops_amended = stops_amended;
  summary.ws_reconnects = ws_reconnects;
  summary.final_equity_micro = account.equity();
  return summary;
}

}  // namespace quicktrade::venue
