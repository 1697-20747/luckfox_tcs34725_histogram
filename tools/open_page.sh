#!/bin/bash
# Open the logger's page. Over USB (default) the board's port 8081 is
# forwarded through ADB to http://localhost:8081; re-run after replugging.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
if [ "$BOARD" = adb ] || [ "$BOARD" = usb ]; then
    adb wait-for-device
    adb forward tcp:8081 tcp:8081 >/dev/null
    URL=http://localhost:8081/
else
    URL="http://${BOARD#*@}:8081/"
fi
echo "$URL"
command -v open >/dev/null && open "$URL" || true
