#!/bin/sh
# t7_setupd_dry_run.sh — hardware test on a camera running the CLEAN image
# (docs/sd_card_ap_setup.md §4, T7 + setup page): run setupd for real on the camera,
# with its own access point, in DRY RUN mode, then put normal WiFi back by itself.
#
# What runs for real: hostapd + udhcpd (AP), setupd (page + captive DNS), and the
# install steps detect, backup (checks only), unit, build (mksquashfs on the camera:
# T7), verify (loop mount + sd_update.sh's checks), settings (to a test folder).
# What is skipped (AKS_DRYRUN=1): writing the card, flashing, renaming the flag,
# rebooting. The SD card is mounted READ-ONLY; /etc/config is not touched.
# Nothing persistent changes; a power cycle also restores normal operation.
#
# main.sh's net_keepalive loop would restart wpa_supplicant every 10 s and fight the
# AP, so it is paused (SIGSTOP) for the test and resumed after. The watchdog feeder
# subshell (/tmp/wdt_feeder.pid) is never touched.
#
# Expects in /tmp/ak_setup: setupd hostapd_real mksquashfs setup.sh assemble_app.sh
# udhcpd.conf and this script. Payload = the running image's own files (symlinks
# into /usr), so the image built here must equal the running APP file for file.
# Start it detached (WiFi telnet drops while the AP is up):
#   setsid sh /tmp/ak_setup/t7_setupd_dry_run.sh SECS 'ap-passphrase' </dev/null >/dev/null 2>&1 &
# Afterwards: /tmp/ak_setup/t7.log (summary), setup.log (setupd), hostapd.out.
PATH=/tmp/ak_setup/bin:/bin:/sbin:/usr/bin:/usr/sbin
SECS=${1:-600}
PSK=$2
D=/tmp/ak_setup
LOG=$D/t7.log
SD=/tmp/sd
IP=172.14.10.1
WPA_CONF=/etc/config/wpa_supplicant.conf

log() { echo "[$(cut -d' ' -f1 /proc/uptime)] $*" >> $LOG; }

