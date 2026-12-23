# Trading Agent Core — Engineering Invariants

Pure C++20 venue-agnostic trading engine, risk state machine, and deterministic perp simulator/backtester. Read before changing anything: the rules below are load-bearing invariants.

## Mission

Keep the core engine minimal, fast, and survival-first (state machine, risk engine, signed commands, SQLite WAL journal, built-in strategies, deterministic simulator/backtester) completely decoupled from any broker or exchange API. Live exchange adapters plug in strictly behind `exec::OrderExecutor` + `core::EventBus`.

Survival > peak P&L. The product is the safety state machine; strategies and execution venues are interchangeable.

## Invariants

### Equity formula
```
equity = balance + total_unrealized_pnl + isolated_position_margin
```
Implemented once in `src/account/account.cpp` (`Account::equity()`, `Account::snapshot()`, `Account::fast_metrics()`). Every drawdown check, kill switch, and sizing cap uses this formula.

### Fixed-point money, price, and quantity
- Never use binary floats for money, PnL, margin, order prices, or quantities.
- `core::Money` and `core::Price`: `int64_t` micro-units (`1 USDC = 1_000_000`).
- `core::Qty`: `int64_t` nano-units (`1 BTC = 1_000_000_000`).
- `core::notional()` uses a fast 64-bit path when `p * q` fits in `uint64_t` with exact `__int128` overflow fallback.
- Use `core::parse_*` / `core::format_*` (`core/decimal.h`) at any external wire boundary.
- UTC everywhere (`core::Clock`, `spdlog::pattern_time_type::utc`).

### Single canonical schema (`schemas/v1.h`)
All cross-module messages and `core::EventBus` events live in `include/propr/schemas/v1.h`:
`TickV1`, `AccountSnapshotV1`, `IntentV1`, `OrderCommandV1`, `RiskDecisionV1`, `ExecutionReportV1`, `FillV1`, `PositionUpdateV1`, `KillSwitchTripV1`, `ReconcileDivergenceV1`, `DailyResetV1`, `WsStatusV1`.
Never reorder fields in `src/schemas/sign.cpp::format_canonical` without bumping `kVersion`.

### Dataflow
```
MarketTicks / Feed  -->  EventBus (lock-free MPSC + event-driven wait_and_drain)
                              |
                              v
                        Strategy (static registry, O(1) prefix-sum + __int128 variance PriceRing)
                          ├── adaptive (ER router: momentum / range_mr / flat)
                          └── momentum | donchian | range_mr | ma_cross
                          -> emits IntentV1 (never orders)
                              |
                              v
                        RiskEngine (StateMachine, KillSwitch, RateLimiter,
                                    stop-side geometry, single-position guard,
                                    fee/slippage-aware SizingPolicy, LeverageCap,
                                    SHA-NI key-cached HMAC sign_in_place)
                          -> emits RiskDecisionV1 with signed OrderCommandV1
                              |
                              v
                        OrderManager (zero-heap HMAC verify, TTL, StateMachine;
                                      batched prepared-statement SQLite WAL Journal)
                              |
                              v
                        OrderExecutor (venue boundary)
                          ├── sim::ExchangeSimulator (longs, shorts, brackets,
                          │   monotonic breakeven & trailing stops, faults)
                          └── venue::HyperliquidExecutor (optional propr_hyperliquid lib:
                              Keccak-256 + MsgPack + RFC 6979 EIP-712 + HTTP/2 + normalTpsl)
```

### State machine (`app::StateMachine`)
```
STARTING -> RECONCILING -> LIVE -+-> BLIND ----+-> FLATTENING -> HALTED
                                 |             |
                                 +<- LIVE <----+
                                 +-> FLATTENING -> HALTED
any -> HALTED
```
- `LIVE`: only state permitting new entries.
- `BLIND`: flatten allowed, new entries rejected (`RiskReasonV1::StateNotLive`).
- `FLATTENING`: kill switch tripped, flatten in flight (`OrderManager::flatten_all(account)`).
- `HALTED`: terminal.

### Risk controls
- Fee- and slippage-aware headroom sizing: risk per trade `<= min(2% equity, 25% daily_headroom, 10% overall_headroom)`, dividing risk budget by `|entry - stop| + ceil(entry * round_trip_cost_bps / 10000)` in exact `__int128`.
- Stop-loss must lie strictly on the loss side of entry (`stop < entry` for longs, `stop > entry` for shorts).
- Single position per asset by default (`allow_position_stacking = false`).
- Leverage cap checks total portfolio exposure + new order notional.
- Monotonic breakeven promotion (`breakeven_trigger_r_bps`, default `20000` = `2.0R`) and optional trailing stop (`trail_distance_r_bps`, default `0`) update only after conservative stop/TP evaluation and never widen stops.
- Floating-loss and daily-loss kill switches trip at 70% of headroom consumed.
- Token bucket reserves dedicated capacity for emergency flattens (`normal` vs `reserved`).

### Venue isolation & mainnet safety
- `propr_core` must never link libcurl, OpenSSL, or any network library. Live exchange adapters live in separate optional CMake targets (`propr_hyperliquid` under `include/propr/venue/` and `src/venue/`).
- `HyperliquidExecutor` defaults to Testnet (`api.hyperliquid-testnet.xyz`, EIP-712 `source="b"`) and refuses Mainnet unless BOTH `mainnet=true` AND `allow_mainnet=true` (`--mainnet --i-understand-mainnet` or `PROPR_ALLOW_MAINNET=1`).
- Never log or commit `HYPERLIQUID_PRIVATE_KEY`; `HyperliquidSigner` zeroes key memory on destruction via `OPENSSL_cleanse`.

## Build, Test, and Benchmark

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DPROPR_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
./build/tests/test_hyperliquid
./build/app/propr_agent --bench
./build/app/propr_agent --sim --ticks 3000 --seed 7 --strategy adaptive
./build/app/propr_agent --hl-info-check
```
