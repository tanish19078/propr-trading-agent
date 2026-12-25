# QuickTrade — Engineering Invariants (`AGENTS.md`)

Pure C++20 trading engine, survival-first risk state machine, deterministic perpetual futures simulator/backtester, optional Hyperliquid Perps L1 adapter, and one-click local control terminal. Read before changing anything: the rules below are load-bearing invariants.

## Mission

Keep `quicktrade_core` (`engine/`) minimal, fast, and survival-first (state machine, risk engine, signed commands, SQLite WAL journal, built-in strategies, deterministic simulator/backtester) with **zero network/HTTP/TLS dependencies**. Live exchange adapters and UI servers live exclusively under `adapters/` behind `exec::OrderExecutor` + `core::EventBus`.

Survival > peak P&L. The product is the safety state machine; strategies and execution venues are interchangeable.

## Directory Boundaries

- `engine/` (`quicktrade_core`): Pure C++20 core headers (`engine/include/quicktrade/`), sources (`engine/src/`), and statically linked strategies (`engine/strategies/`). **Never add network, HTTP, TLS, or socket libraries here.**
- `adapters/hyperliquid/` (`quicktrade_hyperliquid`): Hyperliquid Perps L1 signing (Keccak-256, MsgPack, RFC 6979 EIP-712), HTTP/2 `CurlHttpTransport`, RFC 6455 TLS `WsClient`, `HyperliquidWsFeed`, `HyperliquidExecutor`, `HyperliquidRunner`.
- `adapters/control/` (`quicktrade_control`): Loopback HTTP/1.1 `LocalHttpServer`, `SessionController`, embedded one-click web dashboard, `ControlRunner`.
- `apps/agent/` (`quicktrade_agent`) & `apps/backtest/` (`quicktrade_backtest`): Thin CLI entrypoints.
- `config/`: `runtime.yaml`, `.env.example`, and strategy YAMLs (`config/strategies/*.yaml`).
- `tests/`: Unit tests, property invariants, survival drills, adapter & control-plane tests.

## Non-Negotiable Invariants

### 1. Equity formula
```
equity = balance + total_unrealized_pnl + isolated_position_margin
```
Implemented once in `engine/src/account/account.cpp` (`Account::equity()`, `Account::snapshot()`, `Account::fast_metrics()`). Every drawdown check, kill switch, and sizing cap uses this formula. Live venue reconciliation (`HyperliquidExecutor::fetch_clearinghouse_state`) solves `balance = accountValue - total_upnl - iso_margin` so `Account::equity()` matches exchange equity to the exact micro-USDC.

### 2. Fixed-point money, price, and quantity
- Never use binary floats for money, PnL, margin, order prices, or quantities.
- `core::Money` and `core::Price`: `int64_t` micro-units (`1 USDC = 1_000_000`).
- `core::Qty`: `int64_t` nano-units (`1 BTC = 1_000_000_000`).
- `core::notional()` uses a fast 64-bit path when `p * q` fits in `uint64_t` with exact `__int128` overflow fallback.
- Use `core::parse_*` / `core::format_*` (`core/decimal.h`) and venue integer formatters (`format_hl_size`, `format_hl_price`) at external wire boundaries; always truncate order sizes **down** so wire qty never exceeds risk-approved quantity.
- UTC everywhere (`core::Clock`, `spdlog::pattern_time_type::utc`).

### 3. Single canonical schema (`schemas/v1.h`)
All cross-module messages and `core::EventBus` events live in `engine/include/quicktrade/schemas/v1.h`:
`TickV1`, `AccountSnapshotV1`, `IntentV1`, `OrderCommandV1`, `RiskDecisionV1`, `ExecutionReportV1`, `FillV1`, `PositionUpdateV1`, `KillSwitchTripV1`, `ReconcileDivergenceV1`, `DailyResetV1`, `WsStatusV1`, `OrderUpdateV1`.
Never reorder fields in `engine/src/schemas/sign.cpp::format_canonical` without bumping `kVersion`.

