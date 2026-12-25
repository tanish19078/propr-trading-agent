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

  # 1. mingw_tls_trivially_destructible (skip comments, allow trivial primitives, require nearby static_assert)
  local tls_ok=1
  while IFS= read -r -d '' file; do
    if ! awk '
      { lines[NR] = $0 }
      END {
        bad = 0
        for (i = 1; i <= NR; i++) {
          ln = lines[i]
          if (ln ~ /^[[:space:]]*\/\//) continue
          if (ln ~ /(^|[^A-Za-z0-9_])thread_local([^A-Za-z0-9_]|$)/) {
            if (ln ~ /thread_local[[:space:]]+(const[[:space:]]+)?(bool|char|int|long|unsigned|std::u?int[0-9]+_t|std::size_t|double|float)([^A-Za-z0-9_]|$)/) continue
            if (ln ~ /thread_local[[:space:]]+(const[[:space:]]+)?void[[:space:]]*\*/) continue
            found = 0
            s = (i > 5) ? i - 5 : 1
            e = (i + 5 <= NR) ? i + 5 : NR
            for (j = s; j <= e; j++) {
              if (lines[j] ~ /is_trivially_destructible_v/) { found = 1; break }
            }
            if (!found) {
              printf "  [FAIL] mingw_tls_trivially_destructible: %s:%d lacks is_trivially_destructible_v\n", FILENAME, i
              bad = 1
            }
          }
        }
        exit bad
      }
    ' "$file"; then
      tls_ok=0
    fi
  done < <(find "$root/engine" "$root/adapters" -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.cpp' \) -print0 2>/dev/null)
  if [[ "$tls_ok" -eq 1 ]]; then
    echo "  [PASS] mingw_tls_trivially_destructible"
    passed=$((passed + 1))
  fi

  # 2. core_zero_network_deps (checks all target_link_libraries(quicktrade_core ...) blocks; mawk-safe)
  local net_ok=1
  if [[ -d "$root/engine" ]] && grep -rnE '#[[:space:]]*include[[:space:]]*[<"](curl/|openssl/|winsock2\.h|ws2tcpip\.h|sys/socket\.h|netdb\.h|arpa/inet\.h)' "$root/engine" >/dev/null 2>&1; then
    echo "  [FAIL] core_zero_network_deps: network header included in engine/"
    net_ok=0
  fi
  if [[ -f "$root/CMakeLists.txt" ]]; then
    if ! awk '
      /target_link_libraries[[:space:]]*\([[:space:]]*quicktrade_core([^A-Za-z0-9_]|$)/ { in_blk = 1 }
      in_blk {
        if ($0 ~ /(CURL|OpenSSL|ws2_32|crypt32)/) bad = 1
        if ($0 ~ /\)/) in_blk = 0
      }
      END { exit bad }
    ' "$root/CMakeLists.txt"; then
      echo "  [FAIL] core_zero_network_deps: quicktrade_core links network library"
      net_ok=0
    fi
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
    if ! grep -qE '^[[:space:]]*quantity_nano[[:space:]]*:[[:space:]]*0([[:space:]]|#|$)' "$f"; then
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

  # 4. cmake_werror_and_spdlog_abi (tracks PUBLIC/PRIVATE/INTERFACE tokens inside all quicktrade_core blocks; zero SIGPIPE)
  local cmake_ok=1
  if [[ ! -f "$root/CMakeLists.txt" ]]; then
    echo "  [FAIL] cmake_werror_and_spdlog_abi: CMakeLists.txt missing"
    cmake_ok=0
  else
    if ! awk '
      /FetchContent_MakeAvailable/ { last_fc = NR }
      /add_compile_options[[:space:]]*\([[:space:]]*-Werror[[:space:]]*\)/ { if (werror == 0) werror = NR }
      /target_link_libraries[[:space:]]*\([[:space:]]*quicktrade_core([^A-Za-z0-9_]|$)/ { in_blk = 1; vis = "" }
      in_blk {
        line = $0
        gsub(/[()]/, " ", line)
        n = split(line, toks, /[[:space:]]+/)
        for (i = 1; i <= n; i++) {
          if (toks[i] == "PUBLIC" || toks[i] == "PRIVATE" || toks[i] == "INTERFACE") {
            vis = toks[i]
          } else if (toks[i] == "spdlog::spdlog" && vis == "PUBLIC") {
            spdlog_pub = 1
          }
        }
        if ($0 ~ /\)/) in_blk = 0
      }
      END {
        bad = 0
        if (werror == 0 || last_fc > werror) {
          print "  [FAIL] cmake_werror_and_spdlog_abi: -Werror appears before FetchContent_MakeAvailable or missing"
          bad = 1
        }
        if (!spdlog_pub) {
          print "  [FAIL] cmake_werror_and_spdlog_abi: spdlog::spdlog must be PUBLIC on quicktrade_core"
          bad = 1
        }
        exit bad
      }
    ' "$root/CMakeLists.txt"; then
      cmake_ok=0
    fi
  fi
  if [[ "$cmake_ok" -eq 1 ]]; then
    echo "  [PASS] cmake_werror_and_spdlog_abi"
    passed=$((passed + 1))
  fi

  # 5. mainnet_guard_and_brand_hygiene (token-bounded legacy check + real guard predicate check)
  local sec_ok=1
  local legacy="pro""pr"
  local legacy_re="(^|[^A-Za-z0-9])${legacy}([^A-Za-z0-9]|$)|-D${legacy}|${legacy}_"
  for rel in engine adapters apps config scripts .github CMakeLists.txt Makefile AGENTS.md; do
    [[ -e "$root/$rel" ]] || continue
    if grep -rniE "$legacy_re" "$root/$rel" >/dev/null 2>&1; then
      echo "  [FAIL] mainnet_guard_and_brand_hygiene: legacy token found in $rel"
      sec_ok=0
    fi
  done
  if [[ ! -f "$root/adapters/hyperliquid/src/hyperliquid_executor.cpp" ]] || \
     ! grep -qE 'mainnet[[:space:]]*&&[[:space:]]*!.*allow_mainnet' "$root/adapters/hyperliquid/src/hyperliquid_executor.cpp"; then
    echo "  [FAIL] mainnet_guard_and_brand_hygiene: missing mainnet && !allow_mainnet guard in hyperliquid_executor.cpp"
    sec_ok=0
  fi
  if [[ ! -f "$root/adapters/control/src/session_controller.cpp" ]] || \
     ! grep -qE 'mainnet[[:space:]]*&&[[:space:]]*!allow_mainnet_' "$root/adapters/control/src/session_controller.cpp"; then
    echo "  [FAIL] mainnet_guard_and_brand_hygiene: missing mainnet && !allow_mainnet_ guard in session_controller.cpp"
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
  printf 'thread_local std::string g_bad_cache;\n' > "$TMP_DIR/engine/src/bad_tls.cpp"
  printf '#include <curl/curl.h>\n' > "$TMP_DIR/engine/src/bad_net.cpp"
  printf 'quantity_nano: 0.5\n' > "$TMP_DIR/config/strategies/adaptive.yaml"
  printf 'add_compile_options(-Werror)\nFetchContent_MakeAvailable(SQLiteCpp)\ntarget_link_libraries(quicktrade_core PUBLIC quicktrade_iface PRIVATE spdlog::spdlog)\ntarget_link_libraries(quicktrade_core PRIVATE ws2_32)\n' > "$TMP_DIR/CMakeLists.txt"
  printf 'FLAGS = -D%s_WERROR=ON\n' "PRO""PR" > "$TMP_DIR/Makefile"
  printf 'bool allow_mainnet = false;\n' > "$TMP_DIR/adapters/hyperliquid/src/hyperliquid_executor.cpp"
  printf 'bool allow_mainnet_ = false;\n' > "$TMP_DIR/adapters/control/src/session_controller.cpp"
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
