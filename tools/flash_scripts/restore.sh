#!/bin/sh
# restore.sh — restore ONLY the stock APP partition
# (leaves UBOOT/KERNEL/ROOTFS/CONFIG alone)
# Expects: /mnt/original_firmware/mtdblock7.bin, /mnt/flash_tool
#
# Uses the same flash_tool as install_with_flash_tool.sh: it writes through the
# raw /dev/mtd7 char device (not page-cached) and reads back + retries every 4KB
# erase-block, so it is safe live over Telnet as well as from a UART shell.
#
# Run: sh /mnt/restore.sh

IMG=/mnt/original_firmware/mtdblock7.bin
DEV=/dev/mtd7
TOOL=/mnt/flash_tool
EXPECTSIZE=5242880

# `wc` is not symlinked in this device's rootfs busybox (only present via
# the APP partition's own coreutils) — using it here silently broke this
# exact size check the one time it mattered (APP already down, recovering
# via a bare init=/bin/sh shell). `stat` IS a rootfs busybox symlink, and
# the case pattern below makes a stat failure a hard abort instead of
# quietly comparing against an empty string.
get_size() {
    S=$(stat -c%s "$1" 2>/dev/null)
    case "$S" in
        ''|*[!0-9]*) echo "ERROR: could not determine size of $1" >&2; exit 1 ;;
    esac
    echo "$S"
}

if [ ! -f "$TOOL" ]; then
    echo "ERROR: Flash tool $TOOL not found. Please compile it and copy to SD card root."
    exit 1
fi

if [ ! -f "$IMG" ]; then
    echo "ERROR: $IMG not found"
    exit 1
fi

SIZE=$(get_size "$IMG")
echo "Image: $IMG ($SIZE bytes)"
if [ "$SIZE" -ne "$EXPECTSIZE" ]; then
    echo "ERROR: expected exactly $EXPECTSIZE bytes, got $SIZE — refusing to flash"
    exit 1
fi

# Ensure device node exists (major 90, minor 14 for partition 7 RW)
if [ ! -c "$DEV" ]; then
    echo "Device node $DEV not found, creating it..."
    mknod "$DEV" c 90 14 || { echo "ERROR: failed to create device node $DEV"; exit 1; }
fi

echo "About to overwrite $DEV (APP partition) with the ORIGINAL stock dump."
printf "Type YES to continue: "
read CONFIRM
if [ "$CONFIRM" != "YES" ]; then
    echo "Aborted."
    exit 1
fi

"$TOOL" "$IMG" "$DEV"
RET=$?

if [ $RET -eq 0 ]; then
    echo "Done. Disconnect and reconnect USB-C power to power cycle and return to stock behavior."
else
    echo "ERROR: Flashing/Verification failed with code $RET!"
    echo "DO NOT power cycle yet — re-run this script before power cycling."
    exit $RET
fi
