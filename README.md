# QuickTrade

Minimal, high-throughput C++20 trading engine, survival-first risk state machine, deterministic perpetual futures simulator/backtester, and optional Hyperliquid Perps live `OrderExecutor`.

## Architecture

Strategies emit `IntentV1` values only — never orders. Every order crosses a fixed-point, HMAC-authenticated safety boundary before reaching any execution venue:

```
MarketTicks -> Strategy -> RiskEngine -> HMAC-SHA256 OrderCommandV1 -> OrderManager -> OrderExecutor
                                                                                         ├── sim::ExchangeSimulator   (offline sim / backtest)
                                                                                         └── venue::HyperliquidExecutor (optional live perps)
```

### Core Guarantees (`quicktrade_core`, zero network dependencies)
- **Fixed-point arithmetic (`int64_t` / `__int128`)**: micro-USDC (`1e-6`) money/prices and nano-base (`1e-9`) quantities with fast 64-bit `core::notional()` and exact `__int128` fallback — zero floating-point drift on PnL, sizing, or equity.
- **Single equity formula**: `equity = balance + total_unrealized_pnl + isolated_position_margin`.
- **Survival-first risk core**: `StateMachine` (`STARTING -> RECONCILING -> LIVE <-> BLIND -> FLATTENING -> HALTED`), fee/slippage-aware headroom `SizingPolicy` (`round_trip_cost_bps`), total-exposure `LeverageCap`, single-position-per-asset guard, dual-bucket `RateLimiter` (`normal` vs `reserved`), `KillSwitch`, hardware SHA-NI / key-cached HMAC signing (`sign_in_place`), and batched prepared-statement SQLite WAL `Journal`.
- **Unified simulator**: `ExchangeSimulator` models longs, shorts, conservative stop-loss / take-profit brackets, optional monotonic fee-covered breakeven promotion (`breakeven_trigger_r_bps`, default `2.0R`) and trailing stops (`trail_distance_r_bps`), fees, slippage, loss-streak telemetry, and adversarial fault injection (`429`, partial fills, dropped/duplicated/stale snapshots, fill latency).

## Repository Layout

| Path | Target | Responsibility |
|---|---|---|
| `include/quicktrade/{core,account,risk,exec,schemas,persist,config,log,strategy,sim,app}/` + `src/` | `quicktrade_core` | Zero-network-dep engine, risk core, schemas, SQLite WAL journal, `ExchangeSimulator`, `SimRunner` |
| `strategies/{adaptive,momentum,range_mr,donchian,ma_cross}/` | `quicktrade_core` | Built-in strategies & YAML parameter configs (statically registered) |
| `include/quicktrade/venue/` + `src/venue/` | `quicktrade_hyperliquid` *(optional)* | Hyperliquid L1 crypto (Keccak-256, MsgPack, RFC 6979 EIP-712), HTTP/2 `CurlHttpTransport`, RFC 6455 TLS `WsClient`, `HyperliquidWsFeed`, `HyperliquidExecutor`, `HyperliquidRunner` |
| `include/quicktrade/control/` + `src/control/` | `quicktrade_control` *(optional)* | Zero-dep loopback HTTP/1.1 server, `SessionController` JSON API, embedded one-click web dashboard (`--serve`) |
| `scripts/` | — | One-click browser launchers ([start.ps1](scripts/start.ps1) for Windows, [start.sh](scripts/start.sh) for Linux/macOS) |
| `app/main.cpp` | `quicktrade_agent` | CLI runner for `--sim`, `--bench`, `--serve`, `--hl-info-check`, `--hl-ws-check`, and `--live-hl` |
| `backtest/` | `quicktrade_backtest` | Historical CSV tick feeder + JSON backtest report generator |
| `tests/{unit,integration}/` | `ctest` (95 tests) | Unit tests, property invariants, kill-switch/simulator drills, strategy comparison, Hyperliquid crypto/HTTP/WS tests, control-plane TCP tests |
| `config/` | — | [runtime.yaml](config/runtime.yaml) risk/strategy defaults and [.env.example](config/.env.example) |

## Built-in Strategies

All strategies run over an O(1) prefix-sum mirrored `PriceRing` with exact `__int128` rolling variance and integer ER/volatility gates:

| Strategy (`--strategy`) | Regime / Style | Key Mechanics | Params |
|---|---|---|---|
| `adaptive` *(default)* | Kaufman ER router | Routes `ER >= 0.16` -> `momentum`, `ER <= 0.11` -> `range_mr`, flat in chop (`0.11 < ER < 0.16`) | [strategies/adaptive/params.yaml](strategies/adaptive/params.yaml) |
| `momentum` | Trend breakout | Fast/slow MA + breakout confirm, `15x` tick-ATR stop, `3.0R` TP, `min_tp_bps` fee hurdle | [strategies/momentum/params.yaml](strategies/momentum/params.yaml) |
| `range_mr` | Mean reversion | `2.2σ` Bollinger fade, volatility-scaled `1.5σ` outer-band stop, ER trend veto | [strategies/range_mr/params.yaml](strategies/range_mr/params.yaml) |
| `donchian` (`donchian_breakout`) | Channel breakout | 200-tick Donchian channel, 50%-width stop, `3.0R` TP, ER chop filter | [strategies/donchian/params.yaml](strategies/donchian/params.yaml) |
| `ma_cross` | Crossover baseline | 30/120 SMA cross with ER filter and `3.0R` TP | [strategies/ma_cross/params.yaml](strategies/ma_cross/params.yaml) |

