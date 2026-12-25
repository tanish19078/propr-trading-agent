# QuickTrade Recurring-Failure Eval Suite (`evals/`)

Deterministic regression evals distilled directly from real agent failure history in this repository:

| Eval ID | Failure Pattern Prevented | What It Checks |
|---|---|---|
| `mingw_tls_trivially_destructible` | Windows MinGW worker-thread heap corruption `0xc0000374` (`tls_atexit.c`) caused by non-trivial `thread_local` destructors | Every `thread_local` in `engine/` and `adapters/` must either be a trivial primitive or have a nearby `static_assert(std::is_trivially_destructible_v<...>)` |
| `core_zero_network_deps` | Accidental network/HTTP/TLS/socket dependency leaking into pure `quicktrade_core` | Zero `<curl/...>`, `<openssl/...>`, `<winsock2.h>`, `<sys/socket.h>` includes in `engine/`, and zero network libs linked to `quicktrade_core` in `CMakeLists.txt` |
| `strategy_yaml_dynamic_sizing` | Hardcoded `quantity_nano > 0` starving ETH/SOL notionals to pennies in multi-asset portfolios | Every `config/strategies/*.yaml` defines `quantity_nano: 0` |
| `cmake_werror_and_spdlog_abi` | Third-party `-Werror` CI breakage (`FetchContent`) and MinGW `spdlog` DLL ABI multiple-definition link failure | `add_compile_options(-Werror)` appears strictly AFTER all `FetchContent_MakeAvailable` calls, and `spdlog::spdlog` is linked `PUBLIC` on `quicktrade_core` |
| `mainnet_guard_and_brand_hygiene` | Regressed mainnet double opt-in guard or leftover legacy brand tokens (`-DPROPR_*`) | Zero legacy brand matches in source/config/CI files, and explicit `allow_mainnet` checks present in both `HyperliquidExecutor` and `SessionController` |

## Usage

```powershell
# Windows PowerShell 5.1
.\evals\run_evals.ps1
.\evals\run_evals.ps1 -SelfTest
```

```bash
# Linux / macOS
./evals/run_evals.sh
./evals/run_evals.sh --self-test
```

`-SelfTest` / `--self-test` generates temporary intentionally-broken fixtures reproducing each failure pattern, verifies that **0/5** broken fixtures pass (proving the evals genuinely catch regressions), and then runs against the live repository to confirm **5/5** pass.
