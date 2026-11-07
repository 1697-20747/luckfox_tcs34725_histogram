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
