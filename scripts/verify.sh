#!/usr/bin/env bash
set -euo pipefail

MODE="fast"
PRESET="dev"
TARGET=""
JOBS="${JOBS:-4}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)   MODE="$2"; shift 2 ;;
    --preset) PRESET="$2"; shift 2 ;;
    --target) TARGET="$2"; shift 2 ;;
    -j|--jobs) JOBS="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

case "$PRESET" in
  release)    BUILD_DIR="build-release" ;;
  debug-asan) BUILD_DIR="build-asan" ;;
  *)          BUILD_DIR="build" ;;
esac

if [[ ! -f "${BUILD_DIR}/build.ninja" ]]; then
  echo "==> cmake --preset ${PRESET}"
  cmake --preset "${PRESET}"
fi

if [[ -n "${TARGET}" ]]; then
  echo "==> cmake --build ${BUILD_DIR} --target ${TARGET} -j${JOBS}"
  cmake --build "${BUILD_DIR}" --target "${TARGET}" -j"${JOBS}"
else
  echo "==> cmake --build ${BUILD_DIR} -j${JOBS}"
  cmake --build "${BUILD_DIR}" -j"${JOBS}"
fi

echo "==> ctest (${BUILD_DIR}, -j${JOBS})"
ctest --test-dir "${BUILD_DIR}" -j"${JOBS}" --timeout 60 --output-on-failure --no-tests=error

echo "==> evals/run_evals.sh"
./evals/run_evals.sh

if [[ "${MODE}" == "full" ]]; then
  AGENT="./${BUILD_DIR}/apps/agent/quicktrade_agent"
  BACKTEST="./${BUILD_DIR}/apps/backtest/quicktrade_backtest"

  echo "==> quicktrade_agent --bench"
  "${AGENT}" --bench
  echo "==> quicktrade_agent --sim (single-asset)"
  "${AGENT}" --sim --ticks 3000 --seed 7 --strategy adaptive
  echo "==> quicktrade_agent --sim (multi-asset BTC,ETH,SOL)"
  "${AGENT}" --sim --assets BTC,ETH,SOL --ticks 1200 --seed 7 --strategy adaptive

  TMP_CSV="$(mktemp /tmp/quicktrade_verify_XXXXXX.csv)"
  trap 'rm -f "${TMP_CSV}"' EXIT
  echo "==> quicktrade_backtest --gen-sample & --compare-all --walk-forward 4"
  "${BACKTEST}" --gen-sample 2000 "${TMP_CSV}"
  "${BACKTEST}" --compare-all --walk-forward 4 --funding-ppm 13 --data "${TMP_CSV}"
fi

echo "ALL CHECKS PASSED (${MODE} / ${PRESET})"
