#!/bin/bash
# build_hostapd.sh — reproducible static hostapd for the SD-card setup mode
# (docs/sd_card_ap_setup.md). The stock firmware ships no hostapd and its
# wpa_supplicant has no AP mode, so the card has to bring its own.
#
# Builds hostapd 2.11 + OpenWrt libnl-tiny with zig 0.16.0 for the same target as
# ak_rtsp (arm-linux-musleabi, arm926ej-s, fully static). Minimal feature set:
# nl80211 driver, WPA2-PSK, control interface, internal crypto. No RADIUS, EAP or WPS.
#
# Run under WSL (Linux zig is downloaded and checksum-checked here):
#   bash tools/setup_mode/build_hostapd.sh
# Output: tools/setup_mode/build/out/{hostapd,hostapd_cli} (+ .md5)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
B="$HERE/build"
DL="$B/dl"
SRC="$B/src"
OUT="$B/out"

HOSTAPD_VER=2.11
HOSTAPD_URL="https://w1.fi/releases/hostapd-$HOSTAPD_VER.tar.gz"
HOSTAPD_SHA=2b3facb632fd4f65e32f4bf82a76b4b72c501f995a4f62e330219fe7aed1747a
LIBNL_REV=40493a655d8caa2ccf5206dde1e733abe2920432
LIBNL_URL="https://github.com/openwrt/libnl-tiny/archive/$LIBNL_REV.tar.gz"
LIBNL_SHA=a3f0456006b72352f0ccc9a653eb2428a03bc3ff3c6987a858b0c060ac19b181
ZIG_VER=0.16.0
ZIG_URL="https://ziglang.org/download/$ZIG_VER/zig-x86_64-linux-$ZIG_VER.tar.xz"
ZIG_SHA=70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00

fetch() { # url file sha256
    [ -f "$DL/$2" ] || curl -sSfL -o "$DL/$2" "$1"
    echo "$3  $DL/$2" | sha256sum -c --quiet || { echo "checksum mismatch: $2"; exit 1; }
}

mkdir -p "$DL" "$SRC" "$OUT"
fetch "$HOSTAPD_URL" "hostapd-$HOSTAPD_VER.tar.gz" "$HOSTAPD_SHA"
fetch "$LIBNL_URL" "libnl-tiny-${LIBNL_REV:0:8}.tar.gz" "$LIBNL_SHA"
fetch "$ZIG_URL" "zig-x86_64-linux-$ZIG_VER.tar.xz" "$ZIG_SHA"

# Fresh source trees every run, so the result only depends on the pinned inputs.
rm -rf "$SRC"/*
tar -xzf "$DL/hostapd-$HOSTAPD_VER.tar.gz" -C "$SRC"
tar -xzf "$DL/libnl-tiny-${LIBNL_REV:0:8}.tar.gz" -C "$SRC"
[ -x "$B/zig/zig" ] || { mkdir -p "$B/zig"; tar -xJf "$DL/zig-x86_64-linux-$ZIG_VER.tar.xz" -C "$B/zig" --strip-components=1; }

ZIG="$B/zig/zig"
export ZIG_GLOBAL_CACHE_DIR="$B/zig-cache" ZIG_LOCAL_CACHE_DIR="$B/zig-cache"
TARGET="-target arm-linux-musleabi -mcpu=arm926ej_s"
CC="$ZIG cc $TARGET"

# --- libnl-tiny (static) ---
NL="$SRC/libnl-tiny-$LIBNL_REV"
mkdir -p "$NL/build"
for f in attr cache cache_mngt error genl genl_ctrl genl_family genl_mngt handlers msg nl object socket unl; do
    $CC -Os -Wall -Wno-unused-parameter -D_GNU_SOURCE -I"$NL/include" -c "$NL/$f.c" -o "$NL/build/$f.o"
done
rm -f "$NL/build/libnl-tiny.a"
"$ZIG" ar rcs "$NL/build/libnl-tiny.a" "$NL"/build/*.o

# --- __sync_* stubs (ARMv5 has no ldrex/strex; see arm_atomics_kuser.c) ---
ATOM="$B/arm_atomics_kuser.o"
$CC -Os -Wall -c "$HERE/arm_atomics_kuser.c" -o "$ATOM"

# --- hostapd ---
H="$SRC/hostapd-$HOSTAPD_VER/hostapd"
cat > "$H/.config" <<EOF
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL_TINY=y
CONFIG_TLS=internal
CONFIG_INTERNAL_LIBTOMMATH=y
CONFIG_NO_RADIUS=y
CONFIG_NO_ACCOUNTING=y
CONFIG_NO_VLAN=y
CONFIG_IEEE80211N=y
CONFIG_CTRL_IFACE=y
CFLAGS += -I$NL/include
LDFLAGS += -L$NL/build -static -s
LIBS += $ATOM
LIBS_c += $ATOM
EOF
# CFLAGS via the environment: on the command line it would override the
# Makefile's own "CFLAGS += -I../src ..." lines.
# _GNU_SOURCE: musl only defines struct ucred (used by libnl-tiny headers) with it.
CFLAGS="-Os -Wall -MMD -D_GNU_SOURCE" make -C "$H" -j"$(nproc)" CC="$CC" hostapd hostapd_cli

for p in hostapd hostapd_cli; do
    cp "$H/$p" "$OUT/$p"   # already stripped (-s); zig objcopy can't strip this ELF
    (cd "$OUT" && md5sum "$p" > "$p.md5")
done
file "$OUT/hostapd" 2>/dev/null || true
cat "$OUT"/*.md5
