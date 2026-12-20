#!/bin/bash
# test_setupd_local.sh — run the whole setup flow on the PC, no camera involved.
#
# The real ARM setupd and mksquashfs run under qemu-arm (-cpu arm926, so ARMv6+
# instructions would trap); setup.sh runs in the host shell. The "camera" is the
# stock dump: private/vendor_dump/mtdblock*.bin as the MTD devices, its APP
# unpacked as /usr, its CONFIG shadow as /etc/config. flash_tool and reboot are
# fakes (the real flash_tool is proven on hardware and needs a real MTD).
#
# Needs root for loop mounts:  wsl -u root bash tools/setup_mode/test_setupd_local.sh CARD_DIR
#   CARD_DIR  a card made by make_card.sh
# setup.sh runs under busybox ash like on the camera (AKS_SH=/bin/sh for dash).
# qemu-arm-static is taken from tools/setup_mode/build/qemu (apt-get download
# qemu-user-static && dpkg -x, no install needed) or $QEMU.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
CARD="${1:?usage: test_setupd_local.sh CARD_DIR}"
QEMU="${QEMU:-$HERE/build/qemu/x/usr/bin/qemu-arm-static}"
DUMP="$REPO/private/vendor_dump"
T=/tmp/akst
PORT=8080
PASS=0; FAILS=0
ok()   { echo "  ok   $*"; PASS=$((PASS + 1)); }
bad()  { echo "  FAIL $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

[ "$(id -u)" = 0 ] || { echo "run as root (wsl -u root)"; exit 1; }
# Every destructive command setup.sh runs must be a fake here (flash_tool, reboot) or
# point at $T: refuse to run against a card whose setup.sh can't take the fakes.
grep -q 'REBOOT=${AKS_REBOOT:-reboot}' "$CARD/ak_setup/setup.sh" || { echo "card's setup.sh has no AKS_REBOOT"; exit 1; }
[ -x "$QEMU" ] || { echo "no qemu-arm-static at $QEMU"; exit 1; }

setup_world() # fresh fake camera + card
{
    pkill -f "$T/aks/setupd.arm" 2>/dev/null; pkill -9 -f "$T/aks/setup.sh" 2>/dev/null; sleep 0.3
    umount $T/aks/new 2>/dev/null
    rm -rf $T; mkdir -p $T/mtd $T/etc $T/aks/bin $T/led
    for i in 0 1 2 3 4 5 6 7; do cp $DUMP/mtdblock$i.bin $T/mtd/mtd$i; done
    cat > $T/proc_mtd <<'EOF'
dev:    size   erasesize  name
mtd0: 00032000 00001000 "UBOOT"
mtd1: 00001000 00001000 "ENV"
mtd2: 00001000 00001000 "ENVBK"
mtd3: 00010000 00001000 "DTB"
mtd4: 00180000 00001000 "KERNEL"
mtd5: 000fc000 00001000 "ROOTFS"
mtd6: 00040000 00001000 "CONFIG"
mtd7: 00500000 00001000 "APP"
EOF
    unsquashfs -q -n -d $T/usr $DUMP/mtdblock7.bin > /dev/null
    cp $DUMP/config_extracted/shadow $T/etc/shadow
    # like this camera's CONFIG: root's hash inline in passwd (login then ignores shadow)
    sed 's|^root:x:|root:$1$inline00$OLDADMINHASHxxxxxxxxx.:|' $DUMP/config_extracted/passwd > $T/etc/passwd
    cp -r "$CARD" $T/sd
    sed -i 's/^wpa_passphrase=.*/wpa_passphrase=testpass123/' $T/sd/_ht_ap_mode.conf
    # what the entry script does: tools to RAM
    cp $T/sd/ak_setup/setup.sh $T/sd/ak_setup/assemble_app.sh $T/aks/
    cp $T/sd/ak_setup/setupd $T/aks/setupd.arm
    cp $T/sd/ak_setup/mksquashfs $T/aks/mksquashfs.arm
    printf '#!/bin/sh\nexec %s -cpu arm926 %s "$@"\n' "$QEMU" $T/aks/setupd.arm > $T/aks/setupd
    printf '#!/bin/sh\nexec %s -cpu arm926 %s "$@"\n' "$QEMU" $T/aks/mksquashfs.arm > $T/aks/mksquashfs
    # fake flash_tool: real output format, writes the file over the "mtd"; FLASH_FAIL=1 fails
    cat > $T/aks/flash_tool.fake <<'EOF'
#!/bin/sh
[ -f /tmp/akst/flash_fail ] && { printf '\rWriting: [>   ]   3%% (1/9)\nError: Write to MTD device failed (fake)\n' >&2; head -c 300000 "$1" > "$2"; exit 1; }
for p in 0 25 50 75 100; do printf '\rErasing: [====] %3d%% (%d/100)' $p $p; done
printf '\nErase completed successfully.\nWriting + verifying input file to MTD device (chunk=4096 bytes, retry=5)...\n'
for p in 0 20 40 60 80 100; do printf '\rWriting: [====] %3d%% (%d/100)' $p $p; sleep 0.1; done
cp "$1" "$2"
printf '\nWrite + per-chunk verification completed successfully.\nFAULT SUMMARY: 0/1280 chunks needed at least one retry\n'
EOF
    # fake reboot: freeze setup.sh the way a real reboot ends it (setupd stays "rebooting")
    printf '#!/bin/sh\necho "fake reboot $*"; touch /tmp/akst/rebooted; kill -STOP $PPID\n' > $T/aks/bin/reboot
    chmod 0755 $T/aks/setupd $T/aks/mksquashfs $T/aks/flash_tool.fake $T/aks/bin/reboot
    sleep 100000 & echo $! > $T/aks/wdt.pid        # stands in for the feeder
    for f in brightness trigger delay_on delay_off; do : > $T/led/$f; done
}

start_setupd() # [extra env]
{
    env AKS_DIR=$T/aks AKS_SD=$T/sd AKS_ETC=$T/etc AKS_IP=127.0.0.1 AKS_HTTP_PORT=$PORT AKS_DNS_PORT=5353 \
        AKS_LED=$T/led AKS_SWEEP=0 AKS_USR=$T/usr AKS_MTD=$T/mtd/mtd AKS_PROC_MTD=$T/proc_mtd \
        AKS_BUSYBOX=/bin/busybox AKS_FLASH_TOOL=$T/aks/flash_tool.fake AKS_REBOOT=$T/aks/bin/reboot AKS_PCM=$T/pcm.raw AKS_SH=${AKS_SH:-/bin/busybox} "$@" \
        "$QEMU" -cpu arm926 $T/aks/setupd.arm serve > $T/setupd.out 2>&1 &
    for i in $(seq 50); do curl -s -o /dev/null http://127.0.0.1:$PORT/api/status && break; sleep 0.2; done
}

api() { python3 - "$@" <<'EOF'
import json, sys, time, urllib.request, urllib.parse
base = "http://127.0.0.1:8080"
def status():
    return json.load(urllib.request.urlopen(base + "/api/status", timeout=5))
def post(a, d=None):
    try:
        r = urllib.request.urlopen(urllib.request.Request(base + "/api/" + a, data=urllib.parse.urlencode(d or {}).encode()), timeout=5)
        return json.load(r)
    except urllib.error.HTTPError as e:
        return json.load(e)
cmd = sys.argv[1]
if cmd == "wait":        # until not busy; print phase
    end = time.time() + float(sys.argv[2])
    seen = set()
    while time.time() < end:
        s = status()
        for st in s["steps"]:
            if st["state"] == "running" and st["pct"] not in (0, 100):
                seen.add(st["id"])
        if not s["busy"] or s["phase"] == "rebooting":
            break
        time.sleep(0.3)
    print(s["phase"], "app_dirty=%d" % s["app_dirty"], "pct_seen=" + ",".join(sorted(seen)))
    print("  steps:", " ".join("%s=%s" % (x["id"], x["state"]) for x in s["steps"]))
    if s["error"]: print("  error:", s["error"])
elif cmd == "info":
    s = status(); print(json.dumps(s["info"])); print(json.dumps(s["can"]))
elif cmd == "post":
    d = dict(kv.split("=", 1) for kv in sys.argv[3:])
    print(json.dumps(post(sys.argv[2], d)))
elif cmd == "log":
    print("\n".join("    | " + l for l in status()["log"][-int(sys.argv[2]):]))
EOF
}

GOOD=('ssid=Home WiFi "x"' 'psk=pa"ss#word\1' rootpw=hunter22 rootpw2=hunter22 telnet=1 hostname=frontdoor
      rtsp_user=viewer 'rtsp_pw=Str3am!pw' 'rtsp_pw2=Str3am!pw')
install_good() { api post install "${GOOD[@]}"; }
ssid_ok() { grep -qx '    ssid=486f6d65205769466920227822' $T/etc/wpa_supplicant.conf; }
psk_ok() { grep -qxF '    psk="pa"ss#word\1"' $T/etc/wpa_supplicant.conf; }
hash_ok() { local H; H=$(grep '^root:' $T/etc/shadow | cut -d: -f2)
    [ "$(openssl passwd -1 -salt "$(echo "$H" | cut -d'$' -f3)" hunter22)" = "$H" ]; }

echo "=== 1. fresh stock camera, no backup on the card: full install"
setup_world
start_setupd
api wait 60 > $T/w; cat $T/w
check "detect: host kernel is untested -> backup only, says why" "api info | grep -q '\"tested\": \"0\"' && api info | grep -q 'kernel build not tested'"
check "install refused on an untested kernel" "install_good | grep -q 'not supported'"
check "page served" "curl -s http://127.0.0.1:$PORT/ | grep -q '<title>Camera Setup</title>'"
check "captive redirect for a foreign host" "curl -s -o /dev/null -w '%{http_code} %{redirect_url}' -H 'Host: connectivitycheck.gstatic.com' http://127.0.0.1:$PORT/generate_204 | grep -q '302 http://127.0.0.1/'"
check "DNS: any A name -> our IP" "python3 -c \"
import socket,struct
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.settimeout(3)
q=struct.pack('>HHHHHH',0x1234,0x0100,1,0,0,0)+b'\x07example\x03com\x00'+struct.pack('>HH',1,1)
s.sendto(q,('127.0.0.1',5353));r=s.recv(512)
assert r[:2]==b'\x12\x34' and r[7]==1 and r[-4:]==bytes([127,0,0,1]),r
q=struct.pack('>HHHHHH',0x1235,0x0100,1,0,0,0)+b'\x03www\x05apple\x03com\x00'+struct.pack('>HH',28,1)
s.sendto(q,('127.0.0.1',5353));r=s.recv(512);assert r[7]==0 and (r[3]&15)==0
\""
# the kernel string differs from the camera's, so allow it the way a user would
touch $T/sd/ak_setup/allow_untested
pkill -f "$T/aks/setupd.arm"; sleep 0.5; start_setupd; api wait 60 > /dev/null
check "allow_untested: supported" "api info | grep -q '\"supported\": \"1\"'"
check "bad form rejected (password mismatch)" "api post install ssid=x rootpw=hunter22 rootpw2=hunter23 | grep -q differ"
check "bad device name rejected (_)" "api post install ssid=x rootpw=hunter22 rootpw2=hunter22 hostname=front_door | grep -q 'only letters'"
check "bad device name rejected (leading -)" "api post install ssid=x rootpw=hunter22 rootpw2=hunter22 hostname=-cam | grep -q 'start or end'"
check "bad form rejected (short psk)" "api post install ssid=x psk=short rootpw=hunter22 rootpw2=hunter22 | grep -q '8 to 63'"
B=(ssid=x rootpw=hunter22 rootpw2=hunter22)
check "stream login rejected: passwords differ" "api post install \"\${B[@]}\" rtsp_user=v rtsp_pw=abcdef rtsp_pw2=abcdeg | grep -q 'stream passwords differ'"
check "stream login rejected: password without user" "api post install \"\${B[@]}\" rtsp_pw=abcdef rtsp_pw2=abcdef | grep -q 'without a stream user'"
check "stream login rejected: user without password" "api post install \"\${B[@]}\" rtsp_user=v | grep -q '6 to 64'"
check "stream login rejected: @ in password" "api post install \"\${B[@]}\" rtsp_user=v rtsp_pw=ab@def rtsp_pw2=ab@def | grep -q 'no spaces or'"
check "stream login rejected: space in user" "api post install \"\${B[@]}\" 'rtsp_user=a b' rtsp_pw=abcdef rtsp_pw2=abcdef | grep -q 'only letters'"
check "install accepted" "install_good | grep -q '\"ok\": 1'"
api wait 300 | tee $T/w
for i in $(seq 20); do [ -f $T/rebooted ] && break; sleep 0.5; done
check "install reached the restart" "grep -q '^rebooting\|^done' $T/w && [ -f $T/rebooted ]"
check "progress percentages seen for build and flash" "grep -q 'pct_seen=.*build.*flash' $T/w"
check "backup: MD5SUMS verifies" "(cd $T/sd/original_firmware && md5sum -c --quiet MD5SUMS)"
check "backup: identical to the dump" "for i in 0 1 2 3 4 5 6 7; do cmp -s $T/sd/original_firmware/mtdblock\$i.bin $DUMP/mtdblock\$i.bin || exit 1; done"
check "flashed mtd7 = built image" "cmp -s $T/mtd/mtd7 $T/sd/ak_setup/build/app.squashfs"
check "image is 5242880 bytes" "[ \$(stat -c%s $T/mtd/mtd7) = 5242880 ]"
mkdir -p $T/chk && unsquashfs -q -n -d $T/chk/new $T/mtd/mtd7 > /dev/null
unsquashfs -q -n -d $T/chk/ref $REPO/private/clean_app_build_20261030/ak_rtsp_clean_20261030_012730.squashfs > /dev/null
# edd036d2 was built on the PC from a non-root unsquashfs (umask 022: stock's 775/664
# became 755/644); the camera copies /usr's modes as they are. Compare with g-w masked.
cp -a $T/chk/new $T/chk/new_m && chmod -R g-w $T/chk/new_m
# sbin/sd_update.sh (passwd fix, reset_rtsp), sbin/main.sh (hostname, webd) and bin/ak_rtsp (stream
# login, local control socket) are newer than edd036d2's, and bin/webd is new: those are compared
# with the payload instead.
check "on-'camera' build = edd036d2 + bin/webd, except main.sh/sd_update.sh/ak_rtsp (contents, links, modes except g+w)" "cmp -s $T/chk/new/sbin/sd_update.sh $T/sd/ak_setup/payload/sbin/sd_update.sh && cmp -s $T/chk/new/sbin/main.sh $T/sd/ak_setup/payload/sbin/main.sh && cmp -s $T/chk/new/bin/ak_rtsp $T/sd/ak_setup/payload/bin/ak_rtsp && cmp -s $T/chk/new/bin/webd $T/sd/ak_setup/payload/bin/webd && [ \$(stat -c%a $T/chk/new/bin/webd) = 755 ] && diff -r --no-dereference -x sd_update.sh -x main.sh -x ak_rtsp -x webd -x card_update.sh -x VERSION -x payload.md5 $T/chk/ref $T/chk/new_m > /dev/null && diff <(cd $T/chk/ref && find . -printf '%p %m %l\n' | sort) <(cd $T/chk/new_m && find . ! -path ./bin/webd ! -path ./sbin/card_update.sh ! -path ./VERSION ! -path ./payload.md5 -printf '%p %m %l\n' | sort) > /dev/null"
check "image has /usr/VERSION = payload VERSION" "cmp -s $T/chk/new/VERSION $T/sd/ak_setup/payload/VERSION"
check "image has /usr/payload.md5 = payload MD5SUMS" "cmp -s $T/chk/new/payload.md5 $T/sd/ak_setup/payload/MD5SUMS"
check "image has sbin/card_update.sh" "cmp -s $T/chk/new/sbin/card_update.sh $T/sd/ak_setup/payload/sbin/card_update.sh"
check "squashfs is gzip, 128K" "unsquashfs -s $T/mtd/mtd7 | grep -q 'Compression gzip' && unsquashfs -s $T/mtd/mtd7 | grep -q 'Block size 131072'"
check "wpa_supplicant.conf: hex ssid, quoted psk" "ssid_ok && psk_ok"
check "shadow: root hash verifies" hash_ok
check "shadow: other lines kept" "[ \$(wc -l < $T/etc/shadow) = \$(wc -l < $DUMP/config_extracted/shadow) ]"
check "passwd: root points at shadow, other lines kept" "grep -q '^root:x:0:0:root:/:/bin/sh\$' $T/etc/passwd && [ \$(wc -l < $T/etc/passwd) = \$(wc -l < $DUMP/config_extracted/passwd) ] && diff <(tail -n +2 $T/etc/passwd) <(tail -n +2 $DUMP/config_extracted/passwd) > /dev/null"
check "ak_setup.conf telnet=1 ftp=0 hostname=IPC-frontdoor" "grep -qx telnet=1 $T/etc/ak_setup.conf && grep -qx ftp=0 $T/etc/ak_setup.conf && grep -qx hostname=IPC-frontdoor $T/etc/ak_setup.conf"
HA1=$(printf '%s' 'viewer:IPCamera:Str3am!pw' | md5sum | cut -d' ' -f1)
check "ak_setup.conf rtsp_user=viewer, rtsp_ha1=md5(viewer:IPCamera:pw)" "grep -qx rtsp_user=viewer $T/etc/ak_setup.conf && grep -qx rtsp_ha1=$HA1 $T/etc/ak_setup.conf"
check "stream password not in any written file or the status" "! grep -rqF 'Str3am!pw' $T/etc $T/sd/ak_setup/setup.log $T/aks/setup.log $T/setupd.out && ! curl -s http://127.0.0.1:$PORT/api/status | grep -qF 'Str3am'"
check "flag renamed" "[ ! -e $T/sd/_ht_ap_mode.conf ] && [ -f $T/sd/_ht_ap_mode.conf.done ]"
check "no password in the logs" "! grep -rq 'hunter22\|ss#word' $T/sd/ak_setup/setup.log $T/aks/setup.log $T/setupd.out"
pcm_peak() { python3 -c "import array,sys;a=array.array('h',open(sys.argv[1],'rb').read());print(max(abs(x) for x in a) if a else 0)" "$1"; }
check "sound: ready + step chimes + ticks + success jingle written" "[ \$(stat -c%s $T/pcm.raw) -gt 40000 ]"
check "sound: soft (peak <= 0.2 of full scale)" "[ \$(pcm_peak $T/pcm.raw) -le 6554 ] && [ \$(pcm_peak $T/pcm.raw) -gt 3000 ]"
check "card log written" "grep -q 'step backup ok' $T/sd/ak_setup/setup.log"

echo "=== 2. second run: existing verified backup kept; failing flash -> dirty -> restore"
pkill -f "$T/aks/setupd.arm"; pkill -9 -f "$T/aks/setup.sh"; sleep 0.5
cp $DUMP/mtdblock7.bin $T/mtd/mtd7; rm -f $T/rebooted
mv $T/sd/_ht_ap_mode.conf.done $T/sd/_ht_ap_mode.conf
touch $T/flash_fail
start_setupd; api wait 60 > /dev/null
check "detect: backup verified" "api info | grep -q '\"backup\": \"verified'"
install_good > /dev/null
api wait 300 | tee $T/w
check "flash failure stops the run, APP dirty" "grep -q '^failed app_dirty=1' $T/w && grep -q 'flash=fail' $T/w && grep -q 'settings=pending' $T/w"
check "existing backup was kept" "api log 60 | grep -q 'existing backup kept'"
check "restart refused while dirty" "api post reboot | grep -q 'partly written'"
check "settings not rewritten after a failed flash" "[ \$(stat -c%Y $T/etc/wpa_supplicant.conf) -le \$(stat -c%Y $T/flash_fail) ]"
rm -f $T/flash_fail
check "restore accepted" "api post restore | grep -q '\"ok\": 1'"
api wait 120 | tee $T/w
check "restored, not dirty" "grep -q '^restored app_dirty=0' $T/w"
check "mtd7 = stock again" "cmp -s $T/mtd/mtd7 $DUMP/mtdblock7.bin"
check "flag still there after a restore" "[ -f $T/sd/_ht_ap_mode.conf ]"

echo "=== 2b. failing flash, then Retry succeeds (resumes at the flash step)"
pkill -f "$T/aks/setupd.arm"; pkill -9 -f "$T/aks/setup.sh"; sleep 0.5
rm -f $T/rebooted $T/etc/wpa_supplicant.conf
touch $T/flash_fail
start_setupd; api wait 60 > /dev/null
install_good > /dev/null
api wait 300 > $T/w
check "flash failed first" "grep -q '^failed app_dirty=1' $T/w"
rm -f $T/flash_fail
check "retry accepted" "api post retry | grep -q '\"ok\": 1'"
api wait 300 | tee $T/w
for i in $(seq 20); do [ -f $T/rebooted ] && break; sleep 0.5; done
check "retry went on to settings and restart" "grep -q '^rebooting app_dirty=0' $T/w && grep -q 'settings=ok' $T/w && [ -f $T/rebooted ]"
retry_no_rebuild() { [ "$(api log 60 | grep -c 'step build:')" -le 1 ]; }
check "retry: backup/unit/build/verify not redone" retry_no_rebuild
check "retry: mtd7 = built image, settings written" "cmp -s $T/mtd/mtd7 $T/sd/ak_setup/build/app.squashfs && ssid_ok"

echo "=== 3. old backup without MD5SUMS (like the current card) is kept; another unit's is moved aside"
pkill -f "$T/aks/setupd.arm"; sleep 0.5
rm $T/sd/original_firmware/MD5SUMS
start_setupd; api wait 60 > /dev/null
check "detect: matches, no sums" "api info | grep -q 'no MD5SUMS yet'"
api post backup > /dev/null; api wait 120 | tee $T/w
check "backup-only run done" "grep -q '^done' $T/w && grep -q 'unit=skip' $T/w"
check "MD5SUMS added and verifies" "(cd $T/sd/original_firmware && md5sum -c --quiet MD5SUMS)"
pkill -f "$T/aks/setupd.arm"; sleep 0.5
printf 'X' | dd of=$T/sd/original_firmware/mtdblock4.bin bs=1 seek=1000 conv=notrunc 2>/dev/null
start_setupd; api wait 60 > /dev/null
check "detect: foreign backup flagged" "api info | grep -q 'differs from this camera'"
api post backup > /dev/null; api wait 120 | tee $T/w
check "foreign backup moved to .old1, fresh one written" "[ -d $T/sd/original_firmware.old1 ] && (cd $T/sd/original_firmware && md5sum -c --quiet MD5SUMS) && cmp -s $T/sd/original_firmware/mtdblock4.bin $DUMP/mtdblock4.bin"

echo "=== 4. unsupported unit: missing WiFi driver -> backup only"
pkill -f "$T/aks/setupd.arm"; sleep 0.5
mv $T/usr/modules/atbm6x3x_wifi_usb.ko $T/usr/modules/x.ko.off
start_setupd; api wait 60 > /dev/null
check "page sound toggle: off" "api post sound on=0 | grep -q '\"ok\": 1' && curl -s http://127.0.0.1:$PORT/api/status | grep -q '\"sound\":0'"
check "detect: not supported, says why" "api info | grep -q 'no atbm6x3x_wifi_usb.ko'"
check "install refused" "install_good | grep -q 'not supported'"

echo "=== 5. setupd pad / stub / wdt argument handling"
head -c 1000 /dev/zero > $T/p; "$QEMU" -cpu arm926 $T/aks/setupd.arm pad $T/p 4096
check "pad: 0xFF to size" "[ \$(stat -c%s $T/p) = 4096 ] && [ \"\$(tail -c 3096 $T/p | od -v -An -tx1 | tr -d ' \n' | tr -d f)\" = '' ]"
rm -f $T/snd.raw; AKS_PCM=$T/snd.raw "$QEMU" -cpu arm926 $T/aks/setupd.arm sound ready
check "sound ready: 700 ms of samples (160+160+380 ms at 8 kHz)" "[ \$(stat -c%s $T/snd.raw) = 11200 ]"
rm -f $T/snd.raw; AKS_PCM=$T/snd.raw "$QEMU" -cpu arm926 $T/aks/setupd.arm sound flashtick
check "sound flashtick: 40 ms of samples" "[ \$(stat -c%s $T/snd.raw) = 640 ]"
rm -f $T/snd.raw; AKS_SOUND=0 AKS_PCM=$T/snd.raw "$QEMU" -cpu arm926 $T/aks/setupd.arm sound error
check "AKS_SOUND=0: silent" "[ ! -e $T/snd.raw ]"
check "unknown sound name rejected" "! AKS_PCM=$T/snd.raw $QEMU -cpu arm926 $T/aks/setupd.arm sound bogus 2>/dev/null"
ln -sf $T/aks/setupd.arm $T/watchdog
check "stub as /usr/bin/watchdog exits 0 at once" "timeout 5 $QEMU -cpu arm926 $T/watchdog; [ \$? = 0 ]"

echo "=== 7. a payload whose main.sh lost the card update: verify refuses, APP untouched"
pkill -f "$T/aks/setupd.arm"; pkill -9 -f "$T/aks/setup.sh"; sleep 0.5
setup_world
touch $T/sd/ak_setup/allow_untested
sed -i '/card_update/d' $T/sd/ak_setup/payload/sbin/main.sh
(cd $T/sd/ak_setup/payload && md5sum $(awk '{print $2}' MD5SUMS) > MD5SUMS.new && mv MD5SUMS.new MD5SUMS)
start_setupd; api wait 60 > /dev/null
install_good > /dev/null
api wait 300 > $T/w
check "verify refuses: would lose the card update" "api log 40 | grep -q 'image would lose the card update: sbin/main.sh never runs card_update.sh'"
check "flash never ran" "grep -q 'verify=fail' $T/w && grep -q 'flash=pending' $T/w"
check "APP untouched" "cmp -s $T/mtd/mtd7 $DUMP/mtdblock7.bin"

pkill -f "$T/aks/setupd.arm"; pkill -9 -f "$T/aks/setup.sh"; kill $(cat $T/aks/wdt.pid) 2>/dev/null
echo "=== $PASS passed, $FAILS failed"
[ $FAILS = 0 ]