## Benchmarks

Measured with `./build/app/quicktrade_agent --bench` (Release `-O3 -march=native` + LTO, full RiskEngine + HMAC + SQLite WAL + ExchangeSimulator pipeline; **95/95 CTest passing**):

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

Requires **CMake >= 3.22** and a **C++20** compiler (`quicktrade_core` needs no HTTP/TLS libraries). When `libcurl` and `OpenSSL` are installed, `quicktrade_hyperliquid` is built and linked into `quicktrade_agent` automatically.

```bash
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

| CMake Option | Default | Effect |
|---|---|---|
| `QUICKTRADE_WERROR` | `OFF` | Treat compiler warnings as errors (`-Werror`) |
| `QUICKTRADE_NATIVE_ARCH` | `ON` | Enable `-O3 -march=native -fno-math-errno` in Release |
| `QUICKTRADE_LTO` | `ON` | Enable target-scoped LTO on core/app/backtest/hyperliquid in Release |
| `QUICKTRADE_ENABLE_HYPERLIQUID` | `ON` | Build `quicktrade_hyperliquid` when `CURL` + `OpenSSL` are found |
| `QUICKTRADE_ENABLE_CONTROL` | `ON` | Build zero-dep loopback HTTP control plane & one-click web UI (`--serve`) |

Convenience shortcuts via [Makefile](Makefile) (`make test`, `make bench`, `make sim`, `make backtest`, `make hl-info`) and [Dockerfile](Dockerfile) (`docker build -t quicktrade .`) are also included.

## One-Click Web Control Terminal (`--serve`)

Launch the embedded local web dashboard (zero npm/Node/Python build steps, loopback-only `127.0.0.1:8080` by default) with one-click start/stop, strategy & mode selector (`Offline Simulator` or `Hyperliquid Testnet WS`), live SVG equity curve, open positions, live event stream, on-demand 50k benchmark, Testnet ping, and an **Emergency KILL & FLATTEN** button:

```bash
# Windows (PowerShell): builds if needed, launches server, and opens browser
.\scripts\start.ps1

# Linux / macOS: builds if needed, launches server, and opens browser
./scripts/start.sh

# Or directly from the binary:
./build/app/quicktrade_agent --serve --port 8080
```

## Offline Modes

```bash
# Hot-path microbenchmarks + 100k-tick end-to-end throughput per strategy
./build/app/quicktrade_agent --bench

# Synthetic simulator session
./build/app/quicktrade_agent --sim --ticks 3000 --seed 7 --strategy adaptive

# Generate deterministic CSV and backtest through the full risk + executor stack
./build/backtest/quicktrade_backtest --gen-sample 10000 data/sample_btc.csv
./build/backtest/quicktrade_backtest \
  --strategy adaptive \
  --params strategies/adaptive/params.yaml \
  --data data/sample_btc.csv

# Release-gate drills & unit suites
./build/tests/test_kill_switch_drill
./build/tests/test_simulator_drill
./build/tests/test_strategy_sim
./build/tests/test_hyperliquid
./build/tests/test_hyperliquid_ws
./build/tests/test_control_server
```

## Hyperliquid Perps Live Adapter (Testnet-First)

`quicktrade_hyperliquid` implements `exec::OrderExecutor` directly against Hyperliquid's L1 Exchange API:
- **Zero-trust cryptography**: pure C++20 Ethereum Keccak-256 (`0x01` domain pad), deterministic MessagePack serialization matching `hyperliquid-python-sdk` key order, EIP-712 Phantom Agent signing (`chainId=1337`, `source="b"` testnet / `"a"` mainnet), RFC 6979 + EIP-2 low-S secp256k1 signatures, and `OPENSSL_cleanse` key zeroing on destruction.
- **Persistent HTTP/2 + RFC 6455 TLS WebSocket**: `CurlHttpTransport` reuses TLS/HTTP2 sessions for `/info` & `/exchange`, while `HyperliquidWsFeed` streams real-time `allMids` ticks and live `userFills` directly into `core::EventBus::wait_and_drain()` over `OpenSSL::SSL` (with 25s heartbeats, `isSnapshot` filtering, `tid` deduplication, exponential-backoff reconnect, and instant `LIVE -> BLIND` protection on drop).
- **Exact wire precision & atomic brackets**: resolves asset IDs and `szDecimals` dynamically from `/info` `meta` (handling testnet vs mainnet ID differences automatically), enforces `<= 5` significant figures & `<= 6 - szDecimals` decimals in pure integer math, truncates sizes down to never exceed risk limits, and submits entry + SL + TP atomically via `grouping="normalTpsl"`.
- **Hard mainnet guard**: defaults to **Testnet** (`https://api.hyperliquid-testnet.xyz` / `wss://api.hyperliquid-testnet.xyz/ws`) and refuses **Mainnet** unless BOTH `--mainnet` AND `--i-understand-mainnet` (or `QUICKTRADE_ALLOW_MAINNET=1`) are supplied.

