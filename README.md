# Trading Agent Core

Pure C++20 venue-agnostic trading engine, risk state machine, and deterministic perp simulator/backtester.

## Architecture

Every strategy emits `IntentV1`s — never orders. Orders cross a strict safety boundary:

```
MarketTicks -> Strategy -> RiskEngine -> HMAC-signed OrderCommandV1 -> OrderManager -> OrderExecutor
                                                                                         ├── ExchangeSimulator (offline sim/backtest)
                                                                                         └── [Future Venue API Adapter]
```

- **Fixed-point money/prices (`int64_t`)**: micro-USDC (`1e-6`) and nano-base quantities (`1e-9`) with `__int128` intermediates — zero float drift on PnL, sizing, or equity.
- **Equity formula**: `equity = balance + total_unrealized_pnl + isolated_position_margin`.
- **Risk core**: `StateMachine` (`STARTING -> RECONCILING -> LIVE <-> BLIND -> FLATTENING -> HALTED`), fee- and slippage-aware headroom `SizingPolicy` (`round_trip_cost_bps`), total-exposure `LeverageCap`, single-position-per-asset guard, `RateLimiter` (normal + reserved flatten bucket), `KillSwitch`, zero-heap stack HMAC signing, and SQLite WAL `Journal` with cached prepared statements and batched transactions.
- **Built-in strategies**: `adaptive` (default — Kaufman Efficiency Ratio regime router composing `momentum` in directional trends and `range_mr` in mean-reverting ranges with a flat chop dead zone), `momentum`, `donchian`, `range_mr`, and `ma_cross`, compiled directly into `propr_core` over an O(1) prefix-sum L1-resident mirrored `PriceRing`.
- **Unified simulator**: `ExchangeSimulator` models longs, shorts, conservative stop-loss & take-profit brackets, optional monotonic fee-covered breakeven promotion (`breakeven_trigger_r_bps`) and trailing stops (`trail_distance_r_bps`), slippage, fees, `Account` position mirror updates, and adversarial fault injection (`429`, partial fills, dropped/duplicated/stale snapshots, fill latency).

## Build & Test

Requires CMake >= 3.22 and a C++20 compiler (no network/HTTP libraries required).

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DPROPR_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Offline Modes & Benchmarks

```bash
# Hot-path microbenchmarks + 100k-tick end-to-end throughput per strategy
./build/app/propr_agent --bench

# Synthetic simulator session (uses adaptive strategy + unified ExchangeSimulator)
./build/app/propr_agent --sim --ticks 3000 --seed 7 --strategy adaptive

# Generate deterministic CSV and backtest through the exact same risk + executor stack
./build/backtest/propr_backtest --gen-sample 10000 data/sample_btc.csv
./build/backtest/propr_backtest \
  --strategy adaptive \
  --params strategies/adaptive/params.yaml \
  --data data/sample_btc.csv

# Release-gate drills & multi-regime strategy comparison
./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
```

## Plugging In a Venue / Broker API Later

Implement the 3-method `propr::exec::OrderExecutor` interface (`place`, `cancel_all`, `close`) in [include/propr/exec/order_executor.h](include/propr/exec/order_executor.h), push market/account/position updates into `propr::core::EventBus` (which supports event-driven `wait_and_drain`), and format fixed-point decimals with `core::format_price_micro` / `core::format_qty_nano`.
