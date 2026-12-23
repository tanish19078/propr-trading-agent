# Trading Agent Core

Pure C++20 venue-agnostic trading engine, risk state machine, and deterministic perp simulator/backtester. Read this file before changing anything: the rules below are load-bearing invariants.

## Mission

Build a fast, battle-tested, survival-first trading core (state machine, risk engine, signed commands, journal, strategies, deterministic simulator/backtester) completely decoupled from any specific broker/exchange API. Plug in a live exchange adapter behind `exec::OrderExecutor` + `core::EventBus` only once the core system and strategies are proven offline.

Survival > peak P&L. The product is the safety state machine; both strategies and execution venues are interchangeable.

## Architectural Invariants

### Equity formula
```
equity = balance + total_unrealized_pnl + isolated_position_margin
```
Implemented once in `src/account/account.cpp::Account::equity()` (and `Account::snapshot()`). Every drawdown check, kill switch, and sizing decision uses this formula.

### Fixed-point money, price, and quantity
- Never use binary floats for money, PnL, margin, order prices, or quantities.
- `core::Money` and `core::Price`: `int64_t` micro-units (`1 USDC = 1_000_000`).
- `core::Qty`: `int64_t` nano-units (`1 BTC = 1_000_000_000`).
- Intermediate products use `__int128`.
- Use `core::parse_*` and `core::format_*` in `core/decimal.h` at any future exchange wire boundary.
- UTC everywhere (`core::Clock`, `spdlog::pattern_time_type::utc`).

### Single canonical schema (`schemas/v1.h`)
All cross-module messages and `core::EventBus` events live in `include/propr/schemas/v1.h`:
`TickV1`, `AccountSnapshotV1`, `IntentV1`, `OrderCommandV1`, `RiskDecisionV1`, `ExecutionReportV1`, `FillV1`, `PositionUpdateV1`, `KillSwitchTripV1`, `ReconcileDivergenceV1`, `DailyResetV1`, `WsStatusV1`.
Never reorder fields in `schemas/sign.cpp::canonical_for_hmac` without bumping `kVersion`.

### Dataflow
```
MarketTicks / Feed  -->  EventBus (lock-free MPSC + event-driven wait_and_drain)
                              |
                              v
                        Strategy (built-in static registry, O(1) prefix-sum PriceRing)
                          ├── adaptive (ER regime router: momentum / range_mr / flat)
                          └── momentum | donchian | range_mr | ma_cross
                          -> emits IntentV1 (never orders)
                              |
                              v
                        RiskEngine (StateMachine, KillSwitch, RateLimiter,
                                    stop-side geometry, single-position guard,
                                    fee/slippage-aware headroom SizingPolicy,
                                    total-exposure LeverageCap, stack-buffer HMAC)
                          -> emits RiskDecisionV1 with HMAC-signed OrderCommandV1
                              |
                              v
                        OrderManager (verifies HMAC, expiry, StateMachine;
                                      batched prepared-statement SQLite WAL Journal)
                              |
                              v
                        OrderExecutor (abstract venue boundary)
                          ├── sim::ExchangeSimulator (longs, shorts, brackets,
                          │   monotonic breakeven & trailing stops, faults)
                          └── [Future Live Exchange Adapter]
```

### State machine (`app::StateMachine`)
```
STARTING -> RECONCILING -> LIVE -+-> BLIND ----+-> FLATTENING -> HALTED
                                 |             |
                                 +<- LIVE <----+
                                 +-> FLATTENING -> HALTED
any -> HALTED
```
- `LIVE`: only state allowing new entries.
- `BLIND`: flatten allowed, new entries rejected (`RiskReasonV1::StateNotLive`).
- `FLATTENING`: kill switch tripped, flatten in flight (`OrderManager::flatten_all(account)`).
- `HALTED`: terminal.

### Risk rules
- Fee- and slippage-aware headroom sizing: risk per trade `<= min(2% equity, 25% daily_headroom, 10% overall_headroom)`, dividing risk budget by `|entry - stop| + ceil(entry * round_trip_cost_bps / 10000)` in exact `__int128` math.
- Stop-loss must lie on the loss side of entry (`stop < entry` for longs, `stop > entry` for shorts).
- Single position per asset by default (`allow_position_stacking = false`).
- Leverage cap checks total portfolio exposure + new order notional.
- Optional monotonic breakeven promotion (`breakeven_trigger_r_bps`, default `20000` = `2.0R` in `config/runtime.yaml`) and trailing stop (`trail_distance_r_bps`, default `0`) tighten stops only after conservative stop/TP evaluation and never widen stops.
- Floating-loss and daily-loss kill switches trip at 70% of headroom consumed.
- Token bucket reserves dedicated capacity for emergency flattens (`normal` vs `reserved`).

## Build, Test, and Run

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DPROPR_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# Release-gate drills, multi-regime comparison, and hot-path benchmarks
./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
./build/app/propr_agent --bench

# Offline simulator & CSV backtester (same ExchangeSimulator + RiskEngine stack)
./build/app/propr_agent --sim --ticks 3000 --seed 7 --strategy adaptive
./build/backtest/propr_backtest --gen-sample 10000 data/sample_btc.csv
./build/backtest/propr_backtest \
  --strategy adaptive \
  --params strategies/adaptive/params.yaml --data data/sample_btc.csv
```
