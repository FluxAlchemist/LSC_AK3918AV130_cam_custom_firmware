#!/bin/sh
# setup.sh — the install steps of the SD-card setup mode (docs/sd_card_ap_setup.md §3.4).
#
# setupd runs one step at a time as "sh $AKS_DIR/setup.sh STEP" and reads stdout:
#   @msg TEXT     step status line (logged)      @error TEXT   failure reason
#   @pct N        step progress                  @info K=V     shown on the page
#   @dirty 0|1    APP partition partly written   @progress mksquashfs|flash|none
#                 (setupd then parses mksquashfs -percentage / flash_tool progress)
# Everything else is logged to the card. Exit 0 = step done.
#
# Steps: detect backup unit build verify flash finish | restore reboot
# (the "settings" step is done by setupd itself; passwords never reach a shell).
#
# Runs from /tmp with ROOTFS tools only: flashing overwrites /usr and with it every
# busybox applet link under /usr/bin, so the applets used here are linked from
# /bin/busybox into $D/bin. /usr is only read (unit files, module check) before
# the flash step.
#
# Environment (defaults = real setup mode; the dev test overrides some):
#   AKS_DIR=/tmp/ak_setup  AKS_SD=/tmp/sd  AKS_PAYLOAD=$AKS_SD/ak_setup/payload
#   AKS_USR=/usr  AKS_MTD=/dev/mtd  AKS_PROC_MTD=/proc/mtd  AKS_DRYRUN=0
#   AKS_WDT_PID=$AKS_DIR/wdt.pid  AKS_BUSYBOX=/bin/busybox
#   AKS_FLASH_TOOL=$AKS_DIR/flash_tool (copied from the payload by the unit step)
#   AKS_REBOOT=reboot  (tests: an absolute path; busybox ash runs its own applets
#                      before PATH, so a PATH-shadowed fake would not be used)
D=${AKS_DIR:-/tmp/ak_setup}
SD=${AKS_SD:-/tmp/sd}
PAY=${AKS_PAYLOAD:-$SD/ak_setup/payload}
USR=${AKS_USR:-/usr}
MTD=${AKS_MTD:-/dev/mtd}
PROC_MTD=${AKS_PROC_MTD:-/proc/mtd}
DRY=${AKS_DRYRUN:-0}
WDT_PID=${AKS_WDT_PID:-$D/wdt.pid}
BUSYBOX=${AKS_BUSYBOX:-/bin/busybox}
FT=${AKS_FLASH_TOOL:-$D/flash_tool}
REBOOT=${AKS_REBOOT:-reboot}
IMG=$D/app.squashfs
STAGE=$D/stage
BK=$SD/original_firmware
APP_SIZE=5242880
# Kernel builds this has been tested on (uname -v). Others: backup only, unless
# the card has ak_setup/allow_untested.
KNOWN_KERNELS="#1 Fri Nov 14 19:06:55 CST 2025"
# index:size:name, as in tools/flash_scripts/restore_full_firmware.sh
PARTS="0:204800:UBOOT 1:4096:ENV 2:4096:ENVBK 3:65536:DTB 4:1572864:KERNEL 5:1032192:ROOTFS 6:262144:CONFIG 7:5242880:APP"
REQ_MODULES="ak_isp.ko atbm6x3x_wifi_usb.ko cfg80211.ko usb-common.ko usbcore.ko ak_hcd.ko loop.ko ak_pcm.ko ak_venc_adapter.ko ak_venc_bridge.ko"
REQ_FILES="sbin/sensor_driver.sh sbin/tf_mount.sh sbin/tf_umount.sh local/_ht_hw_settings.ini share/udhcpc/default.script bin/wpa_supplicant bin/wpa_cli bin/iwconfig bin/iwlist bin/iwpriv"

mkdir -p $D/bin
for a in md5sum cut cmp head tail awk find readlink wc diff sort df du basename; do
    [ -e $D/bin/$a ] || ln -s $BUSYBOX $D/bin/$a
done
PATH=$D/bin:/bin:/sbin

