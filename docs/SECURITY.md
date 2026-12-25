# QuickTrade — Security & Threat Model (`docs/SECURITY.md`)

## Explicit Threat Model & Human-Approval Matrix

Because QuickTrade can sign irreversible L1 perpetual futures transactions on Hyperliquid, every code change falls into one of two trust tiers:

| Tier | Scope / Files | Policy |
|---|---|---|
| **Requires Explicit Human Approval (NEVER auto-merge)** | - Mainnet opt-in gates (`apps/agent/main.cpp`, `hyperliquid_runner.cpp`, `hyperliquid_executor.cpp`, `control_runner.cpp`, `session_controller.cpp`)<br>- Key & cryptographic signing (`hyperliquid_crypto.{h,cpp}`, `sha256.{h,cpp}`, `sign.cpp`)<br>- Canonical HMAC field order / `kVersion` (`schemas/v1.h`, `schemas/sign.cpp`)<br>- SQLite WAL schema version migrations or data deletion (`persist/schema.h`, `persist/journal.cpp`)<br>- Kill-switch / drawdown / leverage / open-heat safety caps (`config/runtime.yaml`, `risk/*`, `state_machine.*`)<br>- Live order execution & emergency flatten paths (`order_manager.cpp`, `hyperliquid_executor.cpp`, `hyperliquid_runner.cpp`)<br>- Network bind exposure (`LocalHttpServer` non-loopback `--bind`) | Must be reviewed line-by-line by a human maintainer with explicit regression tests, green CI, and bad-condition verification before merge. |
| **Low-Risk Autonomous Changes (PR + CI gated)** | - Documentation (`docs/*`, `AGENTS.md`, `README.md`)<br>- Offline simulator / backtester optimizations preserving bit-identical `Summary` output<br>- Unit/integration test improvements & eval fixtures<br>- CI caching & local developer build/tooling ergonomics (e.g., `CMakePresets.json`, `scripts/verify.*`) | Still delivered via isolated PRs with independent code review and green CI; never pushed directly to `main`. |

## Security Boundaries & Enforced Controls

### 1. Testnet-First & Double Opt-In Mainnet Guard
- `HyperliquidExecutor` defaults to **Testnet** (`https://api.hyperliquid-testnet.xyz`, EIP-712 `source="b"`).
- Mainnet execution (`https://api.hyperliquid.xyz`, `source="a"`) is refused at **three independent layers** unless dual opt-in is explicitly active (read-only `--hl-info-check`, `--hl-ws-check`, and `--hl-fetch-candles` allow `--mainnet` without order-signing permissions):
  1. **Runner / CLI (`apps/agent/main.cpp`, `HyperliquidRunner::run()`, `ControlRunner::run()`):** `--live-hl --mainnet` requires `--i-understand-mainnet` or `QUICKTRADE_ALLOW_MAINNET=1` (exits `2` otherwise); `--serve` enables mainnet API sessions only when started with `--mainnet --i-understand-mainnet` or `QUICKTRADE_ALLOW_MAINNET=1`.
  2. **Executor (`HyperliquidExecutor::create`):** requires BOTH `cfg.mainnet == true` AND `cfg.allow_mainnet == true`.
  3. **Control API (`SessionController::start_session`):** HTTP `POST /api/start` with `"mainnet": true` returns `403 Forbidden` unless the `--serve` process itself was started with explicit mainnet opt-in.

### 2. Private Key Hygiene
- `HYPERLIQUID_PRIVATE_KEY` is read strictly from process environment variables — never stored in `config/runtime.yaml`, logs, WAL journals, or HTTP responses (`/api/strategies` exposes only a boolean `hyperliquid_key_configured`).
- `HyperliquidSigner` zeroes raw private-key memory on destruction and move via `OPENSSL_cleanse`. Any pooled/reused OpenSSL `BIGNUM` holding secret scalars (`d`, `k`, `k_inv`, `rd`) MUST be wiped with `BN_clear` / `BN_clear_free`.
- **Operational guidance:** Use a dedicated Hyperliquid **API Agent Wallet** (trade-only, cannot withdraw funds) with `HYPERLIQUID_ACCOUNT_ADDRESS` set to the main trading account rather than exposing a master withdrawal key.

### 3. Internal Command Authenticity & Core Isolation
- Strategies cannot construct or submit orders; only `RiskEngine` signs `OrderCommandV1` with HMAC-SHA256 (`sign_in_place`) and a bounded `command_ttl_ms`.
- `OrderManager` enforces HMAC verification, TTL expiry, and `StateMachine` gating prior to invoking any `OrderExecutor`.
- `quicktrade_core` has **zero network, HTTP, TLS, or socket dependencies**, preventing accidental outbound exfiltration from strategies or core accounting code.

### 4. Transport, Wire Precision & Control Plane Safety
- **Loopback default:** `LocalHttpServer` binds to `127.0.0.1` by default and caps incoming HTTP requests at `256 KiB`.
- **TLS verification:** `CurlHttpTransport` enforces `CURLOPT_SSL_VERIFYPEER=1` and `CURLOPT_SSL_VERIFYHOST=2`. `TlsWsTransport` enforces TLS >= 1.2, SNI, hostname verification (`SSL_set1_host`), OS Root CA loading (including Windows `crypt32` `ROOT` store), and a `16 MiB` frame cap.
- **Deterministic wire signing:** `/exchange` requests serialize via `nlohmann::ordered_json` to match `pack_order_action` / `pack_cancel_action` MessagePack byte order verbatim; dynamic `/info` `meta` resolution avoids hardcoded asset indices; `format_hl_size` truncates **down** so wire size never exceeds risk-approved size.

## Documented Residual Risks

- **Non-loopback `--bind`:** `LocalHttpServer` has no built-in authentication token. Never bind `--serve` to `0.0.0.0` or untrusted interfaces without an authenticated TLS reverse proxy.
- **Local SQLite WAL plaintext:** `logs/journal.db` stores trade history, order commands, and HWM checkpoints unencrypted on local disk (contains zero private keys, but reveals positions/balances). Restrict OS file permissions on shared hosts.
- **Single-process HMAC secret:** When `hmac_secret` is empty in `config/runtime.yaml`, an ephemeral per-session secret is generated in memory; this defends against in-process bugs/tampering, not root compromise of the host.
