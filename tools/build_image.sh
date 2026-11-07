#!/bin/bash
# Build a histogram-only Buildroot firmware image for the Luckfox Pico Ultra.
#   bash tools/build.sh          # the logger binary first
#   bash tools/build_image.sh    # then the image (long: kernel, Buildroot, packing)
#   bash tools/flash.sh          # then flash it (board in maskrom mode)
#   bash tools/build_image.sh --bare   # plain Buildroot, I2C2 on, SSH over USB,
#                                      # no logger (a clean base for other projects)
#
# Uses this project's own SDK volume, luckfox-sdk-tcs. It is created once as a
# copy of luckfox_buildroot_yolo's luckfox-sdk volume, which stays untouched.
# Output: build/buildroot-image-<stamp>/ (or buildroot-image-bare-<stamp>/:
# *.img, .env.txt, SHA256SUMS), and build/LATEST_BUILDROOT_IMAGE (or
# LATEST_BARE_IMAGE) naming it.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VOL=luckfox-sdk-tcs
BARE=0; KIND=""; LATEST=LATEST_BUILDROOT_IMAGE
[ "${1:-}" = --bare ] && { BARE=1; KIND=bare-; LATEST=LATEST_BARE_IMAGE; }
RUN=(docker run --rm -u root --platform linux/amd64 -v $VOL:/sdk -v "$ROOT":/work luckfox-sdk)

if ! docker volume inspect $VOL >/dev/null 2>&1; then
    echo "Creating $VOL as a copy of luckfox-sdk (17 GB, several minutes)..."
    docker volume create $VOL >/dev/null
    docker run --rm -u root --platform linux/amd64 -v luckfox-sdk:/src:ro -v $VOL:/dst luckfox-sdk cp -a /src/. /dst/
fi

"${RUN[@]}" env BARE=$BARE bash /work/buildroot/prepare_sdk.sh

STAMP=$(date +%Y%m%d-%H%M)
LOG="$ROOT/build/build-image-$KIND$STAMP.log"
mkdir -p "$ROOT/build"
echo "Building firmware (log: $LOG)..."
"${RUN[@]}" bash -c 'cd /sdk/luckfox-pico && ./build.sh' > "$LOG" 2>&1 || { tail -30 "$LOG"; echo "BUILD FAILED (log: $LOG)"; exit 1; }

OUT="build/buildroot-image-$KIND$STAMP"
mkdir -p "$ROOT/$OUT"
"${RUN[@]}" bash -c "cd /sdk/luckfox-pico/output/image && cp -L *.img .env.txt /work/$OUT/ && cd /work/$OUT && sha256sum *.img > SHA256SUMS"
echo "$OUT" > "$ROOT/build/$LATEST"
ls -la "$ROOT/$OUT"
echo "Image: $OUT. Next: bash tools/flash.sh $OUT"