msg()  { echo "@msg $*"; }
err()  { echo "@error $*"; }
pct()  { echo "@pct $1"; }
info() { echo "@info $1=$2"; }
die()  { err "$*"; exit 1; }
md5()  { md5sum "$1" | cut -d' ' -f1; }
fsize() { stat -c%s "$1" 2>/dev/null; }
drop_caches() { sync; echo 3 > /proc/sys/vm/drop_caches 2>/dev/null; }
mem_avail_kb() { awk '/^MemAvailable:/ {print $2}' /proc/meminfo; }

# --- backup state: none | verified | match-no-sums | bad:WHY ---
# UBOOT, DTB, KERNEL and ROOTFS are never written by this project, so a backup
# whose copies of those equal the flash is this unit's. CONFIG and APP can
# legitimately differ (settings, an earlier install).
check_backup()
{
    [ -d $BK ] || { echo none; return; }
    for p in $PARTS; do
        i=${p%%:*}; r=${p#*:}; size=${r%%:*}
        [ "$(fsize $BK/mtdblock$i.bin)" = "$size" ] || { echo "bad:mtdblock$i.bin missing or wrong size"; return; }
    done
    for i in 0 3 4 5; do
        cmp -s $BK/mtdblock$i.bin $MTD$i || { echo "bad:mtdblock$i.bin differs from this camera's flash"; return; }
    done
    if [ -f $BK/MD5SUMS ]; then
        if (cd $BK && md5sum -c MD5SUMS > /dev/null 2>&1); then echo verified; else echo "bad:MD5SUMS check failed"; fi
    else
        echo match-no-sums
    fi
}

# The same checks sd_update.sh makes before it flashes an image (keep in sync):
# loop-mountable squashfs, has sbin/main.sh, every kernel module it shares with
# the running /usr byte-identical, ak_isp.ko and the WiFi driver present.
# $1 = image, $2 = 1 to skip the module comparison (restore of a half-written APP).
image_checks()
{
    mkdir -p $D/new
    mount -t squashfs -o loop,ro "$1" $D/new || { echo "not a mountable squashfs"; return 1; }
    BAD=""
    [ -f $D/new/sbin/main.sh ] || BAD="no sbin/main.sh"
    if [ -z "$BAD" ] && [ "$2" != 1 ]; then
        for ko in $USR/modules/*.ko; do
            n=${ko##*/}
            [ -f $D/new/modules/$n ] || continue
            cmp -s $ko $D/new/modules/$n || { BAD="module $n differs from this unit's (other hardware revision?)"; break; }
        done
        for n in ak_isp.ko atbm6x3x_wifi_usb.ko; do
            [ -f $D/new/modules/$n ] || { BAD="$BAD missing $n"; break; }
        done
    fi
    [ -z "$BAD" ] && return 0
    umount $D/new
    echo "$BAD"
    return 1
}

# The card is the way back from a bad update (card_update.sh, sd_update.sh), and it
# runs from the image being flashed: refuse an image that would lose it. $1 = the
# mounted new image. Prints the reason and returns 1 on failure.
boot_gates()
{
    for s in sbin/main.sh sbin/sd_update.sh sbin/card_update.sh; do
        [ -f "$1/$s" ] || { echo "no $s"; return 1; }
        sh -n "$1/$s" 2> /dev/null || { echo "$s has a syntax error"; return 1; }
    done
    [ -f "$1/bin/flash_tool" ] || { echo "no bin/flash_tool"; return 1; }
    # main.sh must call card_update.sh before it starts the sensor (comments excluded)
    c=$(grep -n 'card_update\.sh' "$1/sbin/main.sh" | grep -v '^[0-9]*:[[:space:]]*#' | head -n 1 | cut -d: -f1)
    s=$(grep -n 'sensor_driver\.sh' "$1/sbin/main.sh" | grep -v '^[0-9]*:[[:space:]]*#' | head -n 1 | cut -d: -f1)
    [ -n "$c" ] || { echo "sbin/main.sh never runs card_update.sh"; return 1; }
    [ -z "$s" ] || [ "$c" -lt "$s" ] || { echo "sbin/main.sh runs card_update.sh only after the sensor driver"; return 1; }
    return 0
}

