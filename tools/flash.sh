#!/bin/bash
# Flash a Buildroot image from tools/build_image.sh to the board's eMMC, from
# the Mac, with the board in maskrom mode:
#   1. Unplug the board. Hold BOOT, plug the USB-C cable in, release BOOT.
#   2. bash tools/flash.sh [build/buildroot-image-YYYYMMDD-HHMM] [--yes]
# THIS REPLACES THE WHOLE SYSTEM ON THE BOARD (back up first: tools/backup_emmc.sh).
#
# Same method luckfox_buildroot_yolo verified on this hardware (tools/
# flash_buildroot.sh there, 2026-10-10): rkdeveloptool `db` with the merged
# download loader, then `wl` each partition image at its start sector. The
# sectors are worked out from the image's own partition table (.env.txt), so
# nothing is hard-coded. rkdeveloptool (macOS build) and the loader are copied
# from luckfox_buildroot_yolo/build/ into build/flash/ on first use.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
YOLO_BUILD="$ROOT/../luckfox_buildroot_yolo/build"
mkdir -p "$ROOT/build/flash"
RKDT="$ROOT/build/flash/rkdeveloptool"
LOADER="$ROOT/build/flash/rv1106_download_v1.15.108.bin"
[ -x "$RKDT" ] || cp "$YOLO_BUILD/rkdeveloptool/rkdeveloptool" "$RKDT"
[ -f "$LOADER" ] || cp "$YOLO_BUILD/rv1106_download_v1.15.108.bin" "$LOADER"

YES=0; DIR=""
for a in "$@"; do [ "$a" = --yes ] && YES=1 || DIR="$a"; done
DIR="${DIR:-$ROOT/$(cat "$ROOT/build/LATEST_BUILDROOT_IMAGE")}"
echo "Images: $DIR"
(cd "$DIR" && shasum -a 256 -c SHA256SUMS >/dev/null) && echo "checksums OK"

# blkdevparts=mmcblk0:32K(env),512K@32K(idblock),256K(uboot),32M(boot),... -> name:sector
PARTS=$(tr '\0' '\n' < "$DIR/.env.txt" | sed -n 's/^blkdevparts=mmcblk0://p' | tr ',' '\n' | awk '
    function bytes(s) { n = s + 0; u = substr(s, length(s));
        return u == "K" ? n * 1024 : u == "M" ? n * 1048576 : u == "G" ? n * 1073741824 : n }
    { name = $0; sub(/.*\(/, "", name); sub(/\).*/, "", name)
      spec = $0; sub(/\(.*/, "", spec)
      split(spec, p, "@"); if (p[2] != "") off = bytes(p[2])
      printf "%s:%d ", name, off / 512
      if (p[1] != "-") off += bytes(p[1]) }')
[ -n "$PARTS" ] || { echo "No partition table in $DIR/.env.txt"; exit 1; }
echo "Partitions (name:start sector): $PARTS"
for p in $PARTS; do [ -f "$DIR/${p%%:*}.img" ] || { echo "missing ${p%%:*}.img"; exit 1; }; done

"$RKDT" ld | grep -q Maskrom || { echo "Board not in maskrom mode: unplug, hold BOOT, plug in, release BOOT."; "$RKDT" ld || true; exit 1; }
if [ $YES != 1 ]; then
    read -r -p "Replace everything on the board with this image? Type YES: " ok
    [ "$ok" = YES ] || { echo "Aborted, nothing written."; exit 1; }
fi

"$RKDT" db "$LOADER"
sleep 2
"$RKDT" rfi | grep "Flash Size" || true
for p in $PARTS; do
    name=${p%%:*}; sector=${p##*:}
    echo "== $name.img -> sector $sector"
    "$RKDT" wl "$sector" "$DIR/$name.img"
done
"$RKDT" rd
echo "Flashed; the board is rebooting. In ~20 s, with the laptop's USB network on automatic"
echo "(DHCP from the board): ssh root@luckfox.local (password luckfox; or root@172.32.0.70),"
echo "and with the logger image the page at http://luckfox.local/"
