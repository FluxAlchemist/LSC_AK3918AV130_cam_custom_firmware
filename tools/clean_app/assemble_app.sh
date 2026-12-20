#!/bin/sh
# assemble_app.sh — lay out the clean APP tree (docs/sd_card_ap_setup.md §3.6)
# from a unit's stock APP tree plus our payload. Packing, padding and checks
# are the caller's job.
#
#   sh assemble_app.sh STOCK PAYLOAD OUT
#     STOCK    stock APP tree: an unpacked dump (build_clean_app.sh, PC) or the
#              camera's own mounted /usr (setup mode, tools/setup_mode/card/setup.sh)
#     PAYLOAD  our files at their APP paths: sbin/main.sh, sbin/sd_update.sh, sbin/card_update.sh,
#              bin/ak_rtsp, bin/flash_tool (copied with symlinks followed, mode 0755), plus
#              VERSION and MD5SUMS (become /usr/VERSION and /usr/payload.md5)
#     OUT      new tree; must not exist yet
#
# One file list for both builds, so an image built on the camera has the same
# contents as one built on the PC from that unit's dump. POSIX sh only: it runs
# under bash on the PC and under ROOTFS busybox ash on the camera (no tr, no
# find -lname there).
S=$1
P=$2
N=$3
[ -d "$S/modules" ] && [ -d "$P" ] && [ -n "$N" ] || { echo "usage: assemble_app.sh STOCK PAYLOAD OUT"; exit 2; }
[ -e "$N" ] && { echo "assemble_app.sh: $N already exists"; exit 2; }

fail() { echo "assemble_app.sh: $*"; exit 1; }

HW_INI=$S/local/_ht_hw_settings.ini
[ -f "$HW_INI" ] || fail "no $HW_INI"
PTZ=$(awk -F'=' '/ptz_support = / {print $2}' "$HW_INI" | sed 's/[^0-9]//g')
NET=$(awk -F'=' '/net_mode = / {print $2}' "$HW_INI" | sed 's/[^0-9]//g')
echo "hw ini: ptz_support=$PTZ net_mode=$NET"

mkdir -p "$N/bin" "$N/sbin" "$N/local" "$N/modules" "$N/share/udhcpc" || fail "mkdir $N"

# busybox applet links (all of them; they cost nothing)
for d in bin sbin; do
    for f in "$S/$d"/* "$S/$d"/.[!.]*; do
        if [ -L "$f" ] && [ "$(readlink "$f")" = ../../bin/busybox ]; then
            cp -a "$f" "$N/$d/" || fail "cp $f"
        fi
    done
done
# stock binaries main.sh / recovery use (all dynamic against ROOTFS uClibc)
for f in wpa_supplicant wpa_cli iwconfig iwlist iwpriv; do
    cp -a "$S/bin/$f" "$N/bin/" || fail "cp bin/$f"
done
# per-unit + helpers
for f in sbin/sensor_driver.sh sbin/tf_mount.sh sbin/tf_umount.sh local/_ht_hw_settings.ini \
         share/udhcpc/default.script; do
    cp -a "$S/$f" "$N/$f" || fail "cp $f"
done
n=0
for f in "$S"/local/isp_*.conf; do
    [ -f "$f" ] || continue
    cp -a "$f" "$N/local/" || fail "cp $f"
    n=$((n + 1))
done
[ $n -gt 0 ] || fail "no local/isp_*.conf"
for ko in "$S"/modules/*.ko; do
    n=${ko##*/}
    case $n in
        ak_npu.ko|ak_tsensor.ko) continue ;;            # never loaded by our main.sh
        ak_motor.ko) [ "$PTZ" = 1 ] || continue ;;
        ak_eth.ko)   [ "${NET:-0}" -gt 0 ] 2>/dev/null || continue ;;
    esac
    cp -a "$ko" "$N/modules/" || fail "cp $ko"
done
# ours
for f in sbin/main.sh sbin/sd_update.sh sbin/card_update.sh bin/ak_rtsp bin/flash_tool; do
    [ -f "$P/$f" ] || fail "payload has no $f"
    cp "$P/$f" "$N/$f" || fail "cp payload $f"
    chmod 0755 "$N/$f"
done
# which payload this image was built from: card_update.sh compares a card's
# payload MD5SUMS with payload.md5 to decide whether to update
for f in VERSION MD5SUMS; do
    [ -f "$P/$f" ] || fail "payload has no $f"
done
cp "$P/VERSION" "$N/VERSION" && cp "$P/MD5SUMS" "$N/payload.md5" || fail "cp payload VERSION/MD5SUMS"
chmod 0644 "$N/VERSION" "$N/payload.md5"
# optional: payloads made before the web interface have no webd
for f in bin/webd; do
    [ -f "$P/$f" ] || continue
    cp "$P/$f" "$N/$f" || fail "cp payload $f"
    chmod 0755 "$N/$f"
done
echo "assembled $N"
