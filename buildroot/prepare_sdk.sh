#!/bin/bash
# Prepares this project's own copy of the Luckfox SDK (Docker volume
# luckfox-sdk-tcs, copied once from luckfox_buildroot_yolo's luckfox-sdk, which
# is never touched) for a histogram-only Buildroot image for the Pico Ultra.
# Run as root inside the container, repo at /work (tools/build_image.sh does):
#   docker run --rm -u root --platform linux/amd64 -v luckfox-sdk-tcs:/sdk \
#     -v "$(pwd)":/work luckfox-sdk bash /work/buildroot/prepare_sdk.sh
#
#  1. Stock Luckfox kernel and board config: undo the YOLO project's kernel
#     patches (MPU-6050, watchdog, sysrq) and its overlay, if this copy has them.
#  2. Keep the two build fixes the YOLO project found necessary: root mounted
#     read-write at boot, and rootfs file ownership restored before mkfs.
#  3. Add overlay-tcs (buildroot/overlay-tcs + the logger) as the last overlay.
#     With BARE=1, the overlay leaves the logger out: a plain Buildroot system
#     with I2C2 on, USB NCM + DHCP for the laptop, luckfox.local, SSH (root /
#     luckfox, or the built-in key), rkipc/telnet/Samba off.
# Idempotent.
set -euo pipefail

SDK=/sdk/luckfox-pico
CFG_DIR=$SDK/project/cfg/BoardConfig_IPC
BOARD_MK=BoardConfig-EMMC-Buildroot-RV1106_Luckfox_Pico_Ultra-IPC.mk
NAME=overlay-tcs
cd $SDK
git config --global --add safe.directory '*'

# 1. stock kernel + board config
KFILES="sysdrv/source/kernel/arch/arm/boot/dts/rv1106-luckfox-pico-ultra-ipc.dtsi
        sysdrv/source/kernel/arch/arm/configs/luckfox_rv1106_linux_defconfig
        sysdrv/source/kernel/drivers/iio/imu/inv_mpu6050/inv_mpu_core.c"
git checkout -- $KFILES project/cfg/BoardConfig_IPC/$BOARD_MK
rm -f .yolo-kernel-patches
rm -rf $CFG_DIR/overlay/overlay-yolo
echo "kernel + board config: stock ($(git status --short -- $KFILES project/cfg | wc -l) changed files left)"

# the board config must be the selected one (./build.sh lunch, Pico Ultra eMMC Buildroot)
[ "$(readlink -f .BoardConfig.mk)" = "$CFG_DIR/$BOARD_MK" ] || ln -sf "$CFG_DIR/$BOARD_MK" .BoardConfig.mk
readlink -f .BoardConfig.mk

# 2a. root read-write at boot (see luckfox_buildroot_yolo apply_overlay.sh: a
#     read-only root after a power cut otherwise). build.sh is a symlink.
BUILD_SH=$(readlink -f $SDK/build.sh)
grep -q 'SYS_BOOTARGS="sys_bootargs= rw"' "$BUILD_SH" ||
    sed -i 's/^\(\s*\)SYS_BOOTARGS="sys_bootargs="$/\1SYS_BOOTARGS="sys_bootargs= rw"/' "$BUILD_SH"
grep -n 'SYS_BOOTARGS="sys_bootargs' "$BUILD_SH"

# 2b. rootfs ownership fix, hooked into every copy of the SDK's ext4 packer
for MKFS in $SDK/sysdrv/tools/pc/e2fsprogs/mkfs_ext4.sh $SDK/sysdrv/out/bin/pc/mkfs_ext4.sh \
            $SDK/output/out/sysdrv_out/pc/mkfs_ext4.sh; do
    [ -f "$MKFS" ] || continue
    cp /work/buildroot/fix_ownership.py "$(dirname "$MKFS")/fix_ownership.py"
    grep -q 'fix_ownership.py' "$MKFS" ||
        sed -i '0,/^mkfs.ext4 -d \$src/s||# luckfox_tcs34725_histogram: fix_ownership\npython3 "$(dirname "$0")/fix_ownership.py" "$src"\n&|' "$MKFS"
    echo "ownership hook: $MKFS"
done

# 3. overlay: board files + the logger (binary from tools/build.sh), unless BARE=1
O=$CFG_DIR/overlay/$NAME
rm -rf "$O"
cp -a /work/buildroot/$NAME "$O"
if [ "${BARE:-0}" = 1 ]; then
    echo "BARE=1: no logger in the image"
    # The SDK reuses its rootfs staging dir between builds and only rsyncs
    # overlays onto it, so drop the logger a previous build may have left there.
    for d in $SDK/output/out/rootfs_*; do
        [ -d "$d" ] && rm -rf "$d/root/tcs_logger" "$d/etc/init.d/S99tcs_logger" && echo "cleaned $d"
    done
else
    [ -x /work/build/board/tcs_logger ] || { echo "missing build/board/tcs_logger: run tools/build.sh first"; exit 1; }
    mkdir -p "$O/root/tcs_logger"
    cp /work/build/board/tcs_logger "$O/root/tcs_logger/"
    cp -R /work/www "$O/root/tcs_logger/www"
    cp /work/board/tcs_logger.env "$O/root/tcs_logger/"
    cp /work/board/S99tcs_logger "$O/etc/init.d/"
    chmod 755 "$O/root/tcs_logger/tcs_logger"
fi
# 3a. luckfox-mdns (src/luckfox_mdns.c): answers luckfox.local, in both
#     variants (started by S52mdns). Static, built with the SDK's toolchain.
TC=$SDK/tools/linux/toolchain/arm-rockchip830-linux-uclibcgnueabihf/bin/arm-rockchip830-linux-uclibcgnueabihf
mkdir -p "$O/usr/bin"
${TC}-gcc -O2 -Wall -Wextra -static -o "$O/usr/bin/luckfox-mdns" /work/src/luckfox_mdns.c
${TC}-strip "$O/usr/bin/luckfox-mdns"
echo "luckfox-mdns: built"
# 3b. luckfox-config fix: in this SDK's device tree "i2c2 = ..." is in both
#     /aliases and /__symbols__, so luckfox_get_device_name returns the node path
#     twice, the generated overlay doesn't parse, and luckfox.cfg's
#     I2C2_M0_STATUS=1 never creates /dev/i2c-2 (seen 2026-11-07). Keep the first match.
LC=$CFG_DIR/overlay/overlay-luckfox-config/usr/bin/luckfox-config
mkdir -p "$O/usr/bin"
sed '/device_node_name=$(grep "$device_node =" /s/)$/ | head -n 1)/' "$LC" > "$O/usr/bin/luckfox-config"
grep -q 'device_node =" .*| head -n 1)$' "$O/usr/bin/luckfox-config" || { echo "luckfox-config patch did not apply"; exit 1; }
chmod 755 "$O/usr/bin/luckfox-config"
echo "luckfox-config: device-name fix applied"

find "$O" -name .DS_Store -delete
chmod 755 "$O"/etc/init.d/*
grep -q "^export RK_POST_OVERLAY=\".* $NAME\"" "$CFG_DIR/$BOARD_MK" ||
    sed -i "s/^export RK_POST_OVERLAY=\"\(.*\)\"/export RK_POST_OVERLAY=\"\1 $NAME\"/" "$CFG_DIR/$BOARD_MK"
grep '^export RK_POST_OVERLAY=' "$CFG_DIR/$BOARD_MK"
find "$O" -type f | sed "s|$CFG_DIR/overlay/||" | sort
