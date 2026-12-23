# Trading Agent Core

Minimal, high-throughput C++20 venue-agnostic trading engine, risk state machine, and deterministic perpetual futures simulator/backtester.

## Architecture

Strategies emit `IntentV1` values only — never orders. Every order crosses a strict fixed-point, HMAC-authenticated safety boundary:

```
MarketTicks -> Strategy -> RiskEngine -> HMAC-SHA256 OrderCommandV1 -> OrderManager -> OrderExecutor
                                                                                         ├── ExchangeSimulator (offline sim/backtest)
                                                                                         └── HyperliquidExecutor (optional live perps adapter)
```

- **Fixed-point arithmetic (`int64_t` / `__int128`)**: micro-USDC (`1e-6`) money/prices and nano-base (`1e-9`) quantities with fast 64-bit magic-multiply `notional()` and `__int128` overflow fallback — zero float drift on PnL, sizing, or equity.
- **Equity formula**: `equity = balance + total_unrealized_pnl + isolated_position_margin`.
- **Risk core**: `StateMachine` (`STARTING -> RECONCILING -> LIVE <-> BLIND -> FLATTENING -> HALTED`), fee/slippage-aware headroom `SizingPolicy` (`round_trip_cost_bps`), total-exposure `LeverageCap`, single-position-per-asset guard, dual-bucket `RateLimiter`, `KillSwitch`, hardware SHA-NI / key-cached HMAC signing (`sign_in_place`), and batched prepared-statement SQLite WAL `Journal`.
- **Built-in strategies** (compiled statically into `propr_core` over an O(1) prefix-sum mirrored `PriceRing` with exact `__int128` rolling variance and integer ER/volatility gates):
  - `adaptive` *(default)* — Kaufman Efficiency Ratio router: `momentum` in trends (`ER >= 0.16`), `range_mr` in ranges (`ER <= 0.11`), flat in the chop transition band (`0.11 < ER < 0.16`).
  - `momentum`, `donchian`, `range_mr` (volatility-scaled `1.5σ` outer-band stop), `ma_cross`.
- **Unified simulator**: `ExchangeSimulator` models longs, shorts, conservative stop-loss / take-profit brackets, optional monotonic fee-covered breakeven promotion (`breakeven_trigger_r_bps`, default `2.0R`) and trailing stops (`trail_distance_r_bps`), fees, slippage, loss-streak telemetry, and adversarial fault injection (`429`, partial fills, dropped/duplicated/stale snapshots, fill latency).

## Benchmarks

Measured with `./build/app/propr_agent --bench` (Release `-O3 -march=native` + LTO, full RiskEngine + HMAC + SQLite WAL + ExchangeSimulator pipeline):

| Benchmark | Measured |
|---|---|
| `PriceRing` push + SMA50 + SMA200 + ATR100 | **2.9 ns / tick** |
| `ULID(x5) + HMAC-SHA256 sign + verify` (SHA-NI) | **1.07 µs / order** |
| 100k ticks end-to-end (`ma_cross`) | **2.4 ms (41.6 M ticks/s)** |
| 100k ticks end-to-end (`range_mr`) | **4.4 ms (22.6 M ticks/s)** |
| 100k ticks end-to-end (`donchian_breakout`) | **4.5 ms (22.5 M ticks/s)** |
| 100k ticks end-to-end (`momentum`) | **4.5 ms (22.0 M ticks/s)** |
| 100k ticks end-to-end (`adaptive`, 234 trades) | **6.6 ms (15.1 M ticks/s)** |

## Build & Test

Requires CMake >= 3.22 and a C++20 compiler (`propr_core` requires zero network/HTTP/TLS libraries). When `libcurl` and `OpenSSL` are present, the optional `propr_hyperliquid` adapter target is automatically built and linked into `propr_agent` (disable with `-DPROPR_ENABLE_HYPERLIQUID=OFF`).

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DPROPR_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Offline Modes

```bash
# Hot-path microbenchmarks + 100k-tick end-to-end throughput per strategy
./build/app/propr_agent --bench

# Synthetic simulator session (default strategy from config/runtime.yaml)
./build/app/propr_agent --sim --ticks 3000 --seed 7 --strategy adaptive

# Generate deterministic CSV and backtest through the full risk + executor stack
./build/backtest/propr_backtest --gen-sample 10000 data/sample_btc.csv
./build/backtest/propr_backtest \
  --strategy adaptive \
  --params strategies/adaptive/params.yaml \
  --data data/sample_btc.csv

# Release-gate drills & multi-regime comparison
./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
```

## Hyperliquid Perps Live Adapter (Testnet-First)

`propr_hyperliquid` implements `exec::OrderExecutor` over Hyperliquid's L1 Exchange API with pure C++20 Ethereum Keccak-256, deterministic MessagePack serialization, RFC 6979 + EIP-2 low-S secp256k1 EIP-712 Phantom Agent signing, persistent HTTP/2 `CurlHttpTransport`, atomic `normalTpsl` bracket orders (entry + SL + TP), and a hard mainnet guard.

```bash
# 1. Read-only Hyperliquid Testnet connectivity & asset precision check (no key required)
./build/app/propr_agent --hl-info-check

# 2. Testnet dry-run: live market data + account reconcile + full EIP-712 signing, zero POST /exchange
export HYPERLIQUID_PRIVATE_KEY="0x..."
./build/app/propr_agent --live-hl --dry-run --asset BTC --strategy adaptive

# 3. Live Hyperliquid Testnet session (default network: https://api.hyperliquid-testnet.xyz)
./build/app/propr_agent --live-hl --asset BTC --strategy adaptive --poll-ms 2000

# 4. Mainnet is blocked by default unless explicitly opted in with BOTH flags (or PROPR_ALLOW_MAINNET=1)
./build/app/propr_agent --live-hl --mainnet --i-understand-mainnet --asset BTC
```

## Plugging In Another Live Venue Adapter

1. Implement the 3-method `propr::exec::OrderExecutor` interface (`place`, `cancel_all`, `close`) in [include/propr/exec/order_executor.h](include/propr/exec/order_executor.h).
2. Keep venue transport/crypto code in a separate library layered on top of `propr_core` (following `propr_hyperliquid` in `include/propr/venue/` and `src/venue/`).
3. Parse and format wire decimals strictly with `core::parse_*` / `core::format_*` in [include/propr/core/decimal.h](include/propr/core/decimal.h).
