# QuickTrade — System Design & Architecture (`docs/DESIGN.md`)

## Layered Module Boundaries

```
           apps/agent (quicktrade_agent)                 apps/backtest (quicktrade_backtest)
                       |                                                  |
         +-------------+-------------+                                    |
         |                           |                                    |
         v                           v                                    |
adapters/control             adapters/hyperliquid                         |
(quicktrade_control)         (quicktrade_hyperliquid)                     |
Loopback HTTP/1.1 + UI       Keccak-256, MsgPack, EIP-712,                |
(optional; zero extra deps)  libcurl HTTP/2, OpenSSL TLS WS               |
         |                           |                                    |
         +-------------+-------------+------------------------------------+
                       v
            engine/ (quicktrade_core)
  PURE C++20 — ZERO NETWORK / HTTP / TLS / SOCKET DEPS
  Schemas, Clock/ULID/Decimal/SHA-NI HMAC, EventBus, Account,
  StateMachine, RiskEngine, KillSwitch, TrailingStopTracker,
  OrderManager, SQLite WAL Journal, Strategies, ExchangeSimulator
```

## Canonical Dataflow & Fixed-Point Accounting

1. **Fixed-point types:** `core::Money` and `core::Price` are `int64_t` micro-units (`1e-6` USDC). `core::Qty` is `int64_t` nano-units (`1e-9` base asset). `core::notional(p, q)` uses a fast 64-bit path with `__int128` overflow fallback. Wire formatters (`format_hl_size`) always truncate **down** so exchange order size never exceeds risk-approved size.
2. **Single equity formula (`Account`):**
   ```
   equity = balance + total_unrealized_pnl + isolated_position_margin
   ```
   Live Hyperliquid reconciliation solves `balance = accountValue - total_upnl - iso_margin` so local `Account::equity()` matches exchange equity to the exact micro-USDC.
3. **Lock-free `EventBus`:** Single canonical `schemas/v1.h` message variant (`TickV1`, `FillV1`, `OrderUpdateV1`, `PositionUpdateV1`, `WsStatusV1`, etc.) pushed via moodycamel MPSC queue and consumed via event-driven `wait_and_drain()`.

## Survival State Machine & Risk Pipeline

```
STARTING -> RECONCILING -> LIVE <---> BLIND -> FLATTENING -> HALTED
                            |                                  ^
                            +----------------> FLATTENING -----+
any -> HALTED
```

- **`LIVE`:** Only state allowing new entries.
- **`BLIND`:** Triggered on WebSocket drop or tick silence (`ws_blind_mode_after_ms: 10000`). Blocks new entries (`StateNotLive`), permits emergency flattens, and recovers to `LIVE` only after consecutive clean exchange reconciliations.
- **`FLATTENING` -> `HALTED`:** Triggered at 70% daily or overall drawdown headroom consumption (`floating_loss_trip_bps`, `daily_loss_trip_bps`) or manual UI/signal kill; executes `OrderManager::flatten_all(account)` via reserved rate-limiter capacity before entering terminal `HALTED`.

### Portfolio Risk Controls (`RiskEngine` + `config/runtime.yaml`)
- **Equal-dollar volatility-normalized sizing:** `IntentV1::quantity_nano == 0` delegates full sizing to `RiskEngine`, dividing risk budget `<= min(2% equity, 25% daily_headroom, 10% overall_headroom)` by `|entry - stop| + round_trip_cost` (`26 bps`) in exact `__int128`.
- **Linear drawdown throttling:** Scales trade risk smoothly from 100% down to `25%` (`drawdown_min_scale_bps: 2500`) once overall DD exceeds `30%` (`drawdown_throttle_start_bps: 3000`).
- **Portfolio Open Heat (`Position::open_heat_micro()`):** Caps simultaneous mark-to-stop loss exposure across all open positions at `20%` of remaining overall headroom (`max_portfolio_open_risk_bps: 2000`). Heat frees automatically as breakeven/trailing stops lock in gains.
- **Concentration & streak guards:** Single position per asset (`allow_position_stacking = false`), `max_open_positions: 3`, total portfolio `LeverageCap` (3x BTC/ETH, 2x other), and `loss_streak_trigger: 3` -> `1800s` entry cooldown.
- **Zero-heap command authenticity:** `RiskEngine` signs `OrderCommandV1` via `sign_in_place()` using a trivially-destructible `thread_local HmacKeyCache` (SHA-NI accelerated on x86-64); `OrderManager` verifies HMAC, TTL, and `StateMachine` before touching any `OrderExecutor`.

## Live Trailing Stops, Unified Session Engine & SQLite WAL Recovery

- **Empirical tuning rationale:** On real 21-day 15m Hyperliquid Mainnet `BTC,ETH,SOL` candles, correlated multi-asset reversals tripped the `$210` kill switch when stops stayed static until `2.0R`. Combining `1.2R` fee-covered breakeven promotion (`breakeven_trigger_r_bps: 12000`), `1.2R` monotonic trailing (`trail_distance_r_bps: 12000`), and `20%` Open Heat cut max drawdown by **69.4%** (`$210.27 HALTED` -> `$64.44 LIVE`) and swung net PnL by `+$104.14`.
- **Single canonical stop-tightening & live session engines:** Both `ExchangeSimulator` and `risk::TrailingStopTracker` share `risk::evaluate_stop_tightening()` so backtest and live R-multiple math stay bit-exact. Both CLI (`HyperliquidRunner`) and Web Dashboard (`SessionController`) delegate live Hyperliquid execution to a single unified `venue::HyperliquidSession` engine — guaranteeing identical orphan-order sweeps, `reconcile_unresolved()`, live WS mid propagation to `close()`, `TrailingStopTracker` L1 `modify` amendments, WS disconnect/silence `BLIND` guards, and WAL checkpoints across every entrypoint.
- **Deterministic live-venue replay & restart recovery:** `Journal::reconstruct_state()` restores HWM, same-UTC-day `daily_reset` baseline, active loss-streak cooldown, trailing watermarks, and unresolved intents, while `OrderManager::reconcile_unresolved()` cross-checks unresolved commands against live venue open orders before transitioning `RECONCILING -> LIVE`. `tests/integration/test_hyperliquid_session_replay.cpp` exercises the full production `HyperliquidSession` offline against an in-process mock Hyperliquid L1 exchange (`HttpTransport` + `WsTransport` + atomic fake clock).
