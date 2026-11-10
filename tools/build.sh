#!/bin/bash
# Cross-compile tcs_logger for the Luckfox Pico Ultra (Buildroot, uclibc) with
# the Luckfox SDK toolchain: the same luckfox-sdk Docker image and volume the
# luckfox_buildroot_yolo project set up (mounted read only; nothing there changes).
# Static, so it needs nothing from the board's libraries.
# Output: build/board/tcs_logger. Then tools/deploy.sh.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
mkdir -p "$ROOT/build/board"
docker run --rm --platform linux/amd64 -v luckfox-sdk:/sdk:ro -v "$ROOT":/src luckfox-sdk bash -c '
set -e
TC=/sdk/luckfox-pico/tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf
cd /src
${TC}-gcc -O2 -Wall -Wextra -Wno-unused-parameter -static \
  -o build/board/tcs_logger src/tcs_logger.c src/tcs34725.c src/as7343.c src/hist.c -lpthread -lm
${TC}-strip build/board/tcs_logger
'
ls -la "$ROOT/build/board/tcs_logger"
