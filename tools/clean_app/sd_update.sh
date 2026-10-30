#!/bin/sh
# sd_update.sh — SD-card update/recovery for the clean APP image.
#
# main.sh copies this script and flash_tool to /tmp/ak_update/ and runs it early
# in boot (before the sensor, WiFi and ak_rtsp start) when the card has an
# /ak_update/ folder. It must run from /tmp and use only ROOTFS tools: flashing
# APP overwrites /usr, and every busybox applet link under /usr/bin (md5sum,
# cut, cmp, ...) disappears with it. The applets it needs are linked into
# /tmp/ak_update/bin from ROOTFS /bin/busybox instead.
#
# Card layout (all optional; each item is renamed .done or .failed afterwards):
#   ak_update/wpa_supplicant.conf   -> /etc/config/wpa_supplicant.conf (WiFi recovery)
#   ak_update/ak_setup.conf         -> /etc/config/ak_setup.conf (replaces the whole file:
#                                      telnet=, ftp=, hostname=, rtsp_user= + rtsp_ha1=)
#   ak_update/reset_password        (empty file) root password back to "admin"
#   ak_update/reset_rtsp            (empty file) remove the stream login: RTSP open again
#   ak_update/reset_tuning          (empty file) remove the saved image/audio tuning: defaults again
#   ak_update/app.squashfs          APP image to flash, exactly 5,242,880 bytes
#   ak_update/app.squashfs.md5      its MD5 (required; "hash" or "hash  name")
#   ak_update/force                 skip the same-unit module check (not the others)
#   ak_update/check_only            run every check on app.squashfs, then stop (no flash)
#   ak_update/update.log            written here
#
# Restoring stock = copy original_firmware/mtdblock7.bin to ak_update/app.squashfs.
#
# Exit 0 = nothing flashed, boot continues. Once flashing starts this never
# returns: it reboots on success, and on failure it stays up (LED error blink,
# watchdog still fed) so UART can recover.
D=/tmp/ak_update
U=/mnt/ak_update
LED=/sys/class/leds/state_led
APP_SIZE=5242880
MTD=/dev/mtd7

mkdir -p $D/bin $D/new
for a in md5sum cut cmp head tail; do ln -sf /bin/busybox $D/bin/$a; done
PATH=$D/bin:/bin:/sbin

log() { echo "sd_update: $*"; read up idle < /proc/uptime; echo "[$up] $*" >> $U/update.log; sync; }

led() # blink OFF_MS ON_MS | on
{
    [ -d $LED ] || return
    if [ "$1" = on ]; then echo none > $LED/trigger; echo 1 > $LED/brightness; return; fi
    echo 1 > $LED/brightness; echo timer > $LED/trigger
    echo $2 > $LED/delay_off; echo $3 > $LED/delay_on
}

done_as() { mv "$1" "$1.$2"; sync; }

log "start: $(echo $(ls $U))"

# --- settings: cheap, applied first so "new WiFi + new image" works in one go ---
for f in wpa_supplicant.conf ak_setup.conf; do
    [ -f $U/$f ] || continue
    if cp $U/$f /etc/config/$f.new && mv /etc/config/$f.new /etc/config/$f; then
        log "installed $f"; done_as $U/$f done
    else
        log "FAILED to install $f"; done_as $U/$f failed
    fi
done
if [ -f $U/reset_password ]; then
    HASH=$(/bin/busybox mkpasswd -m md5 admin)
    if [ -f /etc/config/shadow ] && grep -q '^root:' /etc/config/shadow; then
        sed -i "s|^root:[^:]*:|root:$HASH:|" /etc/config/shadow
    else
        echo "root:$HASH:0:0:99999:7:::" >> /etc/config/shadow
    fi
    # login only reads shadow when root's passwd field is "x"; some units have
    # an inline hash there (this one did), which would win over shadow.
    if [ -f /etc/config/passwd ] && ! grep -q '^root:x:' /etc/config/passwd; then
        sed -i 's|^root:[^:]*:|root:x:|' /etc/config/passwd && log "passwd: root now uses shadow"
    fi
    sync
    if grep -q "^root:$HASH:" /etc/config/shadow && { [ ! -f /etc/config/passwd ] || grep -q '^root:x:' /etc/config/passwd; }; then
        log "root password reset to admin"; done_as $U/reset_password done
    else log "FAILED to reset password"; done_as $U/reset_password failed; fi
