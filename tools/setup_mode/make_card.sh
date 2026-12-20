#!/bin/bash
# make_card.sh — lay out the setup card (docs/sd_card_ap_setup.md §3.1) in a folder,
# ready to copy onto a FAT32 card as-is.
#
# Run under WSL after build_hostapd.sh and build_setup_tools.sh:
#   FLASH_TOOL=path bash tools/setup_mode/make_card.sh AK_RTSP OUT_DIR
#     AK_RTSP     the ak_rtsp binary to install
#     OUT_DIR     card folder to create (must not exist)
#     WEBD        web interface binary (default src/webd/webd if built; WEBD=none = without)
#     FLASH_TOOL  flash_tool binary (default src/ak_rtsp/flash_tool; use a copy that
#                 has already flashed this camera successfully)
#
# Card layout:
#   _ht_ap_mode.conf      AP name/password (the flag the stock hook looks for)
#   hostapd               entry script the stock hook runs
#   ak_setup/             setupd hostapd_real mksquashfs setup.sh assemble_app.sh
#                         udhcpd.conf MD5SUMS
#   ak_setup/payload/     our side of the clean APP: VERSION bin/ak_rtsp bin/flash_tool
#                         sbin/main.sh sbin/sd_update.sh sbin/card_update.sh + MD5SUMS
# The camera adds original_firmware/ (backup), ak_setup/setup.log and
# ak_setup/build/app.squashfs. No .bin file in the card root, ever: stock
# firmware auto-flashes those on every boot.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
AKRTSP="${1:?usage: FLASH_TOOL=path make_card.sh AK_RTSP OUT_DIR}"
OUT="${2:?usage: FLASH_TOOL=path make_card.sh AK_RTSP OUT_DIR}"
FLASH_TOOL="${FLASH_TOOL:-$REPO/src/ak_rtsp/flash_tool}"
WEBD="${WEBD:-$REPO/src/webd/webd}"
[ "$WEBD" = none ] || [ -f "$WEBD" ] || { echo "missing: $WEBD (build src/webd, or WEBD=none)"; exit 1; }
B="$HERE/build/out"
for f in "$AKRTSP" "$FLASH_TOOL" "$B/hostapd" "$B/mksquashfs" "$B/setupd"; do
    [ -f "$f" ] || { echo "missing: $f"; exit 1; }
done
[ -e "$OUT" ] && { echo "$OUT already exists"; exit 1; }

A="$OUT/ak_setup"
P="$A/payload"
mkdir -p "$P/bin" "$P/sbin"
lf() { tr -d '\r' < "$1" > "$2"; }

lf "$HERE/card/_ht_ap_mode.conf" "$OUT/_ht_ap_mode.conf"
lf "$HERE/card/hostapd" "$OUT/hostapd"
lf "$HERE/card/setup.sh" "$A/setup.sh"
lf "$HERE/card/udhcpd.conf" "$A/udhcpd.conf"
lf "$REPO/tools/clean_app/assemble_app.sh" "$A/assemble_app.sh"
cp "$B/setupd" "$B/mksquashfs" "$A/"
cp "$B/hostapd" "$A/hostapd_real"
(cd "$A" && md5sum setupd hostapd_real mksquashfs setup.sh assemble_app.sh udhcpd.conf > MD5SUMS)

lf "$REPO/tools/clean_app/main.sh" "$P/sbin/main.sh"
lf "$REPO/tools/clean_app/sd_update.sh" "$P/sbin/sd_update.sh"
lf "$REPO/tools/clean_app/card_update.sh" "$P/sbin/card_update.sh"
cp "$AKRTSP" "$P/bin/ak_rtsp"
cp "$FLASH_TOOL" "$P/bin/flash_tool"
# VERSION = repo VERSION + commit (+ -dirty): shown to the user; the update decision
# itself compares the whole payload MD5SUMS (card_update.sh)
bash "$REPO/tools/clean_app/payload_version.sh" > "$P/VERSION"
PFILES="VERSION bin/ak_rtsp bin/flash_tool sbin/main.sh sbin/sd_update.sh sbin/card_update.sh"
if [ "$WEBD" != none ]; then cp "$WEBD" "$P/bin/webd"; PFILES="$PFILES bin/webd"; fi
(cd "$P" && md5sum $PFILES > MD5SUMS)

# --- checks ---
FAIL=0
for s in "$OUT/hostapd" "$A/setup.sh" "$A/assemble_app.sh" "$P/sbin/main.sh" "$P/sbin/sd_update.sh" "$P/sbin/card_update.sh"; do
    sh -n "$s" && busybox sh -n "$s" || { echo "SYNTAX ERROR: $s"; FAIL=1; }
    head -c 10 "$s" | grep -q '^#!/bin/sh' || { echo "no #!/bin/sh: $s"; FAIL=1; }
done
grep -rl $'\r' "$OUT" --include='*.sh' --include='*.conf' --include=hostapd --include=MD5SUMS && { echo "CR found"; FAIL=1; }
[ "$(stat -c%s "$OUT/_ht_ap_mode.conf")" -lt 1024 ] || { echo "_ht_ap_mode.conf must stay under 1 KB"; FAIL=1; }
ls "$OUT"/*.bin 2>/dev/null && { echo ".bin in the card root"; FAIL=1; }
for f in "$A/setupd" "$A/hostapd_real" "$A/mksquashfs" "$P"/bin/*; do
    head -c 20 "$f" | od -An -tx1 | grep -q '7f 45 4c 46 01 01 01' || { echo "not a 32-bit LE ELF: $f"; FAIL=1; }
    readelf -l "$f" 2>/dev/null | grep -q INTERP && { echo "not static: $f"; FAIL=1; }
done
[ $FAIL = 0 ] || { echo "card checks FAILED"; exit 1; }

echo "=== card in $OUT"
(cd "$OUT" && find . -type f | sort | xargs ls -l | awk '{printf "%9d  %s\n", $5, $9}')
echo "--- ak_setup/MD5SUMS"; cat "$A/MD5SUMS"
echo "--- ak_setup/payload/MD5SUMS"; cat "$P/MD5SUMS"
echo "Edit _ht_ap_mode.conf (wpa_passphrase) before use."
