#!/bin/bash
# build_bearssl.sh — BearSSL for webd's HTTPS front (webd tls, src/webd/tls.c).
#
# Builds the pinned BearSSL 0.6 release as two static libraries with zig 0.16.0
# (the same zig as src/webd/Makefile and tools/setup_mode/build_hostapd.sh):
#   build/out/arm/libbearssl.a      arm-linux-musleabi, arm926ej-s (the camera)
#   build/out/x86_64/libbearssl.a   x86_64-linux-musl (webd_host, PC tests)
# Headers: build/src/bearssl-0.6/inc. Run once under WSL, then `make` as usual:
#   bash src/webd/build_bearssl.sh
# The tarball's SHA-256 is the one Void Linux pins for bearssl 0.6
# (srcpkgs/bearssl/template), checked 2026-10-30.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
B="$HERE/build"
DL="$B/dl"
SRC="$B/src"
OUT="$B/out"

VER=0.6
URL="https://bearssl.org/bearssl-$VER.tar.gz"
SHA=6705bba1714961b41a728dfc5debbe348d2966c117649392f8c8139efc83ff14
ZIG_VER=0.16.0
ZIG_URL="https://ziglang.org/download/$ZIG_VER/zig-x86_64-linux-$ZIG_VER.tar.xz"
ZIG_SHA=70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00

fetch() { # url file sha256
    [ -f "$DL/$2" ] || curl -sSfL -o "$DL/$2" "$1"
    echo "$3  $DL/$2" | sha256sum -c --quiet || { echo "checksum mismatch: $2"; exit 1; }
}

mkdir -p "$DL" "$SRC" "$OUT"
fetch "$URL" "bearssl-$VER.tar.gz" "$SHA"
# the setup-mode build may already have the same zig; else fetch it here
ZIG_DIR="$HERE/../../tools/setup_mode/build/zig"
if [ ! -x "$ZIG_DIR/zig" ]; then
    ZIG_DIR="$B/zig"
    fetch "$ZIG_URL" "zig-x86_64-linux-$ZIG_VER.tar.xz" "$ZIG_SHA"
    [ -x "$ZIG_DIR/zig" ] || { mkdir -p "$ZIG_DIR"; tar -xJf "$DL/zig-x86_64-linux-$ZIG_VER.tar.xz" -C "$ZIG_DIR" --strip-components=1; }
fi
ZIG="$ZIG_DIR/zig"
"$ZIG" version | grep -qx "$ZIG_VER" || { echo "need zig $ZIG_VER"; exit 1; }
export ZIG_GLOBAL_CACHE_DIR="$B/zig-cache" ZIG_LOCAL_CACHE_DIR="$B/zig-cache"

rm -rf "$SRC/bearssl-$VER"
tar -xzf "$DL/bearssl-$VER.tar.gz" -C "$SRC"
S="$SRC/bearssl-$VER"

build() { # name, zig target flags...
    local name=$1; shift
    local o="$B/obj/$name"
    rm -rf "$o"; mkdir -p "$o" "$OUT/$name"
    find "$S/src" -name '*.c' | sort | while read -r f; do
        rel=${f#$S/src/}
        "$ZIG" cc "$@" -Os -I"$S/inc" -I"$S/src" -c "$f" -o "$o/${rel//\//_}.o"
    done
    rm -f "$OUT/$name/libbearssl.a"
    "$ZIG" ar rcs "$OUT/$name/libbearssl.a" "$o"/*.o
    echo "$name: $(md5sum < "$OUT/$name/libbearssl.a" | cut -c1-32)  $(stat -c %s "$OUT/$name/libbearssl.a") bytes"
}
build arm -target arm-linux-musleabi -mcpu=arm926ej_s -mfloat-abi=soft
build x86_64 -target x86_64-linux-musl
