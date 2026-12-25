---
name: verify
description: Repo-specific end-to-end verification workflow for QuickTrade (build, tests, drills, runtime/UI smoke, bad-condition edge cases, evals, and CI stewarding).
---

# QuickTrade Verification Skill

Run this checklist before claiming any code change, refactor, bug fix, or optimization in QuickTrade is complete.

## 1. Environment Setup

- **Windows (PowerShell 5.1 + MSYS2 UCRT64):**
  ```powershell
  $env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
  ```
  Never use `&&` / `||` in PowerShell 5.1. Check `if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }` after **every** native command. Never embed nested f-strings or JSON quotes in inline `python -c`.
- **RAM Cap:** Cap parallel builds (`-j 4`) on constrained workstations to avoid OOM/swap thrash.

## 2. Two-Tier Build & Test Verification

### Fast Inner Loop (during development)
```powershell
cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON -DQUICKTRADE_LTO=OFF; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build build -j 4; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
ctest --test-dir build -j 4 --output-on-failure; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
```

### Full Release Gate (before opening/updating a PR)
1. **Clean `-Wall -Wextra -Werror` build + 100% CTest pass:**
   - Verify all unit, invariant, drill, Hyperliquid crypto/executor/WS, and control-plane tests pass (`0 failed`).
2. **Runtime & Backtest Smoke Checks:**
   - `./build/apps/agent/quicktrade_agent --bench` (verify throughput did not regress).
   - `./build/apps/agent/quicktrade_agent --sim --ticks 3000 --seed 7 --strategy adaptive` (must finish `LIVE`, exit `0`).
   - `./build/apps/agent/quicktrade_agent --sim --assets BTC,ETH,SOL --ticks 1200 --seed 7 --strategy adaptive` (multi-asset smoke).
   - Generate sample CSV + run `quicktrade_backtest --compare-all --walk-forward 4 --funding-ppm 13 --data <tmp.csv>` (remove temp CSV afterwards).
3. **Control Plane / UI Smoke Check:**
   - Confirmed via `test_control_server` (in-process `SessionController::handle_request()` coverage for `GET /`, `GET /api/strategies`, `POST /api/start`, `POST /api/kill`, `POST /api/bench`, and mainnet `403` refusal, plus real loopback TCP round-trip on `GET /api/status`).
   - If modifying `dashboard_html.h` or `http_server.cpp`, also launch `--serve --port 18080` briefly and verify `GET /` and `GET /api/status` over loopback.
4. **Recurring-Failure Evals:**
   - Run `.\evals\run_evals.ps1` (Windows) or `./evals/run_evals.sh` (Linux/macOS) and confirm 100% pass.
   - Run `.\evals\run_evals.ps1 -SelfTest` when modifying eval rules.
5. **Online Read-Only Venue Checks (when network available and touching `adapters/hyperliquid/`):**
   - `./build/apps/agent/quicktrade_agent --hl-info-check`
   - `./build/apps/agent/quicktrade_agent --hl-ws-check --assets BTC,ETH,SOL`

## 3. Mandatory Bad-Condition Verification

Before claiming any PR ready, test failure and boundary conditions relevant to your diff:
- **Mainnet guard:** `quicktrade_agent --mainnet --live-hl` without `--i-understand-mainnet` MUST refuse with non-zero exit (`2`); `/api/start` with `"mainnet": true` MUST return `403`.
- **Tampered HMAC / expired TTL / non-LIVE state:** Verified via `test_signed_command`, `test_risk_engine`, `test_invariants`.
- **Core network isolation:** `engine/` and `quicktrade_core` link targets MUST contain zero `libcurl`, `OpenSSL`, or socket headers/libraries.
- **Large inputs / scale:** For DB, WS, HTTP, or simulator changes, benchmark against realistic large payloads (e.g., 50k–100k WAL rows, 220-coin `allMids` frames, 300k multi-asset ticks, concurrent `/api/kill` under `/api/bench` load) and record exact `before -> after` numbers.
- **Cold start & crash recovery:** Verify `Journal::reconstruct_state` + `--journal-report` on a populated WAL file and confirm clean `-wal`/`-shm` teardown.

## 4. PR Hygiene & CI Stewarding

- Never push directly to `main`. Work on a dedicated branch/worktree per PR.
- Keep `git status` free of untracked build dirs, temp CSVs, or `.db` files.
- After pushing any branch/PR, always monitor GitHub Actions CI (`gh run list --limit 5` / `gh pr checks`) until green. If a check fails, read exact failing logs (`gh run view <id> --log-failed`), fix the root cause, re-verify locally, and push.
