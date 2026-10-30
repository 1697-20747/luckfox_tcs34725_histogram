#!/bin/bash
# Copy every session from the board (/userdata/tcs_logs/session-*) into
# data/board/ on the Mac. Files already here are kept; new datasets and
# sessions are added, and each session's datasets.tsv index is refreshed.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
DEST="$ROOT/data/board"
mkdir -p "$DEST"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
if [ "$BOARD" = adb ]; then
    adb pull /userdata/tcs_logs/. "$TMP/" >/dev/null
else
    ssh "$BOARD" 'cd /userdata/tcs_logs && tar -cf - .' | tar -xf - -C "$TMP"
fi
# never overwrite a data file already on the Mac; the index may have grown
cp -Rn "$TMP"/. "$DEST"/ 2>/dev/null || true
for idx in "$TMP"/session-*/datasets.tsv; do
    [ -f "$idx" ] && cp "$idx" "$DEST/$(basename "$(dirname "$idx")")/datasets.tsv"
done
for s in $(ls -1d "$DEST"/session-* 2>/dev/null | sort -t- -k2 -n | tail -5); do
    echo "$(basename "$s"): $(($(wc -l < "$s/datasets.tsv") - 1)) datasets"
done
echo "-> $DEST"
