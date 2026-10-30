# Sourced by the other tools: how to reach the board.
# Default: ADB over the USB cable. It works from a Mac with a factory board
# (the factory USB network is RNDIS, which macOS has no driver for).
# Over a network instead (Ethernet, WiFi, or a Linux/Windows host where the
# RNDIS link at 172.32.0.93 works): BOARD=root@<ip> tools/deploy.sh
BOARD=${BOARD:-adb}

need_adb() {
    command -v adb >/dev/null || { echo "adb not found: brew install --cask android-platform-tools"; exit 1; }
    adb get-state >/dev/null 2>&1 || { echo "no board on ADB: check the USB cable (use the USB-C data port), then: adb devices"; exit 1; }
}
board_sh() {      # board_sh 'command'   (stdin passed through)
    if [ "$BOARD" = adb ]; then adb shell "$1"; else ssh "$BOARD" "$1"; fi
}
board_push() {    # board_push localdir remotedir
    if [ "$BOARD" = adb ]; then
        adb shell "rm -rf $2 && mkdir -p $2" && adb push "$1/." "$2/" >/dev/null
    else
        ssh "$BOARD" "rm -rf $2 && mkdir -p $2" && COPYFILE_DISABLE=1 tar -cf - -C "$1" . | ssh "$BOARD" "tar -xf - -C $2"
    fi
}
[ "$BOARD" = adb ] && need_adb
true
