# webd — the camera's web interface. Same toolchain as src/ak_rtsp (zig cc,
# runs natively on Windows). page.html is built into the binary (.incbin in
# webd.c, so make must run from this directory). HTTPS (tls.c) links BearSSL:
# run `bash build_bearssl.sh` under WSL once first (build/out/*/libbearssl.a).
CC      = zig cc -target arm-linux-musleabi -mcpu=arm926ej_s
# zig's compile cache doesn't see the .incbin'd page: its hash as a define makes
# every page change recompile webd.c (and is the page's ETag).
PAGE_HASH := $(shell pwsh -NoProfile -NonInteractive -Command "(Get-FileHash page.html -Algorithm MD5).Hash.ToLower()")
BEARSSL = build/src/bearssl-0.6/inc
CFLAGS  = -std=gnu99 -mfloat-abi=soft -Os -Wall -Wextra -Wno-unused-parameter -I../ak_rtsp -I$(BEARSSL) -DPAGE_HASH=\"$(PAGE_HASH)\"
SRCS    = webd.c live.c tls.c ../ak_rtsp/md5.c
ASM     = ../ak_rtsp/arm_atomics.S   # ARMv5: musl's __sync_* helpers

.PHONY: all clean test-host
all: webd

webd: $(SRCS) $(ASM) page.html live.h tls.h build/out/arm/libbearssl.a
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(ASM) build/out/arm/libbearssl.a -static -s

# test-host — x86_64 Linux build for tools/webd_test.py (runs in WSL)
test-host: webd_host
webd_host: $(SRCS) page.html live.h tls.h build/out/x86_64/libbearssl.a
	zig cc -target x86_64-linux-musl -std=gnu99 -O2 -Wall -Wextra -Wno-unused-parameter -I../ak_rtsp -I$(BEARSSL) \
	      -DPAGE_HASH=\"$(PAGE_HASH)\" -o $@ $(SRCS) build/out/x86_64/libbearssl.a -static

clean:
	-pwsh -NoProfile -NonInteractive -Command "Remove-Item -Force -ErrorAction SilentlyContinue 'webd','webd_host'; exit 0"