[ ${#PSK} -ge 8 ] || { echo "passphrase must be 8+ chars"; exit 1; }
cd $D || exit 1
: > $LOG
for f in setupd hostapd_real mksquashfs setup.sh assemble_app.sh udhcpd.conf; do
    [ -f $D/$f ] || { log "missing $D/$f"; exit 1; }
done
chmod 0755 $D/setupd $D/hostapd_real $D/mksquashfs
mkdir -p $D/bin
for a in md5sum cut cmp head tail awk find readlink wc diff sort df du basename setsid; do
    ln -sf /bin/busybox $D/bin/$a
done
log "T7 dry run start, AP for ${SECS}s; $(awk '/^MemAvailable/ {print $2}' /proc/meminfo) kB available"

# --- find net_keepalive: the main.sh child that is not the watchdog feeder ---
FEEDER=$(cat /tmp/wdt_feeder.pid)
MAIN=""; NK=""
for p in /proc/[0-9]*; do
    grep -q main.sh $p/cmdline 2>/dev/null || continue
    pid=${p#/proc/}
    pp=$(awk '/^PPid:/ {print $2}' $p/status)
    [ "$pp" = 1 ] && MAIN=$pid
done
for p in /proc/[0-9]*; do
    pid=${p#/proc/}
    [ "$(awk '/^PPid:/ {print $2}' $p/status 2>/dev/null)" = "$MAIN" ] || continue
    grep -q main.sh $p/cmdline 2>/dev/null || continue
    [ "$pid" = "$FEEDER" ] && continue
    NK="$NK $pid"
done
NK=${NK# }
case "$NK" in ""|*" "*) log "cannot identify net_keepalive (main=$MAIN feeder=$FEEDER candidates='$NK'); not starting"; exit 1 ;; esac
log "main.sh=$MAIN feeder=$FEEDER net_keepalive=$NK"

# --- payload = the running image's own files; card read-only ---
mkdir -p $D/payload/bin $D/payload/sbin $D/etc_test
for f in bin/ak_rtsp bin/flash_tool sbin/main.sh sbin/sd_update.sh; do ln -sf /usr/$f $D/payload/$f; done
(cd $D/payload && md5sum bin/ak_rtsp bin/flash_tool sbin/main.sh sbin/sd_update.sh > MD5SUMS)
cp /etc/config/shadow $D/etc_test/shadow
mkdir -p $SD
if [ -b /dev/mmcblk0p1 ] && mount -t vfat -o ro /dev/mmcblk0p1 $SD; then log "card mounted read-only on $SD"
else log "no card: backup step sees none"; fi

cat > $D/hostapd.conf <<EOF
interface=wlan0
driver=nl80211
ctrl_interface=$D/hostapd_ctrl
ssid=LSC-Setup-test
hw_mode=g
channel=6
ieee80211n=1
wmm_enabled=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=$PSK
EOF
touch $D/udhcpd.leases

# --- AP up ---
kill -STOP $NK
killall wpa_supplicant udhcpc 2>/dev/null
sleep 2
ifconfig wlan0 $IP netmask 255.255.255.0 up
$D/hostapd_real -B -P $D/hostapd.pid $D/hostapd.conf > $D/hostapd.out 2>&1
sleep 3
ifconfig wlan0 $IP netmask 255.255.255.0 up
udhcpd -S $D/udhcpd.conf
kill -0 "$(cat $D/hostapd.pid 2>/dev/null)" 2>/dev/null && log "hostapd running" || log "hostapd NOT running: $(tail -n 3 $D/hostapd.out)"

AKS_DRYRUN=1 AKS_SWEEP=0 AKS_ETC=$D/etc_test AKS_LOG=$D/setup.log AKS_PAYLOAD=$D/payload \
AKS_WDT_PID=/tmp/wdt_feeder.pid AKS_SD=$SD \
    setsid $D/setupd serve < /dev/null > $D/setupd.out 2>&1 &
SPID=$!
log "setupd started (pid $SPID): join LSC-Setup-test, open http://$IP/"

# --- watch: memory low-water mark, clients ---
END=$(( $(cut -d. -f1 /proc/uptime) + SECS ))
MINMEM=999999; n=0
while [ $(cut -d. -f1 /proc/uptime) -lt $END ]; do
    m=$(awk '/^MemAvailable/ {print $2}' /proc/meminfo)
    [ "$m" -lt "$MINMEM" ] && MINMEM=$m
    n=$((n + 1))
    if [ $((n % 15)) = 0 ]; then
        log "mem ${m} kB (min $MINMEM), /tmp $(df -k /tmp | awk 'NR==2 {print $3}') kB used, clients: $(echo $(awk 'NR>1 {print $1}' /proc/net/arp))"
        kill -0 $SPID 2>/dev/null || log "setupd DIED"
    fi
    sleep 2
done
log "lowest MemAvailable during the test: $MINMEM kB"

# --- back to STA ---
kill $SPID 2>/dev/null
kill "$(cat $D/hostapd.pid 2>/dev/null)" 2>/dev/null
killall udhcpd 2>/dev/null
sleep 3
ifconfig wlan0 0.0.0.0
sta_up() {
    wpa_supplicant -Dnl80211 -i wlan0 -c $WPA_CONF -B
    udhcpc -i wlan0 -x hostname:IPCamera > /dev/null 2>&1 &
    n=0
    while [ $n -lt 60 ]; do
        ifconfig wlan0 | grep -q 'inet addr' && return 0
        sleep 2; n=$((n + 2))
    done
    return 1
}
if sta_up; then
    log "STA back: $(ifconfig wlan0 | grep 'inet addr')"
else
    log "STA failed, reloading the WiFi driver"
    killall wpa_supplicant udhcpc 2>/dev/null
    rmmod atbm6x3x_wifi_usb
    insmod /usr/modules/atbm6x3x_wifi_usb.ko wifi_bt_comb=1 atbm_printk_mask=0
    sleep 3
    ifconfig wlan0 up
    if sta_up; then log "STA back after reload: $(ifconfig wlan0 | grep 'inet addr')"
    else log "STA still down: power-cycle the camera"; fi
fi
kill -CONT $NK
log "net_keepalive resumed"

# --- T7: the image built on the camera vs the running APP, file for file ---
if [ -f $D/app.squashfs ]; then
    log "built image: $(stat -c%s $D/app.squashfs) bytes, md5 $(md5sum $D/app.squashfs | cut -d' ' -f1)"
    mkdir -p $D/t7new
    if mount -t squashfs -o loop,ro $D/app.squashfs $D/t7new; then
        set -f
        BAD=0; N=0
        for f in $(cd $D/t7new && find . | sort); do
            N=$((N + 1))
            if [ -L $D/t7new/$f ]; then [ "$(readlink $D/t7new/$f)" = "$(readlink /usr/$f)" ] || { log "T7 symlink differs: $f"; BAD=1; }
            elif [ -f $D/t7new/$f ]; then cmp -s $D/t7new/$f /usr/$f || { log "T7 file differs: $f"; BAD=1; }
            elif [ -d $D/t7new/$f ]; then [ -d /usr/$f ] || { log "T7 dir missing in /usr: $f"; BAD=1; }; fi
        done
        set +f
        NU=$(cd /usr && find . | wc -l)
        [ "$N" = "$NU" ] || { log "T7 entry count: image $N, /usr $NU"; BAD=1; }
        [ $BAD = 0 ] && log "T7 PASS: on-camera image = running APP, $N entries" || log "T7 FAIL (see above)"
        umount $D/t7new
    else
        log "T7: built image does not mount"
    fi
    rm -f $D/app.squashfs          # 5 MB of RAM; md5 is in the log
else
    log "T7: no image was built (install not started from the page?)"
fi
grep -q " $SD " /proc/mounts && umount $SD
log "T7 dry run done"