fi
if [ -f $U/reset_rtsp ]; then
    C=/etc/config/ak_setup.conf
    [ -f $C ] && sed -i '/^rtsp_user=/d; /^rtsp_ha1=/d' $C
    sync
    if [ ! -f $C ] || ! grep -q -e '^rtsp_user=' -e '^rtsp_ha1=' $C; then
        log "stream login removed (RTSP without password)"; done_as $U/reset_rtsp done
    else log "FAILED to remove the stream login"; done_as $U/reset_rtsp failed; fi
fi
if [ -f $U/reset_tuning ]; then
    rm -f /etc/config/ak_rtsp_tune.conf
    sync
    if [ ! -f /etc/config/ak_rtsp_tune.conf ]; then
        log "saved tuning removed (defaults)"; done_as $U/reset_tuning done
    else log "FAILED to remove the saved tuning"; done_as $U/reset_tuning failed; fi
fi

# --- APP image ---
IMG=$U/app.squashfs
[ -f $IMG ] || { log "no app.squashfs, done"; exit 0; }

reject() { log "REJECTED: $*"; done_as $IMG failed; [ -f $IMG.md5 ] && done_as $IMG.md5 failed; exit 0; }

SIZE=$(stat -c%s $IMG)
[ "$SIZE" = $APP_SIZE ] || reject "size $SIZE, expected $APP_SIZE"
[ -f $IMG.md5 ] || reject "no app.squashfs.md5"
read WANT REST < $IMG.md5
log "checking image md5 (want $WANT)"
GOT=$(md5sum $IMG | cut -d' ' -f1)
[ "$GOT" = "$WANT" ] || reject "md5 $GOT"

# Bootable, and built for this unit: loop-mount it and compare with the running /usr.
mount -t squashfs -o loop,ro $IMG $D/new || reject "not a mountable squashfs"
BAD=""
[ -f $D/new/sbin/main.sh ] || BAD="no sbin/main.sh"
if [ -z "$BAD" ] && [ ! -f $U/force ]; then
    for ko in /usr/modules/*.ko; do
        n=${ko##*/}
        [ -f $D/new/modules/$n ] || continue
        cmp -s $ko $D/new/modules/$n || { BAD="module $n differs from this unit's (other hardware revision?)"; break; }
    done
    for n in ak_isp.ko atbm6x3x_wifi_usb.ko; do
        [ -f $D/new/modules/$n ] || { BAD="$BAD missing $n"; break; }
    done
fi
umount $D/new
[ -z "$BAD" ] || reject "$BAD"
[ -f $U/force ] && log "force: module check skipped"
if [ -f $U/check_only ]; then
    log "check_only: all checks passed, would flash $WANT; not flashing"
    exit 0
fi

# --- flash (point of no return) ---
log "flashing $IMG -> $MTD"
led blink 100 100
[ -c $MTD ] || mknod $MTD c 90 14
ok=0
for try in 1 2 3; do
    # Full output to /tmp (its progress bar is ~200 KB of \r updates); summary to the log.
    $D/flash_tool $IMG $MTD > $D/flash_tool.log 2>&1
    rc=$?
    CR=$(printf '\r')
    grep -E 'FAULT SUMMARY|rror|ail' $D/flash_tool.log | while read -r line; do
        echo "${line##*$CR}" >> $U/update.log
    done
    if [ $rc = 0 ]; then
        RB=$(md5sum $MTD | cut -d' ' -f1)
        [ "$RB" = "$WANT" ] && { ok=1; break; }
        log "try $try: flash_tool ok but $MTD reads $RB"
    else
        log "try $try: flash_tool failed"
    fi
done
if [ $ok = 0 ]; then
    log "FLASH FAILED after 3 tries; APP may be corrupt. Not rebooting. Recover over UART:"
    log "  flash_tool <good image> $MTD  (e.g. original_firmware/mtdblock7.bin)"
    led blink 1000 150
    while :; do sleep 3600; done
fi

log "flash verified ($WANT), rebooting"
done_as $IMG.md5 done
done_as $IMG done
led on
cd /
umount /mnt
sync
reboot -f
# Software reboot is unreliable on this board: stop feeding the hardware
# watchdog so it resets us instead (~7 s, measured 2026-10-30). The card is
# mounted again only to log that this happened.
sleep 10
mount -t vfat /dev/mmcblk0p1 /mnt && { log "reboot -f did not reboot; stopping the watchdog feeder"; umount /mnt; }
sync
[ -f /tmp/wdt_feeder.pid ] && kill $(cat /tmp/wdt_feeder.pid)
while :; do sleep 60; done