### 4. Dataflow
```
MarketTicks / Feed  -->  EventBus (lock-free MPSC + event-driven wait_and_drain)
                              |
                              v
                        Strategy (static registry, O(1) prefix-sum + __int128 variance PriceRing)
                          ├── adaptive (ER router: momentum / range_mr / flat)
                          └── momentum | donchian (donchian_breakout) | range_mr | ma_cross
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
                          └── venue::HyperliquidExecutor (optional quicktrade_hyperliquid lib:
                              Keccak-256 + MsgPack + RFC 6979 EIP-712 + HTTP/2 +
                              RFC 6455 TLS WebSocket EventBus feed + normalTpsl)
```

### 5. State machine (`app::StateMachine`)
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

### 6. Risk controls
- Fee- and slippage-aware headroom sizing: risk per trade `<= min(2% equity, 25% daily_headroom, 10% overall_headroom)`, linearly throttled down via `SizingPolicy::apply_drawdown_throttle` (`drawdown_throttle_start_bps` -> `drawdown_min_scale_bps`), dividing risk budget by `|entry - stop| + (entry * round_trip_cost_bps / 10000)` in exact `__int128`.
- `IntentV1::quantity_nano == 0` delegates full equal-dollar volatility-normalized sizing to `RiskEngine` across any multi-asset universe (`BTC`, `ETH`, `SOL`, etc.), clamped strictly down to remaining `LeverageCap` notional and `free_margin`.
- Aggregate **Portfolio Open Heat** (`Position::open_heat_micro()`, `Account::Snapshot::total_open_risk_micro`, `max_portfolio_open_risk_bps`) caps total simultaneous mark-to-stop risk across correlated positions and automatically frees heat once breakeven/trailing stops lock in gains.
- Concurrent open-position cap (`max_open_positions`) and consecutive-loss cooldown (`loss_streak_trigger` / `loss_streak_cooldown_s`, still permitting emergency flattens).
- Stop-loss must lie strictly on the loss side of entry (`stop < entry` for longs, `stop > entry` for shorts).
- Single position per asset by default (`allow_position_stacking = false`).
- Leverage cap checks total portfolio exposure + new order notional.
- Monotonic breakeven promotion (`breakeven_trigger_r_bps`, default `12000` = `1.2R` in `config/runtime.yaml`) and monotonic trailing stop (`trail_distance_r_bps`, default `12000` = `1.2R`) update only after conservative stop/TP evaluation and never widen stops; on live Hyperliquid, `risk::TrailingStopTracker` drives atomic L1 `modify` stop amendments (`amend_stop_loss`) and persists watermarks/SL OIDs in SQLite WAL `strategy_state`.
- Crash recovery (`Journal::reconstruct_state` + `OrderManager::reconcile_unresolved`): restarts preserve HWM, same-UTC-day `daily_reset` baseline, active loss-streak cooldown, and trailing-stop watermarks from SQLite WAL, and cross-check unresolved commands against live venue open orders.
- Perpetual futures funding rate accrual (`funding_rate_ppm` / `funding_interval_s`) in `ExchangeSimulator` computes exact integer funding payments (`+` longs pay shorts).
- Floating-loss and daily-loss kill switches trip at 70% of headroom consumed.
- Token bucket reserves dedicated capacity for emergency flattens (`normal` vs `reserved`).

### 7. Venue & control plane isolation + mainnet safety
- `quicktrade_core` must never link `libcurl`, `OpenSSL`, or any network library. Live exchange code lives exclusively in `adapters/hyperliquid/` and the local HTTP dashboard lives exclusively in `adapters/control/`.
- `LocalHttpServer` binds to `127.0.0.1` loopback by default and refuses mainnet sessions via `/api/start` unless the process itself was explicitly started with `--mainnet --i-understand-mainnet` or `QUICKTRADE_ALLOW_MAINNET=1`.
- `HyperliquidExecutor` defaults to Testnet (`https://api.hyperliquid-testnet.xyz`, EIP-712 `source="b"`) and refuses Mainnet unless BOTH `mainnet=true` AND `allow_mainnet=true`.
- Never hardcode Hyperliquid asset indices; always resolve `(asset_index, sz_decimals)` dynamically via `/info` `{"type":"meta"}`.
- Use `nlohmann::ordered_json` for `/exchange` payloads so JSON key order matches `pack_order_action` / `pack_cancel_action` MessagePack bytes verbatim.
- Never log or commit `HYPERLIQUID_PRIVATE_KEY`; `HyperliquidSigner` zeroes key memory on destruction/move via `OPENSSL_cleanse`.

