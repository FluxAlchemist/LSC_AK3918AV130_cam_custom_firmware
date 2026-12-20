#!/bin/sh
# card_update.sh — update this camera from a release card, built on the camera
# (docs/superpowers/specs/2026-12-20-install-update-ux-design.md §2-3).
#
# main.sh copies this to /tmp and runs it at boot (step 3b, card mounted on /mnt,
# before the sensor, WiFi and ak_rtsp start) when the card has ak_setup/payload/.
# If the card's payload differs from the one this image was built from
# (/usr/payload.md5), it runs the setup flow's own steps from the card's
# ak_setup/setup.sh: unit (this camera's drivers and tuning from /usr + the
# payload), build, verify (incl. the gates that keep this card path alive), flash,
# reboot. Nothing in /etc/config is touched.
#
# Exit 0 = boot continues (nothing to do, or refused before flashing; the reason
# is in ak_setup/update.log and ak_setup/update.failed stops retries of the same
# payload). Once flashing has started this never returns: it restarts the camera
# on success and stays up with the error blink if APP is partly written.
#
# Environment (defaults = camera; the PC test overrides them):
#   CU_MNT=/mnt CU_USR=/usr CU_TMP=/tmp/ak_setup CU_MTD=/dev/mtd
#   CU_WDT_PID=/tmp/wdt_feeder.pid CU_BUSYBOX=/bin/busybox CU_REBOOT=reboot
#   CU_FLASH_TOOL (test: fake flash_tool)  CU_WRAP (test: e.g. "qemu-arm-static -cpu arm926",
#   runs the card's ARM mksquashfs/setupd through wrappers made after the MD5 check)
MNT=${CU_MNT:-/mnt}
USR=${CU_USR:-/usr}
D=${CU_TMP:-/tmp/ak_setup}
U=$MNT/ak_setup
P=$U/payload
LED=/sys/class/leds/state_led
TOOLS="setup.sh assemble_app.sh mksquashfs setupd"
PATH=/bin:/sbin

[ -f $P/MD5SUMS ] || exit 0
cmp -s $P/MD5SUMS $USR/payload.md5 2>/dev/null && exit 0

mkdir -p $D/bin
for a in md5sum cut cmp head tail; do ln -sf ${CU_BUSYBOX:-/bin/busybox} $D/bin/$a; done
PATH=$D/bin:/bin:/sbin

log() { read up idle < /proc/uptime; echo "card_update: $*"; echo "[$up] $*" >> $U/update.log; sync; }
led() # blink OFF_MS ON_MS
{
    [ -d $LED ] || return
    echo 1 > $LED/brightness; echo timer > $LED/trigger
    echo $1 > $LED/delay_off; echo $2 > $LED/delay_on
}
ID=$(md5sum $P/MD5SUMS | cut -d' ' -f1)
give_up() { log "$*"; echo $ID > $U/update.failed; sync; led 500 500; exit 0; }

if [ -f $U/update.failed ] && [ "$(cat $U/update.failed)" = "$ID" ]; then
    log "skipped: this update failed before (delete ak_setup/update.failed to try again)"
    exit 0
fi

# A payload from before card updates (an old setup card left in the camera) has no
# card_update.sh, and its setup.sh has no boot gates: building from it would flash
# an image that can no longer be updated from a card. Never use one.
[ -f $P/sbin/card_update.sh ] || give_up "not used: this card's payload is older than card updates (no sbin/card_update.sh)"

NEW=$(cat $P/VERSION 2>/dev/null); OLD=$(cat $USR/VERSION 2>/dev/null)
log "updating ${NEW:-unknown} over ${OLD:-unknown}"

# --- the card's tools to RAM, checked ---
for f in $TOOLS; do
    [ -f $U/MD5SUMS ] && cp $U/$f $D/ || give_up "refused: cannot copy ak_setup/$f"
done
BAD=""
for f in $TOOLS; do
    h=$(sed -n "s/^\([0-9a-f]*\)  $f\$/\1/p" $U/MD5SUMS)
    [ -n "$h" ] && [ "$(md5sum $D/$f | cut -d' ' -f1)" = "$h" ] || BAD="$BAD $f"
done
[ -z "$BAD" ] || give_up "refused: damaged files on the card:$BAD"
chmod 0755 $D/mksquashfs $D/setupd
if [ -n "$CU_WRAP" ]; then
    for b in mksquashfs setupd; do
        mv $D/$b $D/$b.arm
        printf '#!/bin/sh\nexec %s %s "$@"\n' "$CU_WRAP" $D/$b.arm > $D/$b
        chmod 0755 $D/$b
    done
fi

led 100 100
export AKS_DIR=$D AKS_SD=$MNT AKS_PAYLOAD=$P AKS_USR=$USR AKS_MTD=${CU_MTD:-/dev/mtd} \
       AKS_WDT_PID=${CU_WDT_PID:-/tmp/wdt_feeder.pid} AKS_BUSYBOX=${CU_BUSYBOX:-/bin/busybox} \
       AKS_REBOOT=${CU_REBOOT:-reboot}
[ -n "$CU_FLASH_TOOL" ] && export AKS_FLASH_TOOL=$CU_FLASH_TOOL

# run_step STEP: setup.sh's @msg/@error lines to the log (progress output dropped);
# sets ERR (last @error) and DIRTY (1 once APP is partly written). Returns its exit code.
DIRTY=0
run_step()
{
    sh $D/setup.sh $1 > $D/step.out 2>&1
    rc=$?
    ERR=""
    CR=$(printf '\r')
    while read -r line; do
        line=${line##*$CR}
        case $line in
            "@msg "*)   log "  ${line#@msg }" ;;
            "@error "*) ERR=${line#@error }; log "  error: $ERR" ;;
            "@dirty 1") DIRTY=1 ;;
            "@dirty 0") DIRTY=0 ;;
        esac
    done < $D/step.out
    return $rc
}

for s in unit build verify flash; do
    log "step $s"
    if ! run_step $s; then
        if [ $s = flash ] && [ $DIRTY = 1 ]; then
            log "FLASH FAILED: APP is partly written. Recover with ak_update/app.squashfs ="
            log "  original_firmware/mtdblock7.bin (or another good image), or over UART."
            led 1000 150
            while :; do sleep 3600; done
        fi
        give_up "update failed at $s: ${ERR:-exit $rc}"
    fi
done

log "flashed $(cat $D/app.squashfs.md5), restarting"
rm -f $U/update.failed
sh $D/setup.sh reboot > $D/step.out 2>&1
log "restart did not happen: $(tail -n 2 $D/step.out)"
while :; do sleep 3600; done