# Flash $1 (md5 $2) to APP with flash_tool, 3 tries, each verified by an
# independent md5 of the raw /dev/mtd7.
flash_img()
{
    [ -e ${MTD}7 ] || mknod ${MTD}7 c 90 14
    echo "@dirty 1"
    for try in 1 2 3; do
        msg "writing $2 to APP (try $try of 3)"
        echo "@progress flash"
        $FT "$1" ${MTD}7
        rc=$?
        echo "@progress none"
        if [ $rc = 0 ]; then
            msg "verifying ${MTD}7"
            RB=$(md5sum < ${MTD}7 | cut -d' ' -f1)
            if [ "$RB" = "$2" ]; then echo "@dirty 0"; msg "APP written and verified ($2)"; return 0; fi
            msg "try $try: flash_tool ok but ${MTD}7 reads $RB"
        else
            msg "try $try: flash_tool failed ($rc)"
        fi
    done
    return 1
}

# Nothing may run from /usr while it is overwritten (setupd's sweep should
# already have stopped everything).
usr_preflight()
{
    for p in /proc/[0-9]*; do
        pid=${p#/proc/}
        case $pid in 1|$$|$PPID) continue ;; esac
        exe=$(readlink $p/exe 2>/dev/null)
        case $exe in
            $USR/*)
                if [ "$DRY" = 1 ]; then msg "dry run: $pid runs $exe (would be stopped)"
                else kill -9 $pid 2>/dev/null && msg "stopped $pid ($exe)"; fi ;;
        esac
    done
}

feeder_alive()
{
    [ -f $WDT_PID ] && kill -0 $(cat $WDT_PID) 2>/dev/null
}

reboot_now()
{
    cd /
    sync
    umount $SD 2>/dev/null
    sync
    $REBOOT -f
    # Software reboot is unreliable on this board: stop feeding the hardware
    # watchdog so it resets us instead (~7 s).
    sleep 10
    echo "reboot -f did not reboot; stopping the watchdog feeder"
    feeder_alive && kill -9 $(cat $WDT_PID)
    sleep 30
    die "still running 30 s after the watchdog feeder stopped: unplug the camera"
}

step=$1
case $step in

detect)
    K=$(uname -v)
    info kernel "$K"
    tested=0
    for k in "$KNOWN_KERNELS"; do [ "$K" = "$k" ] && tested=1; done
    info tested $tested
    reason=""
    # partition layout
    for p in $PARTS; do
        i=${p%%:*}; r=${p#*:}; size=${r%%:*}; name=${r#*:}
        line=$(grep "^mtd$i:" $PROC_MTD)
        hex=$(echo "$line" | awk '{print $2}')
        got=$(printf '%d' 0x${hex:-0} 2>/dev/null)
        gname=$(echo "$line" | awk '{print $4}' | sed 's/"//g')
        [ "$got" = "$size" ] && [ "$gname" = "$name" ] || { reason="flash layout: mtd$i is ${gname:-missing} $got, expected $name $size"; break; }
    done
    [ -z "$reason" ] && info mtd "8 partitions, APP 5 MiB at mtd7"
    # unit files
    sensor=$(ls $USR/modules/sensor_*.ko 2>/dev/null | head -n 1)
    sensor=${sensor##*/sensor_}; sensor=${sensor%.ko}
    info sensor "${sensor:-none}"
    [ -n "$reason" ] || [ -n "$sensor" ] || reason="no sensor_*.ko driver in $USR/modules"
    if [ -z "$reason" ]; then
        for m in $REQ_MODULES; do [ -f $USR/modules/$m ] || { reason="no $m in $USR/modules"; break; }; done
    fi
    if [ -z "$reason" ]; then
        for f in $REQ_FILES; do [ -e $USR/$f ] || { reason="no $USR/$f"; break; }; done
    fi
    [ -n "$reason" ] || ls $USR/local/isp_*.conf > /dev/null 2>&1 || reason="no $USR/local/isp_*.conf"
    # our payload on the card
    if [ -z "$reason" ]; then
        if [ ! -f $PAY/MD5SUMS ]; then reason="no $PAY/MD5SUMS"
        elif ! (cd $PAY && md5sum -c MD5SUMS > /dev/null 2>&1); then reason="payload files on the card are damaged (MD5SUMS)"; fi
    fi
    if [ -z "$reason" ] && [ $tested = 0 ]; then
        if [ -f $SD/ak_setup/allow_untested ]; then msg "untested kernel, allowed by ak_setup/allow_untested"
        else reason="kernel build not tested yet: $K"; fi
    fi
    info mem_free "$(( $(mem_avail_kb) / 1024 )) MB"
    info card_free "$(df -k $SD | awk 'NR==2 {print int($4/1024)}') MB"
    b=$(check_backup)
    case $b in
        verified) info backup "verified (MD5SUMS ok)"; info backup_ok 1 ;;
        match-no-sums) info backup "present, matches this camera (no MD5SUMS yet)"; info backup_ok 1 ;;
        none) info backup "none yet"; info backup_ok 0 ;;
        *) info backup "unusable: ${b#bad:} (will be moved aside)"; info backup_ok 0 ;;
    esac
    if [ -z "$reason" ]; then info supported 1; info reason ""
    else info supported 0; info reason "$reason"; fi
    ;;