```bash
# 1. Read-only Hyperliquid Testnet REST & WebSocket smoke checks (no key required)
./build/app/quicktrade_agent --hl-info-check
./build/app/quicktrade_agent --hl-ws-check --asset BTC

# 2. Testnet dry-run: live WebSocket market data + account reconcile + full EIP-712 signing, zero POST /exchange
export HYPERLIQUID_PRIVATE_KEY="0x..."
./build/app/quicktrade_agent --live-hl --dry-run --asset BTC --strategy adaptive

# 3. Live Hyperliquid Testnet session (WebSocket default; pass --rest-only for REST polling fallback)
./build/app/quicktrade_agent --live-hl --asset BTC --strategy adaptive

# 4. Mainnet (blocked unless explicitly opted in with both flags)
./build/app/quicktrade_agent --live-hl --mainnet --i-understand-mainnet --asset BTC
```

### CLI Flags (`quicktrade_agent`)

| Flag | Default | Description |
|---|---|---|
| `--config PATH` | `config/runtime.yaml` | Risk limits, rules, log/journal paths, and strategy list |
| `--sim` | *(default mode)* | Run offline synthetic simulator session |
| `--bench` | `false` | Run microbenchmarks + 100k-tick throughput across all strategies |
| `--serve` | `false` | Start local loopback HTTP control plane & one-click web UI |
| `--port N` / `--bind IP` | `8080` / `127.0.0.1` | Listen port and bind address for `--serve` |
| `--hl-info-check` | `false` | Read-only Hyperliquid REST `/info` (`meta` + `allMids`) smoke check |
| `--hl-ws-check` | `false` | Read-only Hyperliquid WebSocket `allMids` streaming smoke check |
| `--ws-seconds N` | `6` | Duration in seconds for `--hl-ws-check` |
| `--live-hl` | `false` | Run live Hyperliquid Perps session (defaults to Testnet + WebSocket) |
| `--rest-only` | `false` | Use REST polling instead of WebSocket in `--live-hl` mode |
| `--dry-run` | `false` | Run full live reconcile + EIP-712 signing without sending `POST /exchange` |
| `--mainnet` | `false` | Target `https://api.hyperliquid.xyz` (requires `--i-understand-mainnet`) |
| `--i-understand-mainnet` | `false` | Explicit safety opt-in paired with `--mainnet` |
| `--asset COIN` | `BTC` | Perp symbol to monitor and trade in `--live-hl` / `--hl-ws-check` |
| `--poll-ms N` | `2000` | REST poll interval in ms for `--rest-only` (clamped `>= 250`) |
| `--max-polls N` | `0` | Exit after `N` ticks/polls (`0` = run until `SIGINT`/`SIGTERM` or kill-switch trip) |
| `--strategy NAME` | config default | Override strategy (`adaptive`, `momentum`, `range_mr`, `donchian`, `ma_cross`) |
| `--params PATH` | config default | Override strategy YAML params file |
| `--journal PATH` | `:memory:` / config | SQLite WAL journal path |
| `--ticks N` / `--seed S` | `2000` / `42` | Synthetic tick count and RNG seed for `--sim` |
| `--gen-sample N OUT.csv` | — | Write deterministic synthetic CSV ticks |

### Environment Variables

Copy [config/.env.example](config/.env.example) to `.env` (gitignored; never commit keys):

| Variable | Required | Description |
|---|---|---|
| `HYPERLIQUID_PRIVATE_KEY` | For `--live-hl` | 32-byte hex key (`0x...` or 64 hex chars) of wallet or delegated API agent wallet |
| `HYPERLIQUID_ACCOUNT_ADDRESS` | Optional | Master account `0x...` address when signing via a delegated Hyperliquid API agent wallet |
| `HYPERLIQUID_VAULT_ADDRESS` | Optional | Subaccount or vault `0x...` address (included in L1 `action_hash` and `vaultAddress`) |
| `QUICKTRADE_ALLOW_MAINNET` | Optional | Set to `1` as env alternative to `--i-understand-mainnet` (still requires `--mainnet`) |
| `QUICKTRADE_HMAC_SECRET` | Optional | Override internal `RiskEngine <-> OrderManager` session HMAC secret |

## Adding Another Venue Adapter

1. Implement the 3-method `quicktrade::exec::OrderExecutor` interface (`place`, `cancel_all`, `close`) in [include/quicktrade/exec/order_executor.h](include/quicktrade/exec/order_executor.h).
2. Place transport and signing code in a separate optional CMake library layered on top of `quicktrade_core` (following `quicktrade_hyperliquid` in `include/quicktrade/venue/` and `src/venue/`).
3. Parse and format wire decimals strictly with `core::parse_*` / `core::format_*` in [include/quicktrade/core/decimal.h](include/quicktrade/core/decimal.h).
