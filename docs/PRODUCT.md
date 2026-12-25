# QuickTrade — Product Specification (`docs/PRODUCT.md`)

## Mission

**Survival > peak P&L.** QuickTrade is a pure C++20 perpetual-futures trading engine whose core product is a deterministic, fixed-point **safety state machine** (`StateMachine` + `RiskEngine` + `KillSwitch` + `OrderManager` + SQLite WAL `Journal`). Trading strategies and execution venues are interchangeable plugins behind strict safety contracts.

## Target Users

- Non-custodial systematic perpetual-futures traders running locally on personal workstations or self-hosted Linux boxes.
- Quantitative engineers needing deterministic, bit-reproducible multi-asset backtesting, walk-forward validation, and direct L1 venue execution without Python runtime jitter or cloud SaaS lock-in.

## Product Surfaces & Operating Modes

| Mode / Surface | Entrypoint | Purpose |
|---|---|---|
| **One-Click Web Terminal** | `quicktrade_agent --serve --port 8080` (`scripts/start.{ps1,sh}`) | Embedded loopback-only (`127.0.0.1`) control UI for Simulator or Hyperliquid sessions, live equity SVG, multi-asset ticker, on-demand bench, and Emergency **KILL & FLATTEN**. |
| **Offline Portfolio Simulator** | `quicktrade_agent --sim [--assets BTC,ETH,SOL] --ticks N --seed S --strategy adaptive` | Deterministic synthetic tick simulation through the full RiskEngine + HMAC + WAL + ExchangeSimulator pipeline. |
| **Hot-Path Microbenchmark** | `quicktrade_agent --bench` | Measures `PriceRing`, `ULID + HMAC-SHA256`, and 100k-tick end-to-end throughput across all 5 strategies. |
| **Historical Backtester** | `quicktrade_backtest --compare-all --walk-forward K --funding-ppm N --data FILE` | Chronological K-fold OOS validation, Welford Sharpe/Sortino metrics, perpetual funding accrual, and multi-strategy ranking. |
| **Read-Only Market Fetch** | `quicktrade_agent --hl-info-check`, `--hl-ws-check`, `--hl-fetch-candles` | Zero-key Hyperliquid metadata, live WebSocket tick verification (6s default), and historical OHLCV CSV download (`candleSnapshot`). |
| **Live Hyperliquid Perps** | `quicktrade_agent --live-hl [--dry-run] [--rest-only] --assets BTC,ETH,SOL` | Testnet-first L1 REST/HTTP2 + 3-channel TLS WebSocket execution with atomic `normalTpsl` brackets, live trailing-stop `modify` amendments, and WAL crash recovery. |
| **WAL Audit Inspector** | `quicktrade_agent --journal-report PATH` | Offline crash-recovery & trade-audit summary from any SQLite WAL journal file. |

## Built-in Strategies & Portfolio Universe

All strategies emit `IntentV1` with `quantity_nano: 0`, delegating equal-dollar volatility-normalized sizing to `RiskEngine` across any configured multi-asset universe (default `BTC`, portfolio `BTC,ETH,SOL`):

- **`adaptive` (default):** Kaufman Efficiency Ratio (ER) regime router (`ER >= 0.16` -> `momentum`, `ER <= 0.11` -> `range_mr`, flat in dead-zone chop).
- **`momentum`:** Fast/slow MA trend breakout with tick-ATR stops and `3.0R` TP.
- **`donchian` (`donchian_breakout`):** 200-tick channel breakout gated by ER and fee hurdle.
- **`range_mr`:** `2.2 sigma` Bollinger mean reversion with ER trend veto.
- **`ma_cross`:** 30/120 SMA crossover baseline.

## Explicit Non-Goals

- **No cloud SaaS, custody, or multi-tenant hosting:** Keys and state remain strictly local.
- **No binary floating-point accounting:** All money, prices, quantities, margins, fees, and funding use exact fixed-point integers (`int64_t` / `__int128`).
- **No network/HTTP/TLS/socket dependencies inside `quicktrade_core`:** Core stays pure C++20 so simulation, backtesting, and unit tests remain hermetically deterministic.
- **No unguarded Mainnet execution:** Mainnet is always disabled by default and requires explicit dual opt-in.