backup)
    b=$(check_backup)
    case $b in
    verified)
        msg "existing backup kept: MD5SUMS ok and it matches this camera"
        info backup "verified (MD5SUMS ok)"; info backup_ok 1; exit 0 ;;
    match-no-sums)
        if [ "$DRY" = 1 ]; then
            msg "dry run: existing backup matches this camera; would add MD5SUMS"
        else
            (cd $BK && for p in $PARTS; do md5sum mtdblock${p%%:*}.bin; done) > $BK/MD5SUMS.new || die "cannot write $BK/MD5SUMS"
            mv $BK/MD5SUMS.new $BK/MD5SUMS
            drop_caches
            (cd $BK && md5sum -c MD5SUMS > /dev/null 2>&1) || die "MD5SUMS for the existing backup does not verify"
            msg "existing backup kept (it matches this camera); MD5SUMS added. mtdblock6/7 can't be compared with the flash"
        fi
        info backup "present, matches this camera"; info backup_ok 1; exit 0 ;;
    bad:*)
        n=1; while [ -e $BK.old$n ]; do n=$((n + 1)); done
        if [ "$DRY" = 1 ]; then msg "dry run: would move the existing backup to original_firmware.old$n (${b#bad:})"; exit 0; fi
        mv $BK $BK.old$n || die "cannot move the old backup aside"
        msg "existing backup unusable (${b#bad:}): moved to original_firmware.old$n" ;;
    esac
    if [ "$DRY" = 1 ]; then msg "dry run: would dump all 8 partitions to $BK"; exit 0; fi
    free=$(df -k $SD | awk 'NR==2 {print $4}')
    [ "${free:-0}" -gt 12000 ] || die "not enough space on the card (${free} KB free, need 12 MB)"
    T=$BK.tmp
    rm -rf $T
    mkdir -p $T || die "cannot create $T"
    total=8388608; done_b=0
    for p in $PARTS; do
        i=${p%%:*}; r=${p#*:}; size=${r%%:*}; name=${r#*:}
        ok=0
        for try in 1 2 3; do
            cat $MTD$i > $T/mtdblock$i.bin || die "cannot write $T/mtdblock$i.bin"
            [ "$(fsize $T/mtdblock$i.bin)" = "$size" ] || die "mtdblock$i.bin is $(fsize $T/mtdblock$i.bin) bytes, expected $size"
            a=$(md5 $T/mtdblock$i.bin)
            b2=$(md5sum < $MTD$i | cut -d' ' -f1)      # second, independent read of the flash
            [ "$a" = "$b2" ] && { ok=1; break; }
            msg "mtd$i ($name): two reads differ, reading again"
        done
        [ $ok = 1 ] || die "mtd$i ($name) reads differently every time"
        echo "$a  mtdblock$i.bin" >> $T/MD5SUMS
        done_b=$((done_b + size))
        pct $((done_b * 90 / total))
        msg "mtd$i $name: $size bytes, md5 $a"
    done
    sync
    drop_caches
    msg "re-reading the backup from the card"
    (cd $T && md5sum -c MD5SUMS > /dev/null 2>&1) || die "backup on the card does not match what was read (card fault?)"
    mv $T $BK || die "cannot rename $T"
    sync
    info backup "verified (MD5SUMS ok)"; info backup_ok 1
    msg "backup written and verified: original_firmware/ (8 partitions + MD5SUMS)"
    ;;

unit)
    [ -f $PAY/MD5SUMS ] && (cd $PAY && md5sum -c MD5SUMS > /dev/null 2>&1) || die "payload files on the card are damaged (MD5SUMS)"
    rm -rf $STAGE $IMG $IMG.md5
    m=$(mem_avail_kb)
    [ "${m:-0}" -gt 16000 ] || die "not enough free memory: $((m / 1024)) MB, need 16 MB"
    # The unit's files come straight from the mounted /usr: that is the APP
    # partition itself (the backup's mtdblock7.bin holds the same bytes), and it
    # needs no xz-capable unsquashfs and no second copy in RAM.
    sh $D/assemble_app.sh $USR $PAY $STAGE || die "assembling the image tree failed"
    cp $PAY/bin/flash_tool $D/flash_tool && chmod 0755 $D/flash_tool || die "cannot copy flash_tool"
    set -f      # file names like bin/[ must not be globbed
    for f in $(cd $STAGE && find . -type f | sort); do
        case $f in ./sbin/main.sh|./sbin/sd_update.sh|./sbin/card_update.sh|./bin/ak_rtsp|./bin/flash_tool|./bin/webd|./VERSION|./payload.md5) continue ;; esac
        cmp -s $STAGE/$f $USR/$f || die "staged $f differs from $USR/$f"
    done
    set +f
    n=$(cd $STAGE && find . | wc -l)
    msg "staged $n entries ($(du -sk $STAGE 2>/dev/null | cut -f1) KB): this camera's drivers and tuning + our files"
    ;;