## Build, Test, and Verification

All commits must compile cleanly under `-Wall -Wextra -Werror` and pass 100% of `ctest`.
See [docs/PRODUCT.md](docs/PRODUCT.md), [docs/DESIGN.md](docs/DESIGN.md), [docs/SECURITY.md](docs/SECURITY.md), and [.agents/skills/verify/SKILL.md](.agents/skills/verify/SKILL.md) for product scope, architecture rationale, security/human-approval boundaries, and full verification procedures.

### Linux / macOS
```bash
# Fast local iteration (skips LTO; exports compile_commands.json)
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON -DQUICKTRADE_LTO=OFF -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build -j 4
ctest --test-dir build -j 4 --output-on-failure

# Full release build (LTO enabled) + smoke verification
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON
cmake --build build -j 4
ctest --test-dir build -j 4 --output-on-failure
./build/apps/agent/quicktrade_agent --bench
./build/apps/agent/quicktrade_agent --sim --ticks 3000 --seed 7 --strategy adaptive
./build/apps/agent/quicktrade_agent --sim --assets BTC,ETH,SOL --ticks 1200 --seed 7 --strategy adaptive
./build/apps/backtest/quicktrade_backtest --gen-sample 2000 data/sample_btc.csv
./build/apps/backtest/quicktrade_backtest --compare-all --walk-forward 4 --funding-ppm 13 --data data/sample_btc.csv
./build/apps/agent/quicktrade_agent --journal-report logs/journal.db   # inspect WAL state
./build/apps/agent/quicktrade_agent --hl-info-check                     # read-only Testnet check
./build/apps/agent/quicktrade_agent --hl-ws-check --assets BTC,ETH,SOL  # read-only WS check (6s default)
./build/apps/agent/quicktrade_agent --serve --port 8080                 # loopback UI (or ./scripts/start.sh)
```

### Windows (PowerShell 5.1 + MSYS2 UCRT64)
```powershell
$env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON -DQUICKTRADE_LTO=OFF; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build build -j 4; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
ctest --test-dir build -j 4 --output-on-failure; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
.\evals\run_evals.ps1; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
```

### Platform, Compiler & Agent Discipline (Hard-Won Traps)
- **Trivially-destructible `thread_local` ONLY**: Every `thread_local` object in `engine/` and `adapters/` MUST satisfy `static_assert(std::is_trivially_destructible_v<T>)` (or be a trivial primitive). Non-trivial `thread_local` destructors crash MSYS2 MinGW worker threads in `tls_atexit.c` (`0xc0000374`).
- **Keep `spdlog::spdlog` `PUBLIC` on `quicktrade_core`**: Making it `PRIVATE` hides `-DSPDLOG_COMPILED_LIB -DSPDLOG_SHARED_LIB` from downstream targets and breaks MinGW DLL linking.
- **Apply `-Werror` strictly AFTER `FetchContent_MakeAvailable`**: Third-party dependencies (`SQLiteCpp`) must not inherit project `-Werror`.
- **Guard self-move under `-O3`**: Compacting loops (`vec[w++] = std::move(vec[i])`) must guard `if (w != i)` to avoid self-move string clearing under GCC `-O3`.
- **Avoid GCC 15 `-Werror=free-nonheap-object`**: Construct fixed-size wire buffers (`ws_encode_frame`) with exact upfront capacity/size instead of chained `reserve` + `push_back` + `insert` + `resize`.
- **PowerShell 5.1 safety**: Never use `&&` / `||` or nested f-strings/JSON inside inline `python -c`. Always check `if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }` after every native command (`$ErrorActionPreference = "Stop"` does not catch non-zero native exit codes).
- **Safe edits & CI verification**: Always ensure patch targets are unique across the file (verify replacement counts) and never overlap edits in a batch. Always verify GitHub Actions CI (`gh run list --limit 5`) after every push.
- **Hardware RAM awareness**: Cap parallel builds (`-j 4`) on constrained hosts so LTO/GCC never exhausts RAM.
