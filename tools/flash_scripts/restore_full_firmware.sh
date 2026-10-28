#!/bin/sh
# restore_full_firmware.sh — restore ALL partitions to the original stock dump
# (full recovery: UBOOT/ENV/ENVBK/DTB/KERNEL/ROOTFS/CONFIG/APP, not just APP)
# Expects: /mnt/original_firmware/mtdblock0.bin .. mtdblock7.bin, /mnt/flash_tool
#
# Writes partition-by-partition with flash_tool (raw /dev/mtdN char device,
# per-4KB-block read-back + retry), since each mtdblockN.bin is exactly what
# was originally dumped and matches its partition 1:1.
#
# Run from a UART `init=/bin/sh` shell WITHOUT mounting /etc/config:
# sh /mnt/restore_full_firmware.sh
# This is not about DMA contention (flash_tool handles that) but about mounts:
# in a normal boot CONFIG is a live jffs2 mount at /etc/config and can write
# itself back over the restored data. To restore only APP, use restore.sh,
# which is fine over Telnet.

SRC=/mnt/original_firmware
TOOL=/mnt/flash_tool

# index:expected_size:name — char device is /dev/mtdN, major 90, minor 2*N (RW)
PARTS="
0:204800:UBOOT
1:4096:ENV
2:4096:ENVBK
3:65536:DTB
4:1572864:KERNEL
5:1032192:ROOTFS
6:262144:CONFIG
7:5242880:APP
"

# `wc` is not symlinked in this device's rootfs busybox (only present via
# the APP partition's own coreutils) — using it here would silently break
# this exact size check in precisely the scenario this script exists for
# (APP already down, recovering via a bare init=/bin/sh shell). `stat` IS
# a rootfs busybox symlink, and the case pattern below makes a stat
# failure a hard abort instead of quietly comparing against an empty string.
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

if grep -q " /etc/config " /proc/mounts 2>/dev/null; then
    echo "ERROR: /etc/config is mounted (normal boot?). Run this from a UART init=/bin/sh"
    echo "shell without mounting CONFIG, or use restore.sh to restore only APP."
    exit 1
fi

echo "Checking all partition images before touching anything..."
for P in $PARTS; do
    IDX=$(echo $P | cut -d: -f1)
    EXPECT=$(echo $P | cut -d: -f2)
    NAME=$(echo $P | cut -d: -f3)
    IMG="$SRC/mtdblock${IDX}.bin"
    DEV="/dev/mtd${IDX}"
    if [ ! -f "$IMG" ]; then
        echo "ERROR: $IMG not found — aborting, nothing has been written"
        exit 1
    fi
    SIZE=$(get_size "$IMG")
    if [ "$SIZE" -ne "$EXPECT" ]; then
        echo "ERROR: $IMG is $SIZE bytes, expected $EXPECT ($NAME) — aborting, nothing has been written"
        exit 1
    fi
    if [ ! -c "$DEV" ]; then
        mknod "$DEV" c 90 $((IDX * 2)) || { echo "ERROR: failed to create device node $DEV"; exit 1; }
    fi
    echo "  OK: $NAME -> $DEV ($SIZE bytes)"
done

echo ""
echo "This will overwrite EVERY partition (UBOOT/ENV/ENVBK/DTB/KERNEL/ROOTFS/CONFIG/APP)"
echo "with the original stock dump, undoing ALL changes made by this project."
printf "Type YES to continue: "
read CONFIRM
if [ "$CONFIRM" != "YES" ]; then
    echo "Aborted."
    exit 1
fi

for P in $PARTS; do
    IDX=$(echo $P | cut -d: -f1)
    NAME=$(echo $P | cut -d: -f3)
    echo "Flashing $NAME -> /dev/mtd${IDX} ..."
    "$TOOL" "$SRC/mtdblock${IDX}.bin" "/dev/mtd${IDX}" || {
        echo "ERROR: flash_tool failed on $NAME — DO NOT power cycle; re-run this script."
        exit 1
    }
done

echo "Done. All partitions restored to stock. Disconnect and reconnect USB-C power to power cycle."
