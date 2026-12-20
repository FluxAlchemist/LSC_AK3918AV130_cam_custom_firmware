#!/bin/bash
# test_card_update_local.sh — the card update (card_update.sh) on the PC, no camera.
#
# The "camera" is an installed one: /usr = an unpacked clean image of unit 1 (built
# before payload.md5 existed, so any release card is "different"), mtd7 = that image.
# The card's ARM mksquashfs/setupd run under qemu-arm; flash_tool and reboot are fakes.
#
#   wsl -u root bash tools/clean_app/test_card_update_local.sh CARD_DIR
#     CARD_DIR  a card made by tools/setup_mode/make_card.sh
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
CARD="${1:?usage: test_card_update_local.sh CARD_DIR}"
QEMU="${QEMU:-$REPO/tools/setup_mode/build/qemu/x/usr/bin/qemu-arm-static}"
BASE="${BASE_IMG:-$REPO/private/clean_app_build_20261220_unit1/ak_rtsp_clean_20261220_022438.squashfs}"
T=/tmp/akcu
PASS=0; FAILS=0
ok()   { echo "  ok   $*"; PASS=$((PASS + 1)); }
bad()  { echo "  FAIL $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

[ "$(id -u)" = 0 ] || { echo "run as root (wsl -u root)"; exit 1; }
[ -x "$QEMU" ] || { echo "no qemu-arm-static at $QEMU"; exit 1; }
[ -f "$BASE" ] || { echo "no base image $BASE"; exit 1; }

stop_all()
{
    [ -f $T/cu.pid ] && kill -9 -- -$(cat $T/cu.pid) 2>/dev/null
    pkill -9 -f "$T/tmp/setup.sh" 2>/dev/null
    umount $T/tmp/new 2>/dev/null
    [ -f $T/wdt.pid ] && kill $(cat $T/wdt.pid) 2>/dev/null
    rm -f $T/cu.pid
}

world() # fresh installed camera + card
{
    stop_all
    rm -rf $T; mkdir -p $T/mtd $T/bin
    unsquashfs -q -n -d $T/usr "$BASE" > /dev/null
    cp "$BASE" $T/mtd/mtd7
    cp -r "$CARD" $T/sd
    cat > $T/bin/flash_tool <<EOF
#!/bin/sh
[ -f $T/flash_fail ] && { echo "Error: Write to MTD device failed (fake)" >&2; head -c 300000 "\$1" > "\$2"; exit 1; }
cp "\$1" "\$2"
echo "FAULT SUMMARY: 0/1280 chunks needed at least one retry"
EOF
    printf '#!/bin/sh\ntouch %s/rebooted\nkill -STOP $PPID\n' $T > $T/bin/reboot
    chmod 0755 $T/bin/*
    sleep 100000 & echo $! > $T/wdt.pid
}

run_cu() # foreground or "bg"
{
    local bg=${1:-}
    cp $HERE/card_update.sh $T/card_update.sh
    set -- env CU_MNT=$T/sd CU_USR=$T/usr CU_TMP=$T/tmp CU_MTD=$T/mtd/mtd CU_WDT_PID=$T/wdt.pid \
        CU_BUSYBOX=/bin/busybox CU_REBOOT=$T/bin/reboot CU_FLASH_TOOL=$T/bin/flash_tool \
        "CU_WRAP=$QEMU -cpu arm926" busybox sh $T/card_update.sh
    if [ "$bg" = bg ]; then setsid "$@" > $T/cu.out 2>&1 & echo $! > $T/cu.pid
    else timeout 120 "$@" > $T/cu.out 2>&1; echo $? > $T/cu.rc; fi
}
wait_for() # file-or-grep-expression seconds
{
    for i in $(seq $2); do eval "$1" && return 0; sleep 1; done
    return 1
}
LOG=$T/sd/ak_setup/update.log
M7=$(md5sum < "$BASE" | cut -d' ' -f1)
mtd_unchanged() { [ "$(md5sum < $T/mtd/mtd7 | cut -d' ' -f1)" = $M7 ]; }

echo "=== 1. update: card payload differs from the camera's"
world
run_cu bg
wait_for "[ -f $T/rebooted ]" 900
check "reached the restart" "[ -f $T/rebooted ]"
check "mtd7 = the image saved on the card" "cmp -s $T/mtd/mtd7 $T/sd/ak_setup/build/app.squashfs"
rm -rf $T/new; unsquashfs -q -n -d $T/new $T/mtd/mtd7 > /dev/null
check "image VERSION = card payload VERSION" "cmp -s $T/new/VERSION $T/sd/ak_setup/payload/VERSION"
check "image payload.md5 = card payload MD5SUMS" "cmp -s $T/new/payload.md5 $T/sd/ak_setup/payload/MD5SUMS"
check "payload files in the image" "(cd $T/sd/ak_setup/payload && while read h f; do [ \"\$(md5sum < $T/new/\$f | cut -d' ' -f1)\" = \$h ] || exit 1; done < MD5SUMS)"
same_unit() {
    cd $T/new || return 1
    for f in $(find . -type f | sort); do
        case $f in ./VERSION|./payload.md5|./sbin/*.sh|./bin/ak_rtsp|./bin/webd|./bin/flash_tool) continue ;; esac
        cmp -s $f $T/usr/$f || { echo "    differs: $f"; return 1; }
    done
}
check "every other file = the camera's own /usr" same_unit
check "log: updating ... step ... flashed" "grep -q 'updating' $LOG && grep -q 'step verify' $LOG && grep -q 'flashed' $LOG"
check "no update.failed" "[ ! -e $T/sd/ak_setup/update.failed ]"
stop_all

echo "=== 2. second boot with the card left in: nothing happens"
rm -rf $T/usr; cp -a $T/new $T/usr
n=$(wc -l < $LOG); cp $T/mtd/mtd7 $T/mtd7.after
sleep 100000 & echo $! > $T/wdt.pid
run_cu
check "exits 0 at once" "[ \$(cat $T/cu.rc) = 0 ]"
check "no new log lines" "[ \$(wc -l < $LOG) = $n ]"
check "mtd7 unchanged" "cmp -s $T/mtd/mtd7 $T/mtd7.after"
stop_all

echo "=== 3. damaged card: refused before anything is staged"
world
printf 'X' | dd of=$T/sd/ak_setup/mksquashfs bs=1 seek=5000 conv=notrunc 2>/dev/null
run_cu
check "exit 0 (boot continues)" "[ \$(cat $T/cu.rc) = 0 ]"
check "log: damaged files" "grep -q 'damaged files on the card: mksquashfs' $LOG"
check "update.failed written" "[ -s $T/sd/ak_setup/update.failed ]"
check "mtd7 unchanged" mtd_unchanged

echo "=== 4. the same failed update is not retried every boot"
run_cu
check "skipped, exit 0" "[ \$(cat $T/cu.rc) = 0 ] && grep -q 'skipped: this update failed before' $LOG"
check "mtd7 unchanged" mtd_unchanged
stop_all

echo "=== 5. release whose main.sh lost the card hook: refused at verify"
world
sed -i '/card_update/d' $T/sd/ak_setup/payload/sbin/main.sh
(cd $T/sd/ak_setup/payload && md5sum $(awk '{print $2}' MD5SUMS) > MD5SUMS.new && mv MD5SUMS.new MD5SUMS)
run_cu bg
wait_for "grep -q 'update failed at' $LOG" 900
sleep 1
check "failed at verify, says why" "grep -q 'update failed at verify' $LOG && grep -q 'would lose the card update' $LOG"
check "script ended (boot continues)" "! kill -0 \$(cat $T/cu.pid) 2>/dev/null"
check "mtd7 unchanged" mtd_unchanged
check "no restart" "[ ! -e $T/rebooted ]"
stop_all

echo "=== 6. flash fails 3 times: no restart, stays up"
world
touch $T/flash_fail
run_cu bg
wait_for "grep -q 'FLASH FAILED' $LOG" 900
sleep 3
check "log: FLASH FAILED with recovery hint" "grep -q 'FLASH FAILED' $LOG && grep -q 'original_firmware/mtdblock7.bin' $LOG"
check "still running (never returns to main.sh)" "kill -0 \$(cat $T/cu.pid) 2>/dev/null"
check "no restart" "[ ! -e $T/rebooted ]"
stop_all

echo "=== 7. an old setup card (payload without card_update.sh) left in: never used"
world
rm $T/sd/ak_setup/payload/sbin/card_update.sh
(cd $T/sd/ak_setup/payload && grep -v 'sbin/card_update.sh' MD5SUMS > MD5SUMS.new && mv MD5SUMS.new MD5SUMS)
run_cu
check "exit 0 (boot continues)" "[ \$(cat $T/cu.rc) = 0 ]"
check "log: older than card updates" "grep -q 'older than card updates' $LOG"
check "nothing built" "[ ! -e $T/sd/ak_setup/build/app.squashfs ]"
check "mtd7 unchanged" mtd_unchanged
stop_all

echo "=== $PASS passed, $FAILS failed"
[ $FAILS = 0 ]
