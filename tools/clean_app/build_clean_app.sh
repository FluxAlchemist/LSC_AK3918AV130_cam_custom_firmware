#!/bin/bash
# build_clean_app.sh — build the clean APP image (docs/sd_card_ap_setup.md §3.6)
# from a unit's own stock APP partition plus our files, verify it, pad it.
#
# Run under WSL, in one go (WSL /tmp is wiped between calls):
#   FLASH_TOOL=path bash tools/clean_app/build_clean_app.sh [STOCK_APP] [AK_RTSP] [OUT_DIR] [ROOTFS_DIR]
#     STOCK_APP   stock APP squashfs/dump   (default private/vendor_dump/mtdblock7.bin)
#     AK_RTSP     ak_rtsp binary            (default: bin/ak_rtsp from the flashed 9643725f image)
#     OUT_DIR     output folder             (default private/clean_app_build_YYYYMMDD)
#     ROOTFS_DIR  unpacked stock ROOTFS     (default private/vendor_dump/rootfs_extracted)
#     FLASH_TOOL  flash_tool binary for sd_update.sh (default src/ak_rtsp/flash_tool;
#                 use a copy that has already flashed this camera successfully)
#
# Keeps from the stock APP only the per-unit files (drivers, sensor tuning, GPIO
# map, sensor script) and the bits our main.sh uses; everything else is ours.
# Image parameters match our flashed builds: gzip, 128 KiB blocks, -all-root,
# 0xFF-padded to exactly 5,242,880 bytes. (The stock APP itself is xz; the
# kernel boots both, and gzip is what every image we flashed so far used.)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
STOCK="${1:-$REPO/private/vendor_dump/mtdblock7.bin}"
AKRTSP="${2:-}"
OUT="${3:-$REPO/private/clean_app_build_$(date +%Y%m%d)}"
ROOTFS="${4:-$REPO/private/vendor_dump/rootfs_extracted}"
FLASH_TOOL="${FLASH_TOOL:-$REPO/src/ak_rtsp/flash_tool}"
[ -f "$FLASH_TOOL" ] || { echo "flash_tool not found: $FLASH_TOOL (set FLASH_TOOL=)"; exit 1; }
FLASHED="$REPO/private/fw_build_20261029b/ak_rtsp_firmware_20261029_234315.squashfs"
TARGET=5242880

W=/tmp/cab.$$
rm -rf "$W"; mkdir -p "$W" "$OUT"
trap 'rm -rf "$W"' EXIT
cd "$W"

echo "=== stock APP: $STOCK"
unsquashfs -s "$STOCK" > sb.txt
echo "stock: $(awk '/^Compression/{print $2}' sb.txt), block $(awk '/^Block size/{print $3}' sb.txt)"
COMP=gzip
BS=131072
unsquashfs -q -n -d stock "$STOCK" > /dev/null

if [ -z "$AKRTSP" ]; then
    unsquashfs -q -n -d flashed "$FLASHED" bin/ak_rtsp > /dev/null
    AKRTSP="$W/flashed/bin/ak_rtsp"
fi
echo "ak_rtsp: $AKRTSP $(md5sum < "$AKRTSP" | cut -d' ' -f1)"

HW_INI=stock/local/_ht_hw_settings.ini
PTZ=$(awk -F'=' '/ptz_support = / {print $2}' $HW_INI | tr -d ' \r')
NET=$(awk -F'=' '/net_mode = / {print $2}' $HW_INI | tr -d ' \r')
echo "hw ini: ptz_support=$PTZ net_mode=$NET"

# --- assemble ---
mkdir -p new/bin new/sbin new/local new/modules new/share/udhcpc
# busybox applet links (all of them; they cost nothing)
for d in bin sbin; do
    find stock/$d -maxdepth 1 -type l -lname '../../bin/busybox' -exec cp -a {} new/$d/ \;
