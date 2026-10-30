#!/bin/bash
# build_setup_tools.sh — static mksquashfs and setupd for the SD-card setup mode
# (docs/sd_card_ap_setup.md §3). Same target and zig as build_hostapd.sh
# (arm-linux-musleabi, arm926ej-s, fully static).
#
# Run under WSL, after build_hostapd.sh (it reuses that script's zig download):
#   bash tools/setup_mode/build_setup_tools.sh
# Output: tools/setup_mode/build/out/{mksquashfs,setupd} (+ .md5)
#
# mksquashfs: squashfs-tools 4.6.1 + zlib 1.3.1, gzip only (no xz/lzo/lz4/zstd, no
# xattrs). The camera has 45 MB of RAM and stock mksquashfs refuses to run below
# 64 MB (SQUASHFS_LOWMEM), so that limit is lowered to 16 MB; setup.sh then passes
# -mem 8M. The image it builds only holds ~8 MB of files, so the caches never fill.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
B="$HERE/build"
DL="$B/dl"
SRC="$B/src"
OUT="$B/out"

SQFS_VER=4.6.1
SQFS_URL="https://github.com/plougher/squashfs-tools/archive/refs/tags/$SQFS_VER.tar.gz"
SQFS_SHA=9c4974e07c61547dae14af4ed1f358b7d04618ae194e54d6be72ee126f0d2f53
ZLIB_VER=1.3.1
ZLIB_URL="https://zlib.net/fossils/zlib-$ZLIB_VER.tar.gz"
ZLIB_SHA=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23

fetch() { # url file sha256
    [ -f "$DL/$2" ] || curl -sSfL -o "$DL/$2" "$1"
    echo "$3  $DL/$2" | sha256sum -c --quiet || { echo "checksum mismatch: $2"; exit 1; }
}

ZIG="$B/zig/zig"
[ -x "$ZIG" ] || { echo "no $ZIG: run build_hostapd.sh first"; exit 1; }
export ZIG_GLOBAL_CACHE_DIR="$B/zig-cache" ZIG_LOCAL_CACHE_DIR="$B/zig-cache"
TARGET="-target arm-linux-musleabi -mcpu=arm926ej_s"
CC="$ZIG cc $TARGET"

mkdir -p "$DL" "$SRC" "$OUT"
fetch "$SQFS_URL" "squashfs-tools-$SQFS_VER.tar.gz" "$SQFS_SHA"
fetch "$ZLIB_URL" "zlib-$ZLIB_VER.tar.gz" "$ZLIB_SHA"
rm -rf "$SRC/squashfs-tools-$SQFS_VER" "$SRC/zlib-$ZLIB_VER" "$SRC/setupd"
tar -xzf "$DL/squashfs-tools-$SQFS_VER.tar.gz" -C "$SRC"
tar -xzf "$DL/zlib-$ZLIB_VER.tar.gz" -C "$SRC"

# --- __sync_* stubs (ARMv5 has no ldrex/strex; see arm_atomics_kuser.c) ---
ATOM="$B/arm_atomics_kuser.o"
$CC -Os -Wall -c "$HERE/arm_atomics_kuser.c" -o "$ATOM"

# --- zlib (static) ---
Z="$SRC/zlib-$ZLIB_VER"
mkdir -p "$Z/build"
for f in adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr \
         gzclose gzlib gzread gzwrite; do
    $CC -O2 -D_LARGEFILE64_SOURCE=1 -DHAVE_HIDDEN -I"$Z" -c "$Z/$f.c" -o "$Z/build/$f.o"
done
rm -f "$Z/build/libz.a"
"$ZIG" ar rcs "$Z/build/libz.a" "$Z"/build/*.o

# --- mksquashfs (static, gzip only, low-memory floor lowered) ---
S="$SRC/squashfs-tools-$SQFS_VER/squashfs-tools"
grep -q '^#define SQUASHFS_LOWMEM 64$' "$S/mksquashfs.h" || { echo "SQUASHFS_LOWMEM line not found"; exit 1; }
sed -i 's/^#define SQUASHFS_LOWMEM 64$/#define SQUASHFS_LOWMEM 16/' "$S/mksquashfs.h"
make -C "$S" -j"$(nproc)" CC="$CC" \
    GZIP_SUPPORT=1 XZ_SUPPORT=0 LZO_SUPPORT=0 LZ4_SUPPORT=0 ZSTD_SUPPORT=0 LZMA_XZ_SUPPORT=0 \
    XATTR_SUPPORT=0 XATTR_DEFAULT=0 \
    EXTRA_CFLAGS="-I$Z -D_GNU_SOURCE" EXTRA_LDFLAGS="-L$Z/build -static -s $ATOM" mksquashfs
cp "$S/mksquashfs" "$OUT/mksquashfs"

# --- setupd ---
D="$SRC/setupd"
mkdir -p "$D"
(cd "$HERE/setupd" && xxd -i page.html) > "$D/page.h"
AKR="$HERE/../../src/ak_rtsp"   # md5.c: the same MD5 ak_rtsp checks the stream login with
$CC -std=gnu99 -Os -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I"$D" -I"$AKR" \
    -o "$OUT/setupd" "$HERE/setupd/setupd.c" "$AKR/md5.c" "$ATOM" -lm -static -s

for p in mksquashfs setupd; do
    (cd "$OUT" && md5sum "$p" > "$p.md5")
done
ls -l "$OUT/mksquashfs" "$OUT/setupd"
cat "$OUT/mksquashfs.md5" "$OUT/setupd.md5"