build)
    [ -d $STAGE ] || die "nothing staged (run the previous step again)"
    rm -f $IMG $IMG.md5
    msg "mksquashfs: gzip, 128 KiB blocks, all files root-owned"
    echo "@progress mksquashfs"
    $D/mksquashfs $STAGE $IMG -comp gzip -b 131072 -noappend -all-root -processors 1 -mem 8M -percentage
    rc=$?
    echo "@progress none"
    [ $rc = 0 ] || die "mksquashfs failed ($rc)"
    s=$(fsize $IMG)
    [ "${s:-0}" -gt 0 ] && [ "$s" -le $APP_SIZE ] || die "image is ${s} bytes, APP holds $APP_SIZE"
    msg "squashfs $s bytes of $APP_SIZE"
    ;;

verify)
    [ -f $IMG ] && [ -d $STAGE ] || die "no image (run the build again)"
    $D/setupd pad $IMG $APP_SIZE || die "padding failed"
    [ "$(fsize $IMG)" = $APP_SIZE ] || die "padded image is $(fsize $IMG) bytes"
    WANT=$(md5 $IMG)
    pct 20
    r=$(image_checks $IMG 0) || die "image check: $r"
    r=$(boot_gates $D/new) || { umount $D/new; die "image would lose the card update: $r"; }
    pct 40
    # round trip: every staged entry is in the image, unchanged
    n_stage=$(cd $STAGE && find . | wc -l)
    n_img=$(cd $D/new && find . | wc -l)
    BAD=""
    [ "$n_stage" = "$n_img" ] || BAD="image has $n_img entries, staged $n_stage"
    set -f      # file names like bin/[ must not be globbed
    if [ -z "$BAD" ]; then
        for f in $(cd $STAGE && find . | sort); do
            if [ -L $STAGE/$f ]; then
                [ "$(readlink $STAGE/$f)" = "$(readlink $D/new/$f)" ] || { BAD="symlink $f"; break; }
            elif [ -f $STAGE/$f ]; then
                cmp -s $STAGE/$f $D/new/$f || { BAD="file $f"; break; }
            elif [ -d $STAGE/$f ]; then
                [ -d $D/new/$f ] || { BAD="directory $f"; break; }
            fi
        done
    fi
    set +f
    pct 80
    if [ -z "$BAD" ]; then
        while read h f; do
            [ "$(md5 $D/new/$f)" = "$h" ] || { BAD="$f does not match the payload MD5SUMS"; break; }
        done < $PAY/MD5SUMS
    fi
    umount $D/new
    [ -z "$BAD" ] || die "round trip: $BAD"
    rm -rf $STAGE
    echo "$WANT" > $IMG.md5
    info image_md5 $WANT
    msg "image verified: md5 $WANT, mounts, modules = this unit's, every file round-trips"
    pct 90
    # A copy on the card, for the record and for a later SD-card update
    # (ak_update/app.squashfs + .md5 is exactly this format).
    if [ "$DRY" != 1 ]; then
        mkdir -p $SD/ak_setup/build
        if cp $IMG $SD/ak_setup/build/app.squashfs && echo "$WANT  app.squashfs" > $SD/ak_setup/build/app.squashfs.md5; then
            drop_caches
            [ "$(md5 $SD/ak_setup/build/app.squashfs)" = "$WANT" ] && msg "copy saved to ak_setup/build/app.squashfs" \
                || msg "WARNING: the copy on the card does not verify (not needed to continue)"
        else
            msg "WARNING: could not save a copy on the card (not needed to continue)"
        fi
    fi
    ;;

