#!/bin/bash
# Copy every recording from the board (/userdata/tcs_logs) into data/board/
# on the Mac. Files already here are kept.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
DEST="$ROOT/data/board"
mkdir -p "$DEST"
if [ "$BOARD" = adb ]; then
    TMP=$(mktemp -d)
    adb pull /userdata/tcs_logs/. "$TMP/" >/dev/null
    cp -n "$TMP"/*.csv "$DEST/" 2>/dev/null || true
    rm -rf "$TMP"
else
    ssh "$BOARD" 'cd /userdata/tcs_logs && tar -cf - *.csv 2>/dev/null' | tar -xkf - -C "$DEST" 2>/dev/null || true
fi
ls -1t "$DEST" | head -20
echo "-> $DEST"
