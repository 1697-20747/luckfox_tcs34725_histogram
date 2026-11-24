#!/bin/bash
# Quick health check: I2C bus, sensor (TCS34725 at 0x29, or AS7343/AS7341 at 0x39), logger log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
. "$ROOT/tools/board.sh"
board_sh '
grep -i "model" /proc/device-tree/model 2>/dev/null; echo
echo "luckfox.cfg: $(grep I2C2_M0 /etc/luckfox.cfg 2>/dev/null | tr "\n" " ")"
ls -l /dev/i2c-2 2>/dev/null || echo "no /dev/i2c-2 yet (reboot after the first install)"
if command -v i2cget >/dev/null && [ -e /dev/i2c-2 ]; then
    echo "TCS34725 ID: $(i2cget -y 2 0x29 0x92 2>&1)  (expect 0x44 or 0x4d if a TCS34725 is fitted)"
    # 0x39, read-only: the AS7341 ID is register 0x92 (0x24 in bits 7:2); the AS7343 ID needs a
    # bank switch, so only the logger reports it
    if i2cget -y 2 0x39 0x80 >/dev/null 2>&1; then
        id=$(i2cget -y 2 0x39 0x92 2>/dev/null)
        if [ $(( ${id:-0} & 0xFC )) -eq $((0x24)) ]; then echo "0x39: AS7341 (ID $id)"
        else echo "0x39: answers (not an AS7341: an AS7343 if the logger says so)"; fi
    else echo "0x39: no answer"; fi
fi
pidof tcs_logger >/dev/null && echo "tcs_logger running" || echo "tcs_logger NOT running"
tail -n 6 /tmp/tcs_logger.log 2>/dev/null
'
