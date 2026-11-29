# Sourced by the other tools: how to reach the board.
#
# Default: SSH over the USB cable as a network link. This project's Buildroot
# image (tools/build_image.sh) brings up a USB NCM gadget, which macOS supports
# natively: board 172.32.0.70, Mac 172.32.0.1 (given by the board's DHCP server).
# Login is by key (~/.ssh/id_ed25519.pub in the image's authorized_keys);
# by hand, root / luckfox also works.
#   BOARD=usb            SSH tunnelled through ADB (adb forward 2222 -> :22),
#                        for the factory Ubuntu image, whose USB link is RNDIS
#   BOARD=adb            plain adb push/shell, no SSH
#   BOARD=root@<ip>      SSH over another network (Ethernet, WiFi)
BOARD_SET=${BOARD:+1}
BOARD=${BOARD:-root@172.32.0.70}
SSH_PORT=${SSH_PORT:-2222}
# Own host-key name: 172.32.0.70 / localhost may already belong to another board
SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=10 -o HostKeyAlias=luckfox-tcs34725 -o StrictHostKeyChecking=accept-new)

need_adb() {
    command -v adb >/dev/null || { echo "adb not found: brew install --cask android-platform-tools"; exit 1; }
    adb get-state >/dev/null 2>&1 || { echo "no board on ADB: check the USB cable (use the USB-C data port), then: adb devices"; exit 1; }
}
board_ssh() {     # board_ssh [ssh args...]
    if [ "$BOARD" = usb ]; then ssh "${SSH_OPTS[@]}" -p "$SSH_PORT" root@localhost "$@"
    else ssh "${SSH_OPTS[@]}" "$BOARD" "$@"; fi
}
board_sh() {      # board_sh 'command'
    if [ "$BOARD" = adb ]; then adb shell "$1"; else board_ssh "$1"; fi
}
board_push() {    # board_push localdir remotedir
    if [ "$BOARD" = adb ]; then
        adb shell "rm -rf $2 && mkdir -p $2" && adb push "$1/." "$2/" >/dev/null
    else
        board_ssh "rm -rf $2 && mkdir -p $2" && COPYFILE_DISABLE=1 tar --no-xattrs -cf - -C "$1" . | board_ssh "tar -xf - -C $2"
    fi
}
if [ "$BOARD" = adb ] || [ "$BOARD" = usb ]; then need_adb; fi
# No BOARD given and this computer's SSH key isn't on the board (a new laptop): use ADB over the same
# USB cable instead, which needs no password. To use SSH from that laptop too, add its key once:
# ssh-copy-id root@172.32.0.70 (password luckfox).
# If this laptop has no 172.32.0.1 yet (it gave up on the board's DHCP and took a
# 169.254 address), the board is also at the link-local 169.254.70.70.
if [ -z "$BOARD_SET" ] && ! ssh "${SSH_OPTS[@]}" -o ConnectTimeout=5 "$BOARD" true 2>/dev/null &&
   ssh "${SSH_OPTS[@]}" -o ConnectTimeout=5 root@169.254.70.70 true 2>/dev/null; then
    echo "board.sh: using the link-local address 169.254.70.70" >&2
    BOARD=root@169.254.70.70
fi
if [ -z "$BOARD_SET" ] && [ "$BOARD" = root@172.32.0.70 ] && ! ssh "${SSH_OPTS[@]}" -o ConnectTimeout=5 "$BOARD" true 2>/dev/null; then
    if command -v adb >/dev/null && adb get-state >/dev/null 2>&1; then
        echo "board.sh: no SSH key login to $BOARD; using ADB over USB" >&2
        BOARD=adb
    fi
fi
[ "$BOARD" = usb ] && adb forward tcp:$SSH_PORT tcp:22 >/dev/null
true