flash)
    [ -f $IMG ] && [ -f $IMG.md5 ] || die "no verified image (run the build again)"
    read WANT < $IMG.md5
    [ "$(fsize $IMG)" = $APP_SIZE ] && [ "$(md5 $IMG)" = "$WANT" ] || die "image in RAM no longer matches its md5"
    [ -x $FT ] || die "no flash_tool ($FT)"
    feeder_alive || die "the watchdog feeder is not running: refusing to flash"
    usr_preflight
    if [ "$DRY" = 1 ]; then msg "dry run: would flash $WANT to ${MTD}7"; exit 0; fi
    flash_img $IMG $WANT || die "writing APP failed 3 times. The partition is partly written: Retry, or Restore stock"
    ;;

finish)
    FLAG=$SD/_ht_ap_mode.conf
    if [ "$DRY" = 1 ]; then msg "dry run: would rename _ht_ap_mode.conf to .done and restart"; exit 0; fi
    if [ -f $FLAG ]; then
        rm -f $FLAG.done
        mv $FLAG $FLAG.done || die "cannot rename $FLAG"
    fi
    read up idle < /proc/uptime
    echo "[$up] setup complete: _ht_ap_mode.conf renamed to .done, restarting" >> $SD/ak_setup/setup.log
    msg "flag renamed; restarting"
    reboot_now
    ;;

reboot)
    if [ "$DRY" = 1 ]; then msg "dry run: would restart"; exit 0; fi
    read up idle < /proc/uptime
    echo "[$up] restart requested from the setup page" >> $SD/ak_setup/setup.log
    reboot_now
    ;;

restore)
    b=$(check_backup)
    case $b in verified|match-no-sums) ;; *) die "no usable backup: $b" ;; esac
    F=$BK/mtdblock7.bin
    if [ $b = verified ]; then WANT=$(awk '$2 == "mtdblock7.bin" {print $1}' $BK/MD5SUMS)
    else WANT=$(md5 $F); fi
    [ "$(md5 $F)" = "$WANT" ] || die "mtdblock7.bin does not match MD5SUMS"
    [ "$(head -c 4 $F)" = hsqs ] || die "mtdblock7.bin is not a squashfs image"
    # The module comparison is skipped: /usr may be the half-written partition.
    r=$(image_checks $F 1) || die "backup image check: $r"
    umount $D/new
    msg "backup APP image ok ($WANT)"
    if [ ! -x $FT ]; then
        cp $PAY/bin/flash_tool $FT && chmod 0755 $FT || die "cannot copy flash_tool"
    fi
    feeder_alive || die "the watchdog feeder is not running: refusing to flash"
    if [ "$DRY" = 1 ]; then msg "dry run: would flash original_firmware/mtdblock7.bin ($WANT)"; exit 0; fi
    usr_preflight
    flash_img $F $WANT || die "restoring APP failed 3 times. Do not unplug; try Restore again"
    ;;

*)
    die "unknown step '$step'"
    ;;
esac
exit 0
