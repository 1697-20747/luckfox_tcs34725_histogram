#!/bin/bash
# Install tcs_logger on a Luckfox Pico Ultra over USB and start it. If I2C2
# has to be enabled first, the board is rebooted once.
#   tools/deploy.sh                      # SSH over USB via ADB (default)
#   BOARD=adb tools/deploy.sh            # plain ADB
#   BOARD=root@192.168.1.50 tools/deploy.sh   # SSH over a network
#   FORCE_ENV=1 tools/deploy.sh          # also overwrite the board's tcs_logger.env
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
[ -x "$ROOT/build/board/tcs_logger" ] || { echo "build first: tools/build.sh"; exit 1; }
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
cp "$ROOT/build/board/tcs_logger" "$ROOT"/board/{S99tcs_logger,tcs_logger.service,tcs_logger.env,install_on_board.sh} "$STAGE/"
cp -R "$ROOT/www" "$STAGE/www"
# USB link files of this project's Buildroot image (installed there only):
# link-local fallback, health check, mDNS responder
mkdir -p "$STAGE/usblink"
cp "$ROOT"/buildroot/overlay-tcs/etc/init.d/{S50usbdevice,S99usb0config} "$STAGE/usblink/"
[ -x "$ROOT/build/board/luckfox-mdns" ] && cp "$ROOT/build/board/luckfox-mdns" "$STAGE/usblink/"
find "$STAGE" -name '.DS_Store' -delete

board_push "$STAGE" /tmp/tcs_install
set +e
board_sh "FORCE_ENV=${FORCE_ENV:-0} sh /tmp/tcs_install/install_on_board.sh; echo RC=\$?" | tee "$STAGE/out.txt"
set -e
board_sh 'rm -rf /tmp/tcs_install' >/dev/null 2>&1 || true
if grep -q 'RC=10' "$STAGE/out.txt"; then
    echo "Rebooting the board once to enable I2C2..."
    board_sh 'sync; reboot' || true
    echo "Wait ~30 s, then: tools/open_page.sh"
elif grep -q 'RC=0' "$STAGE/out.txt"; then
    echo "Installed and running. Page: tools/open_page.sh"
else
    echo "Install failed (see above)."; exit 1
fi
