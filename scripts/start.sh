#!/usr/bin/env bash
set -euo pipefail

PORT="${QUICKTRADE_PORT:-8080}"
BIND="${QUICKTRADE_BIND:-127.0.0.1}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

BIN="$ROOT/build/apps/agent/quicktrade_agent"
if [[ ! -x "$BIN" ]]; then
  echo "Building quicktrade_agent (Release)..."
  cmake -B build -S . -G Ninja -DCMAKE_BUILD_TYPE=Release -DQUICKTRADE_WERROR=ON
  cmake --build build --target quicktrade_agent
fi

URL="http://${BIND}:${PORT}/"
if [[ "${NO_BROWSER:-0}" != "1" ]]; then
  (sleep 0.7 && (xdg-open "$URL" 2>/dev/null || open "$URL" 2>/dev/null || true)) &
fi

echo "Launching QuickTrade One-Click Control Terminal at $URL"
exec "$BIN" --serve --bind "$BIND" --port "$PORT"