done
# stock binaries main.sh / recovery use (all dynamic against ROOTFS uClibc)
for f in wpa_supplicant wpa_cli iwconfig iwlist iwpriv; do cp -a stock/bin/$f new/bin/; done
# per-unit + helpers
cp -a stock/sbin/sensor_driver.sh stock/sbin/tf_mount.sh stock/sbin/tf_umount.sh new/sbin/
cp -a stock/local/_ht_hw_settings.ini new/local/
cp -a stock/local/isp_*.conf new/local/
cp -a stock/share/udhcpc/default.script new/share/udhcpc/
for ko in stock/modules/*.ko; do
    n=$(basename "$ko")
    case $n in
        ak_npu.ko|ak_tsensor.ko) continue ;;            # never loaded by our main.sh
        ak_motor.ko) [ "$PTZ" = 1 ] || continue ;;
        ak_eth.ko)   [ "${NET:-0}" -gt 0 ] || continue ;;
    esac
    cp -a "$ko" new/modules/
done
# ours
tr -d '\r' < "$HERE/main.sh" > new/sbin/main.sh
chmod 0755 new/sbin/main.sh
cp "$AKRTSP" new/bin/ak_rtsp
chmod 0755 new/bin/ak_rtsp
tr -d '\r' < "$HERE/sd_update.sh" > new/sbin/sd_update.sh
chmod 0755 new/sbin/sd_update.sh
cp "$FLASH_TOOL" new/bin/flash_tool
chmod 0755 new/bin/flash_tool
echo "flash_tool: $FLASH_TOOL $(md5sum < "$FLASH_TOOL" | cut -d' ' -f1)"

# --- static checks before packing ---
echo "=== checks"
FAIL=0
sh -n new/sbin/main.sh && echo "main.sh: syntax ok" || { echo "main.sh: SYNTAX ERROR"; FAIL=1; }
sh -n new/sbin/sd_update.sh && echo "sd_update.sh: syntax ok" || { echo "sd_update.sh: SYNTAX ERROR"; FAIL=1; }
# sd_update.sh runs while /usr is being overwritten: every command it runs must
# be a shell builtin, in ROOTFS /bin or /sbin, or one of the applets it links
# into /tmp/ak_update/bin itself.
for c in mkdir ln cat cp mv sync grep sed stat mount umount mknod sleep reboot ls sh; do   # keep in sync with sd_update.sh
    [ -e "$ROOTFS/bin/$c" ] || [ -e "$ROOTFS/sbin/$c" ] || { echo "sd_update.sh: $c not in ROOTFS"; FAIL=1; }
done
# (/usr/modules is only read before flashing starts; /usr/bin and /usr/sbin are off limits.)
grep -v '^\s*#' new/sbin/sd_update.sh | grep -qE '/usr/s?bin' && { echo "sd_update.sh references /usr/bin or /usr/sbin"; FAIL=1; }
# every /usr path main.sh and sensor_driver.sh use (outside comments) must be in
# the new image; motor/eth are only loaded when the hw ini enables them
for p in $(grep -hv '^\s*#' new/sbin/main.sh new/sbin/sensor_driver.sh | grep -oE '/usr/[A-Za-z0-9_./-]+' | sort -u); do
    case $p in
        /usr/modules/ak_motor.ko) [ "$PTZ" = 1 ] || continue ;;
        /usr/modules/ak_eth.ko)   [ "${NET:-0}" -gt 0 ] || continue ;;
    esac
    [ -e "new${p#/usr}" ] || [ -L "new${p#/usr}" ] || { echo "MISSING in image: $p"; FAIL=1; }
done
# commands main.sh runs: ROOTFS /bin,/sbin or image bin/sbin (busybox links;
# -L because ../../bin/busybox only resolves on the camera)
for c in insmod rmmod awk sed cut tail grep cat echo printf sleep xargs hwclock syslogd klogd \
         ifconfig telnetd tcpsvd ftpd udhcpc wpa_supplicant pidof sh; do
    [ -e "$ROOTFS/bin/$c" ] || [ -e "$ROOTFS/sbin/$c" ] || [ -L new/bin/$c ] || [ -L new/sbin/$c ] || [ -e new/bin/$c ] \
        || { echo "MISSING command: $c"; FAIL=1; }
done
# shared libraries of every dynamic ELF must be in ROOTFS /lib
for f in $(find new -type f); do
    if head -c 4 "$f" | grep -q $'\x7fELF'; then
        for lib in $(readelf -d "$f" 2>/dev/null | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
            [ -e "$ROOTFS/lib/$lib" ] || { echo "MISSING lib $lib for ${f#new/}"; FAIL=1; }
        done
    fi
done
[ $FAIL = 0 ] || { echo "checks FAILED"; exit 1; }
echo "checks ok"

# --- pack + round trip ---
mksquashfs new new.sqfs -comp "$COMP" -b "$BS" -noappend -all-root -no-progress -quiet
SIZE=$(stat -c%s new.sqfs)
echo "squashfs size $SIZE of $TARGET"
[ "$SIZE" -le "$TARGET" ] || { echo "image too big"; exit 1; }
unsquashfs -q -n -d rt new.sqfs > /dev/null
diff -r --no-dereference new rt > /dev/null && echo "round trip: identical" || { echo "round trip DIFFERS"; exit 1; }

# per-unit and stock-copied files byte-identical to the stock dump
BAD=0
for f in $(cd rt && find . -type f | sort); do
    case $f in ./sbin/main.sh|./sbin/sd_update.sh|./bin/ak_rtsp|./bin/flash_tool) continue ;; esac
    cmp -s "rt/$f" "stock/$f" || { echo "DIFFERS from stock: $f"; BAD=1; }
done
[ $BAD = 0 ] && echo "all stock-derived files byte-identical to the dump"
[ $BAD = 0 ] || exit 1
cmp -s rt/bin/ak_rtsp "$AKRTSP" && echo "bin/ak_rtsp = input binary"

# --- pad + outputs ---
TS=$(date +%Y%m%d_%H%M%S)
IMG="ak_rtsp_clean_${TS}.squashfs"
cp new.sqfs "$IMG"
head -c $((TARGET - SIZE)) /dev/zero | tr '\0' '\377' >> "$IMG"
[ "$(stat -c%s "$IMG")" = "$TARGET" ] || { echo "pad failed"; exit 1; }
MD5=$(md5sum < "$IMG" | cut -d' ' -f1)
SHA=$(sha256sum < "$IMG" | cut -d' ' -f1)

M="${IMG%.squashfs}.manifest.txt"
{
    echo "image   $IMG"
    echo "md5     $MD5"
    echo "sha256  $SHA"
    echo "size    $TARGET (squashfs $SIZE + 0xFF pad), $COMP, block $BS, -all-root"
    echo "stock   $STOCK md5 $(md5sum < "$STOCK" | cut -d' ' -f1)"
    echo "ak_rtsp md5 $(md5sum < "$AKRTSP" | cut -d' ' -f1)"
    echo "main.sh md5 $(md5sum < new/sbin/main.sh | cut -d' ' -f1)"
    echo "hw ini  ptz_support=$PTZ net_mode=$NET"
    echo
    echo "== kept (bytes, uncompressed): $(du -sb new | cut -f1)"
    (cd new && du -sb bin sbin local modules share)
    echo
    echo "== dropped from stock (bytes): $(( $(du -sb stock | cut -f1) - $(du -sb new | cut -f1) + $(stat -c%s new/bin/ak_rtsp) + $(stat -c%s new/sbin/main.sh) ))"
    (cd stock && find . \( -type f -o -type l \) | sort) > stock_list.txt
    (cd new && find . \( -type f -o -type l \) | sort) > new_list.txt
    comm -23 stock_list.txt new_list.txt | while read -r f; do
        if [ -L "stock/$f" ]; then echo "  $f -> $(readlink "stock/$f")"; else echo "  $f $(stat -c%s "stock/$f")"; fi
    done
    echo
    echo "== listing (unsquashfs -lls)"
    unsquashfs -lls new.sqfs | sed 1,3d
    echo
    echo "== md5 of every file"
    (cd rt && find . -type f | sort | xargs md5sum)
} > "$M"

cp "$IMG" "$M" "$OUT/"
echo "=== output: $OUT/$IMG"
echo "md5 $MD5  size $(stat -c%s "$IMG")"
head -c 4 "$IMG" | od -An -c
