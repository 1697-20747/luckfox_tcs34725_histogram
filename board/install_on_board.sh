#!/bin/sh
# Runs ON the board (pushed and started by tools/deploy.sh), from the folder
# holding the new files. Luckfox Pico Ultra with Luckfox's Ubuntu (systemd) or
# Buildroot image. Installs:
#   /root/tcs_logger/{tcs_logger,www/,tcs_logger.env}   program + web page
#   tcs_logger.service (systemd) or /etc/init.d/S99tcs_logger (Buildroot)
#                                                        starts it at boot
#   /userdata/tcs_logs/                                  recordings (kept)
#   /etc/luckfox.cfg: I2C2_M0_STATUS=1                   header I2C2 on (pins SCL GPIO1_A0 / SDA GPIO1_A1)
# Exit code 10: installed, but a reboot is needed before the I2C bus appears.
set -e
SRC=$(cd "$(dirname "$0")" && pwd)
APP=/root/tcs_logger

# the factory image normally mounts / read-write; make sure
touch /etc/.tcs_rw_test 2>/dev/null && rm -f /etc/.tcs_rw_test || mount -o remount,rw /

# systemd (Ubuntu image) or plain init scripts (Buildroot image)
SYSTEMD=0
[ -d /run/systemd/system ] && SYSTEMD=1

# stop a running copy first (SIGTERM closes an open recording cleanly)
if [ $SYSTEMD = 1 ]; then
    systemctl stop tcs_logger 2>/dev/null || true
else
    [ -x /etc/init.d/S99tcs_logger ] && /etc/init.d/S99tcs_logger stop || true
fi
sleep 1

mkdir -p $APP /userdata/tcs_logs
# rename into place, never write over a running binary
cp "$SRC/tcs_logger" $APP/tcs_logger.new && chmod 755 $APP/tcs_logger.new && mv -f $APP/tcs_logger.new $APP/tcs_logger
[ -f $APP/tcs_logger.env ] && [ "${FORCE_ENV:-0}" != 1 ] || cp "$SRC/tcs_logger.env" $APP/tcs_logger.env
rm -rf $APP/www.new && cp -R "$SRC/www" $APP/www.new && rm -rf $APP/www && mv $APP/www.new $APP/www
if [ $SYSTEMD = 1 ]; then
    cp "$SRC/tcs_logger.service" /etc/systemd/system/tcs_logger.service
    systemctl daemon-reload
    systemctl enable tcs_logger >/dev/null 2>&1
else
    cp "$SRC/S99tcs_logger" /etc/init.d/S99tcs_logger && chmod 755 /etc/init.d/S99tcs_logger
fi

# This project's Buildroot image (it has S51dnsmasq): bring its USB link up
# to date too, so plug and play improves without a reflash. Takes effect now
# (link-local address, health check, responder) and fully on the next boot.
if [ $SYSTEMD = 0 ] && [ -x /etc/init.d/S51dnsmasq ] && [ -d "$SRC/usblink" ]; then
    for f in S50usbdevice S99usb0config; do
        cp "$SRC/usblink/$f" /etc/init.d/$f.new && chmod 755 /etc/init.d/$f.new && mv -f /etc/init.d/$f.new /etc/init.d/$f
    done
    if [ -x "$SRC/usblink/luckfox-mdns" ]; then
        cp "$SRC/usblink/luckfox-mdns" /usr/bin/luckfox-mdns.new && chmod 755 /usr/bin/luckfox-mdns.new &&
            mv -f /usr/bin/luckfox-mdns.new /usr/bin/luckfox-mdns
        killall luckfox-mdns 2>/dev/null || true      # S52mdns's loop restarts it, new binary
    fi
    ip addr show usb0 2>/dev/null | grep -q "169.254.70.70/" ||
        ip addr add 169.254.70.70/16 dev usb0 label usb0:1 2>/dev/null || true
    pkill -f S99usb0config 2>/dev/null || true       # restart the USB watcher with the new script
    /etc/init.d/S99usb0config start >/dev/null 2>&1 </dev/null &
    echo "USB link: link-local 169.254.70.70, health check, mDNS updated"
fi

# I2C2_M0 is disabled in the factory device tree. Luckfox's own luckfox-config
# applies /etc/luckfox.cfg at every boot (S99luckfoxconfigload, which runs
# before S99tcs_logger), so enabling it there needs no firmware change.
# Same NAME=value format luckfox-config writes itself; 100 kHz bus.
CFG=/etc/luckfox.cfg
touch $CFG
setcfg() {
    if grep -q "^$1=" $CFG; then sed -i "s/^$1=.*/$1=$2/" $CFG; else echo "$1=$2" >> $CFG; fi
}
setcfg I2C2_M0_STATUS 1
setcfg I2C2_M0_SPEED 100000
sync

if [ ! -e /dev/i2c-2 ]; then
    echo "I2C2 enabled in $CFG; it appears after a reboot."
    exit 10
fi
if [ $SYSTEMD = 1 ]; then systemctl start tcs_logger; else /etc/init.d/S99tcs_logger start; fi
sleep 2
tail -n 4 /tmp/tcs_logger.log 2>/dev/null || true
