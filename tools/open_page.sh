#!/bin/bash
# Open the logger's page: http://172.32.0.70:8081/ over the USB link (this
# project's image also serves http://luckfox.local/ and port 80). With BOARD=usb or adb (factory Ubuntu image)
# the board's port 8081 is forwarded through ADB to http://localhost:8081.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
if [ "$BOARD" = adb ] || [ "$BOARD" = usb ]; then
    adb wait-for-device
    adb forward tcp:8081 tcp:8081 >/dev/null
    URL=http://localhost:8081/
else
    URL="http://${BOARD#*@}:8081/"   # 8081: served by every install (port 80 only by the image)
fi
echo "$URL"
command -v open >/dev/null && open "$URL" || true
