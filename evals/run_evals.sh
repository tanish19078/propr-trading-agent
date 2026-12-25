#!/usr/bin/env bash
set -euo pipefail

SELF_TEST=0
if [[ "${1:-}" == "--self-test" ]]; then
  SELF_TEST=1
fi

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

run_suite() {
  local root="$1"
  local label="$2"
  local passed=0
  local total=5

  echo "=== Eval Suite: ${label} ==="

  # 1. mingw_tls_trivially_destructible
  local tls_ok=1
  while IFS= read -r -d '' file; do
    if grep -qE '\bthread_local\b' "$file"; then
      if ! grep -q 'is_trivially_destructible_v' "$file"; then
        echo "  [FAIL] mingw_tls_trivially_destructible: $file lacks is_trivially_destructible_v check"
        tls_ok=0
      fi
    fi
  done < <(find "$root/engine" "$root/adapters" -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cpp' \) -print0 2>/dev/null)
  if [[ "$tls_ok" -eq 1 ]]; then
    echo "  [PASS] mingw_tls_trivially_destructible"
    passed=$((passed + 1))
  fi

  # 2. core_zero_network_deps
  local net_ok=1
  if [[ -d "$root/engine" ]] && grep -rnE '#\s*include\s*[<"](curl/|openssl/|winsock2\.h|ws2tcpip\.h|sys/socket\.h|netdb\.h|arpa/inet\.h)' "$root/engine" >/dev/null 2>&1; then
    echo "  [FAIL] core_zero_network_deps: network header included in engine/"
    net_ok=0
  fi
  if [[ -f "$root/CMakeLists.txt" ]] && awk '/target_link_libraries\s*\(\s*quicktrade_core/,/\)/' "$root/CMakeLists.txt" | grep -qE 'CURL|OpenSSL|ws2_32|crypt32'; then
    echo "  [FAIL] core_zero_network_deps: quicktrade_core links network library"
    net_ok=0
  fi
  if [[ "$net_ok" -eq 1 ]]; then
    echo "  [PASS] core_zero_network_deps"
    passed=$((passed + 1))
  fi

  # 3. strategy_yaml_dynamic_sizing
  local yaml_ok=1
  local yaml_count=0
  for f in "$root"/config/strategies/*.yaml; do
    [[ -f "$f" ]] || continue
    yaml_count=$((yaml_count + 1))
    if ! grep -qE '^\s*quantity_nano\s*:\s*0(\s|#|$)' "$f"; then
      echo "  [FAIL] strategy_yaml_dynamic_sizing: $(basename "$f") does not set quantity_nano: 0"
      yaml_ok=0
    fi
  done
  if [[ "$yaml_count" -eq 0 ]]; then
    echo "  [FAIL] strategy_yaml_dynamic_sizing: no strategy YAMLs found"
    yaml_ok=0
  fi
  if [[ "$yaml_ok" -eq 1 ]]; then
    echo "  [PASS] strategy_yaml_dynamic_sizing"
    passed=$((passed + 1))
  fi

  # 4. cmake_werror_and_spdlog_abi
  local cmake_ok=1
  if [[ ! -f "$root/CMakeLists.txt" ]]; then
    echo "  [FAIL] cmake_werror_and_spdlog_abi: CMakeLists.txt missing"
    cmake_ok=0
  else
    local last_fc werror_line
    last_fc=$(grep -n 'FetchContent_MakeAvailable' "$root/CMakeLists.txt" | tail -n1 | cut -d: -f1 || echo 0)
    werror_line=$(grep -nE 'add_compile_options\s*\(\s*-Werror\s*\)' "$root/CMakeLists.txt" | head -n1 | cut -d: -f1 || echo 0)
    if [[ "${werror_line:-0}" -eq 0 ]] || [[ "${last_fc:-0}" -gt "${werror_line:-0}" ]]; then
      echo "  [FAIL] cmake_werror_and_spdlog_abi: -Werror appears before FetchContent_MakeAvailable or missing"
      cmake_ok=0
    fi
    if ! awk '/target_link_libraries\s*\(\s*quicktrade_core/,/\)/' "$root/CMakeLists.txt" | awk '/PUBLIC/,/PRIVATE|\)/' | grep -q 'spdlog::spdlog'; then
      echo "  [FAIL] cmake_werror_and_spdlog_abi: spdlog::spdlog must be PUBLIC on quicktrade_core"
      cmake_ok=0
    fi
  fi
  if [[ "$cmake_ok" -eq 1 ]]; then
    echo "  [PASS] cmake_werror_and_spdlog_abi"
    passed=$((passed + 1))
  fi

  # 5. mainnet_guard_and_brand_hygiene
  local sec_ok=1
  local legacy="pro""pr"
  for rel in engine adapters apps config scripts .github CMakeLists.txt Makefile AGENTS.md; do
    [[ -e "$root/$rel" ]] || continue
    if grep -rni "$legacy" "$root/$rel" >/dev/null 2>&1; then
      echo "  [FAIL] mainnet_guard_and_brand_hygiene: legacy token found in $rel"
      sec_ok=0
    fi
  done
  if [[ -f "$root/adapters/hyperliquid/src/hyperliquid_executor.cpp" ]] && ! grep -q 'allow_mainnet' "$root/adapters/hyperliquid/src/hyperliquid_executor.cpp"; then
    echo "  [FAIL] mainnet_guard_and_brand_hygiene: missing allow_mainnet in hyperliquid_executor.cpp"
    sec_ok=0
  fi
  if [[ -f "$root/adapters/control/src/session_controller.cpp" ]] && ! grep -q 'allow_mainnet_' "$root/adapters/control/src/session_controller.cpp"; then
    echo "  [FAIL] mainnet_guard_and_brand_hygiene: missing allow_mainnet_ in session_controller.cpp"
    sec_ok=0
  fi
  if [[ "$sec_ok" -eq 1 ]]; then
    echo "  [PASS] mainnet_guard_and_brand_hygiene"
    passed=$((passed + 1))
  fi

  echo "Score (${label}): ${passed} / ${total}"
  SUITE_SCORE="$passed"
}

if [[ "$SELF_TEST" -eq 1 ]]; then
  TMP_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP_DIR"' EXIT
  mkdir -p "$TMP_DIR/engine/src" "$TMP_DIR/config/strategies" "$TMP_DIR/adapters/hyperliquid/src" "$TMP_DIR/adapters/control/src"
  printf '#include <curl/curl.h>\nthread_local std::string g_bad_cache;\n' > "$TMP_DIR/engine/src/bad.cpp"
  printf 'quantity_nano: 100000\n' > "$TMP_DIR/config/strategies/adaptive.yaml"
  printf 'add_compile_options(-Werror)\nFetchContent_MakeAvailable(SQLiteCpp)\ntarget_link_libraries(quicktrade_core PRIVATE spdlog::spdlog CURL::libcurl)\n' > "$TMP_DIR/CMakeLists.txt"
  printf 'FLAGS = -D%s_WERROR=ON\n' "PRO""PR" > "$TMP_DIR/Makefile"
  printf '// no guard\n' > "$TMP_DIR/adapters/hyperliquid/src/hyperliquid_executor.cpp"
  printf '// no guard\n' > "$TMP_DIR/adapters/control/src/session_controller.cpp"
  run_suite "$TMP_DIR" "Mutated Regressions (expect 0/5)"
  if [[ "$SUITE_SCORE" -ne 0 ]]; then
    echo "Self-test FAILED: expected 0/5 on mutated fixtures, got ${SUITE_SCORE}/5" >&2
    exit 1
  fi
fi

run_suite "$REPO_ROOT" "Live Repository (expect 5/5)"
if [[ "$SUITE_SCORE" -ne 5 ]]; then
  exit 1
fi
