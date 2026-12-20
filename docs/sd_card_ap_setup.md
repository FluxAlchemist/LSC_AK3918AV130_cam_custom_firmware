# SD-Card Setup Mode (AP + Phone Setup Page) — Findings & Design

> **Status (2026-10-30): BUILT and WORKING on hardware (one unit).** `setupd`, the card's entry
> script, the on-camera build pipeline and the card builder (§3, §7) took this camera from
> stock to the clean image four times from a phone (T8b and re-runs, §4), with the backup kept,
> 0 flash retries and the settings applied (WiFi, root password, Telnet/FTP, device name).
> Sounds and LED patterns work. The emulated end-to-end test passes 64/64 (§7.3). The SD-card
> update hook (§3.6 item 7) restored stock and reset the root password on hardware. Only tested
> on this unit's kernel build: others get backup only unless `ak_setup/allow_untested` is set.

Goal: install or update this firmware **starting from a stock camera, with no UART and no
telnet**. Put files on a MicroSD card, power the camera on, and it starts its own WiFi access
point. Join it with a phone and a setup page opens where you enter your WiFi network and
management passwords. The camera then backs up its flash to the card, writes the new APP
partition, and reboots into the custom firmware on your network.

This uses a startup hook that the stock firmware already has (the vendor's factory AP mode),
so no stock file has to be modified.

**Scope:** the setup flow targets **stock cameras only**. What it installs is a **clean APP
image** (§3.6): our own init, `ak_rtsp`, and only the unit's own drivers. Nothing of the stock
init chain's oddities (password copying, factory-file gates, `.bin` auto-upgrade, cache-drop
spam, Tuya leftovers) is kept. The AP hook in our *current* patched APP is irrelevant to this flow.

---

## 1. Findings: the stock AP-mode hook

### 1.1 How the hook runs

Boot order: `rcS` → `rc.local` (mounts APP squashfs on `/usr`, CONFIG jffs2 on `/etc/config`)
→ `/usr/sbin/main.sh` → `service.sh start`, which runs:

1. `update_sd` → `tf_update.sh` (see the hazard in §1.5).
2. `system_run_init`:
   - starts FTP (`tcpsvd 0 21 ftpd`) and `telnetd`, copies `/usr/local/shadow` over
     `/etc/config/shadow`;
   - mounts the card on `/mnt` (`tf_mount.sh`: vfat, then exfat);
   - `dd if=/mnt/_ht_ap_mode.conf of=/tmp/_ht_ap_mode.conf bs=1024 count=1`, and **if that file
     exists**: `cp /tmp/_ht_ap_mode.conf /etc/config/hostapd.conf` and `cp /mnt/hostapd /tmp/`;
   - `sh /usr/sbin/ethernet.sh` (below);
   - **unmounts the card** (`umount -l /mnt`) unless `/mnt/_ht_get_log.conf` exists.
3. `start_service`: `cmdserver`, `msgserver`, then `/usr/bin/watchdog`, which starts the main
   app from `_ht_process.ini` (stock: `anyka_ipc`; ours: `ak_rtsp_wrapper.sh`).

`ethernet.sh` → `wifi_config_init` sets `WIFI_MODE=ap` when `/tmp/_ht_ap_mode.conf` exists.
`install()` loads the USB/cfg80211 modules, then **up to 3 times**: power/reset the WiFi chip,
`sh wifi_driver.sh ap`, and stop once `wlan0` exists. In AP mode it skips `wpa_supplicant` and
the DHCP client entirely.

`wifi_driver.sh ap)`:
```sh
wifi_stop                      # killall wpa_supplicant udhcpc udhcpd hostapd; rmmod driver
driver_install                 # insmod atbm6x3x_wifi_usb.ko; sleep 3
ifconfig wlan0 172.14.10.1
udhcpd /etc/config/udhcpd.conf -S
/tmp/hostapd /etc/config/hostapd.conf -B
```

So whatever `/hostapd` is on the card runs as root, at that point in the boot, with the arguments
`/etc/config/hostapd.conf -B`.

### 1.2 The hook is intact in our patched APP

| File | Stock vs our APP |
|---|---|
| `sbin/ethernet.sh` | identical (MD5 `38d3eec6…`) |
| `sbin/wifi_driver.sh` | identical (MD5 `4a87b969…`) |
| `sbin/service.sh` | differs **only by comments** (two notes about `cmdserver`/`msgserver`) |

(Only the stock column matters for this flow; the comparison just shows nothing in our current
APP depends on these scripts being different.)

### 1.3 The copied script is executable

- `/etc/fstab` mounts `/tmp` (and the empty `/mnt`) as plain `tmpfs defaults`, with no `noexec`.
- `tf_mount.sh` mounts the card with no options. For vfat the default file mode then comes from
  the process umask, and `rcS` sets `umask 022` before anything else runs, so every file on the
  card shows up as `0755`. `cp` keeps those bits, so `/tmp/hostapd` is `0755`.
- Hardware confirmation: binaries have already been run straight from `/mnt` on this camera
  many times (`/mnt/anyka_ipc`, `/mnt/ak_rtsp_fix*`, `/mnt/flash_tool`).

It is called directly as `/tmp/hostapd …`, so a shell script needs a `#!/bin/sh` line and
**LF line endings** (`.gitattributes` already forces LF for `*.sh`; the card copy must keep them).
`wifi_driver.sh` executes the file directly, so there is no `sh` fallback for the entry point
itself. The exec bit is all it needs, and the mount gives it that. The one untested case is a card
formatted **exFAT** (`tf_mount.sh` falls back to the vendor `exfat.ko`, whose default file mode
is unknown), so the instructions say **FAT32**. Everything the entry script starts afterwards
can be run as `sh …` or copied to `/tmp` and `chmod +x`ed.

### 1.4 There is no hostapd in the stock firmware

- No `hostapd` binary exists in ROOTFS, APP or CONFIG. The vendor expects one on the card
  (factory tooling). CONFIG holds a `hostapd.conf` (SSID `HT_IPCAM`) and a `udhcpd.conf`
  (`172.14.10.1–.52`, which overlaps the camera's own `.1`).
- The stock `wpa_supplicant` (v2.8) is **built without AP mode** (no `AP-ENABLED` /
  `AP-STA-CONNECTED` strings), so `mode=2` can't replace hostapd.
- The ATBM6x3x driver has AP support (`start_ap`, `change_beacon`, beacon/TIM handling).
- An earlier session built `hostapd_real` (hostapd 2.11 + libnl-tiny, `zig cc` musl, fully
  static, 1.08 MB) plus `iw` and `hostapd_cli`. The test script survives, but **no test result
  was recorded**, and the build tree (`patches/sd_card/`) and `docs/no_solder_flash_deployment_plan.md`
  were never committed. The binaries are archived privately.

So the card's `hostapd` must be **our script**, which starts a **real hostapd that we ship**.

**Rebuilt in-repo (2026-10-30):** `tools/setup_mode/build_hostapd.sh` (run under WSL) downloads
pinned, SHA-256-checked hostapd 2.11, libnl-tiny `40493a65` and Linux zig 0.16.0 (the same
version as the ak_rtsp build), and builds a static, stripped hostapd + hostapd_cli for
`arm-linux-musleabi -mcpu=arm926ej_s` with: nl80211, WPA2-PSK, control interface, internal
crypto, no RADIUS/EAP/WPS. Build notes:
- `CFLAGS` must come from the environment (on the make command line it overrides hostapd's own
  `CFLAGS += -I../src`), plus `-D_GNU_SOURCE` (musl hides `struct ucred` otherwise).
- ARMv5 has no `ldrex/strex`, and zig's compiler_rt then needs the whole `__sync_*` family
  (CAS, TAS and fetch-and-op, 1/2/4 bytes). `tools/setup_mode/arm_atomics_kuser.c` provides them
  on top of the kernel's `__kuser_cmpxchg`, like `src/ak_rtsp/arm_atomics.S` (which only has 3).
- Result: hostapd 949,712 B (MD5 `57dcd1a0…`), hostapd_cli 359,248 B (`2a51fef9…`), identical
  across two clean builds. A scan of `.text` finds the same ARMv6 instruction count as the
  deployed ak_rtsp (musl's runtime-selected atomics), so nothing new that could trap on arm926.
- **T1 passed on hardware (2026-10-30)**, see §4.

### 1.5 Other things the boot path does that matter here

- **AP mode replaces normal WiFi on that boot.** `ethernet.sh` never starts `wpa_supplicant` in AP
  mode, so the camera is not on the home network. The setup flow must not need it: everything
  comes from the card or from the phone.
- **There is a hardware watchdog.** Stock `/usr/bin/watchdog` opens `/dev/watchdog` and sends
  `WDIOC_KEEPALIVE`. Anything that replaces it (the clean image's init, or setup mode once it
  stops the vendor chain) must keep feeding `/dev/watchdog`. It can't be stopped cleanly
  (below). Stock's own updater uses `killall -12 watchdog` before flashing, which only stops
  the daemon's process checks; it keeps feeding (§6).
- **The watchdog driver (`ak_top_wdt`), disassembled 2026-10-30** from the stock KERNEL
  partition (kernel 4.4.302-cip94; the xz stream at offset 15692 of `mtdblock4.bin`; it is a
  legacy misc device, minor 130, so `/sys/class/watchdog` is empty):
  - `open` does `test_and_set_bit` with IRQs off and returns **`-EBUSY` if it is already
    open: one opener at a time**. So no second feeder can run beside the vendor daemon.
  - Every successful `open` (re)starts and feeds the timer; so does any `write()` and
    `WDIOC_KEEPALIVE`.
  - `nowayout` is **1** (built-in default; not overridden on the kernel command line):
    `release` never stops the timer, and writing `V` doesn't either. The board resets ~7 s
    after the last feed (measured, §3.6).
  - The timer only starts at the first open. Stock opens it late (`start_service`, after the
    AP hook), so nothing is armed while the hook runs.
  - Consequence for setup mode: the vendor daemon must never open it (§3.2 stubs it), or be
    killed and replaced within ~6 s (the feeder's `--takeover` fallback).
- **The card is unmounted right after the hook** (`umount -l /mnt`). Our script runs before
  that, so it must keep its own handle on the card (bind mount, §3.2).
- **`ethernet.sh` may call the hook up to 3 times** (if `wlan0` doesn't appear), and `wifi_stop`
  does `killall hostapd` between tries. The script must be idempotent (lock/pid file) and must
  return quickly, because boot waits for it.
- **Stock firmware auto-flashes `*.bin` from the card root.** `tf_update.sh` passes every
  `/mnt/*.bin` to `/usr/bin/system_upgrade` (vendor format, version-checked) on **every boot**.
  So no `.bin` file may ever sit in the card root. Backups go into a sub-folder (`VerSearch` only
  looks at the root).
- `/etc/config/shadow` (the telnet/FTP root password; `/etc/shadow` links to it from ROOTFS) is
  **overwritten from `/usr/local/shadow` on every boot** by stock `service.sh`. The clean image's
  init simply doesn't do that (§3.6), so the password the setup page writes there stays.
- The flag file is copied with `bs=1024 count=1`, so it must stay **under 1 KB**. It is also
  copied permanently over `/etc/config/hostapd.conf` (harmless: only the AP path reads that file).
- LEDs are `/sys/class/leds/state_led` (plus the red/blue scripts) and support the kernel
  `timer` trigger. Once set, the LED keeps blinking with no user-space process, so it still works
  while `/usr` is being overwritten.
- Everything the flash step needs outside our own binaries is busybox in ROOTFS (`/bin/busybox`;
  `/usr/sbin/udhcpd`, `telnetd` and `killall` are only links to it): `mount`, `md5sum`, `dd`,
  `sync`, `reboot`, `killall`, `mkpasswd`, `setsid`, `udhcpd`. **There is no `httpd`** in this busybox.
- Stock's own updater (`update_tmp.sh`) sends `killall -12 watchdog` and then kills `anyka_ipc`
  before it flashes. SIGUSR2 only stops the daemon's process checks; it keeps feeding the
  hardware watchdog (§6). Setup mode doesn't need it: the vendor watchdog never starts (§3.2).

---

## 2. Hardware-revision caveat (issue #2)

APP images contain the unit's kernel modules (sensor, WiFi, ISP, venc), and they are tied to the
kernel build on that unit. An image built from another camera's dump can fail to boot or brick
features.

**Proposed answer: build the image on the camera itself.** The per-unit part of the APP is small
and well defined:

| Per-unit (taken from the running stock `/usr`) | Size |
|---|---|
| `modules/*.ko` (kernel-bound drivers) | 3.7 MB |
| `local/isp_*.conf` (sensor tuning), `local/_ht_hw_settings.ini` (GPIO map) | ~0.1 MB |
| `sbin/sensor_driver.sh` (which sensor module to load) | small |

Everything else is ours and the same for every unit. So the card carries our files plus a
**static `mksquashfs`** (squashfs-tools, gzip, built with the same zig toolchain), and setup
mode assembles the image in `/tmp` from the unit's own files plus ours (gzip, 128 K blocks,
`-all-root`, padded to 5,242,880 bytes, like today's images). No per-revision images to ship or
match.

Guard rails, since this is a new step:
- Check the unit is a supported one at all: kernel string (`uname -v`), the module set
  (`sensor_gc20c3.ko`, `atbm6x3x_wifi_usb.ko`, `ak_isp.ko`, …), and the partition layout from
  `/proc/mtd` (APP = 5 MB at `0x300000`). Unknown → **backup-only mode**: dump the flash to the
  card, show what was found, flash nothing.
- After building: mount the new image read-only via `loop.ko` (already in the APP), compare
  every per-unit file's MD5 with the running `/usr`, and check our binaries are there. Flash only
  if that passes.

---

## 3. Design (implemented 2026-10-30)

Code: `tools/setup_mode/` (`setupd/`, `card/`, build and test scripts, see §7) and
`tools/clean_app/assemble_app.sh` (the image file list, shared with the PC build).

### 3.1 What goes on the card

Made by `tools/setup_mode/make_card.sh` (§7.2). FAT32.

```
/_ht_ap_mode.conf          flag + AP settings (< 1 KB): ssid=, wpa_passphrase=, channel=
/hostapd                   entry script (LF, #!/bin/sh): the stock hook runs this
/ak_setup/
    setupd                 static web + DNS server, step runner, watchdog feeder (§3.3)
    hostapd_real           static hostapd 2.11 (+ libnl-tiny), build_hostapd.sh
    mksquashfs             static squashfs-tools 4.6.1, gzip only (§3.4)
    setup.sh               the install steps (§3.4)
    assemble_app.sh        the clean APP file list (shared with build_clean_app.sh)
    udhcpd.conf            172.14.10.10-.50, router + DNS = 172.14.10.1
    MD5SUMS                of the six files above (checked by /hostapd after copying to RAM)
    payload/               our side of the clean APP, the same for every unit:
        VERSION  bin/ak_rtsp  bin/webd  bin/flash_tool  sbin/main.sh  sbin/sd_update.sh
        sbin/card_update.sh  MD5SUMS   (VERSION and MD5SUMS become /usr/VERSION and
                           /usr/payload.md5; an installed camera booting with this card updates
                           itself when its payload.md5 differs: tools/clean_app/README.md)
    update.log             written by an installed camera's card update
    update.failed          written when a card update failed before flashing: that payload
                           is not retried until the file is deleted
    allow_untested         (optional, empty) allow install on an untested kernel build
    debug_shell            (optional, empty) root shell on telnet 172.14.10.1:2323, no password,
                           only via the setup AP: check a new hardware revision (or run
                           payload/bin/ak_rtsp from /tmp/sd) on stock before installing
    setup.log              written by the camera (synced per line)
    build/app.squashfs     written by the camera: the image it built (+ .md5); usable later
                           as ak_update/app.squashfs for the SD update hook
/original_firmware/        backup: mtdblock0-7.bin + MD5SUMS (restore.sh's layout)
```

The release card ships `_ht_ap_mode.conf` with `wpa_passphrase=CHANGE-THIS-PASSWORD`; the
entry script refuses that value and anything shorter than 8 characters, and then leaves the
stock boot alone (LED error blink, reason in `ak_setup/setup.log`).

### 3.2 The entry script (`/hostapd`, `tools/setup_mode/card/hostapd`)

Runs inside `wifi_driver.sh ap` (wlan0 already at 172.14.10.1, stock udhcpd running), so it
does the quick parts and returns in ~2 s:

1. No `wlan0` → exit (ethernet.sh retries the driver). Already ran (`mkdir /tmp/ak_setup`
   fails) → only restart hostapd if it died, exit. Idempotent across the 3-try loop.
2. `mount -o bind /mnt /tmp/sd`: the card stays reachable after service.sh's `umount -l /mnt`.
3. Copy the six tools to `/tmp/ak_setup`, check the RAM copies against `ak_setup/MD5SUMS`,
   link the busybox applets that only exist under `/usr/bin` (`md5sum`, `cut`, `cmp`, ...)
   into `/tmp/ak_setup/bin`.
4. Parse and check `_ht_ap_mode.conf` (CRLF tolerated). Any failure up to here → exit
   **before** touching anything, so the camera boots stock as usual.
5. **Stub the vendor daemons**: `mount -o bind /tmp/ak_setup/setupd` over `/usr/bin/watchdog`,
   `cmdserver`, `msgserver`, `anyka_ipc`. Run under those names setupd just exits 0, so
   stock's `start_service` (which runs after the hook) starts nothing: no vendor watchdog holding
   the single-open `/dev/watchdog`, no `anyka_ipc` taking RAM or `wlan0`, nothing executing
   from `/usr`. (File-over-file bind mounts work with this busybox/kernel, checked 2026-10-30.)
6. **Start our watchdog feeder** (`setupd wdt`, from `/tmp`, `setsid`, ignores every signal
   but SIGKILL, nice -10, `WDIOC_KEEPALIVE` every 1 s, never writes `V`). If the watchdog stub
   failed, it runs as `wdt --takeover` instead: it waits for the vendor daemon to appear
   (opening first would make the vendor's open fail, with unknown results), SIGKILLs it and
   reopens every 20 ms until it gets the device (the open itself feeds), well inside the ~7 s.
7. Start `hostapd_real` with a config generated from the flag file (WPA2-PSK/CCMP, 802.11n)
   and our udhcpd (stock's pool includes the camera's own .1).
8. Start `setupd serve` (setsid) and return 0.

The stock `drop_caches.sh` loop keeps running (harmless; it runs from `/tmp`).
`killall -12 watchdog` is no longer needed: the vendor watchdog never starts.

### 3.3 The setup server (`setupd`, `tools/setup_mode/setupd/`)

One static C program (zig cc, arm-linux-musleabi, arm926ej-s, 125 KB), single-threaded
`poll()` loop:

- **HTTP :80**: `/` = the page (`page.html`, embedded at build time; no external resources,
  works on a phone, light/dark). `GET /api/status` = JSON (phase, steps with state/percent/
  message, unit info, last 60 log lines, which buttons apply). `POST /api/install`,
  `/api/backup`, `/api/retry`, `/api/restore`, `/api/reboot`.
- **Captive portal**: every other path, and `/` with a foreign `Host:`, gets a `302` to
  `http://172.14.10.1/` (Android `generate_204`, Apple `hotspot-detect.html`, Windows
  `connecttest.txt`, ...). **DNS :53** answers every A query with 172.14.10.1 (TTL 10 s) and
  other types with an empty NOERROR. udhcpd hands out 172.14.10.1 as router and DNS.
- **Form**: home WiFi SSID (1–32 bytes) + password (8–63 printable ASCII, or empty for an open
  network), **device name** `IPC-<name>` (what the router shows: letters, digits and `-`, up to
  59 after the prefix, no `-` at either end; `_` is refused because dnsmasq-type routers drop
  such DHCP names; empty = `IPCamera`), root password twice (6–64 chars, no control
  characters), Telnet / FTP checkboxes, optional **stream user + password** (twice) for
  ak_rtsp's RTSP Digest login (user: letters, digits, `- _ .`, up to 32; password 6–64
  printable, no space or `: @ / ? # %`, which would break `rtsp://user:pass@ip/` URLs; both
  empty = stream without password). Kept in RAM only, never logged; the stream password is
  turned into HA1 = `md5(user:IPCamera:password)` as the form arrives and wiped.
- **Unit check** at start (`setup.sh detect`): partition layout from `/proc/mtd` (8 partitions,
  APP 5 MiB at mtd7), the modules and files the clean image needs, a sensor driver, the payload's
  MD5SUMS, and the kernel string against the tested list. Anything missing → **backup only**
  (the page says why). An untested kernel build → backup only unless the card has
  `ak_setup/allow_untested`.
- **Settings are written by setupd itself** (step 6 below), so passwords never pass through a
  shell, a command line or the environment:
  - `wpa_supplicant.conf`: SSID **as hex** (any bytes, nothing to escape), passphrase quoted
    (wpa_supplicant takes everything up to the *last* `"` on the line, so `"`, `\` and `#` in
    it are fine), mode 0600.
  - `shadow`: root's hash replaced, other lines and fields kept. The hash comes from
    `busybox mkpasswd -m md5 -P 0` with the password on a pipe (it strips the newline: checked
    against `openssl passwd -1`), and setupd re-checks it with `crypt()` before writing.
  - `passwd`: if root's password field is not `x`, it is set to `x` (other lines and fields kept).
    busybox login only consults shadow when the field is `x`; this unit had root's hash inline
    there (T8b), so the shadow change alone left the old password working.
  - `ak_setup.conf`: `telnet=0|1`, `ftp=0|1`, `hostname=IPC-<name>` (read by our main.sh, which
    checks the name again, sets it as the system hostname and sends it as the DHCP host name;
    a bad or missing value falls back to `IPCamera`, the old fixed name), and with a stream
    login `rtsp_user=` + `rtsp_ha1=` (read by ak_rtsp at start; no `rtsp_user` = open stream).
  - Each file: write `.new`, fsync, rename, fsync the directory, read back and compare.
- **LED** (`state_led`, kernel `timer` trigger, so it keeps blinking with no process): 1 s blink
  = waiting for the phone, 200 ms = working, 100 ms = writing flash, short flash every second =
  failed, solid = done/restarting.
- **Sweep**: every 2 s (first 2 min), then every 30 s, SIGKILLs any process whose executable is
  under `/usr` (the partition being overwritten), except the vendor watchdog (left to `--takeover`).

### 3.3a Sounds and the LED

| Event | Sound (`setupd sound NAME`) | LED (`state_led`, kernel timer) |
|---|---|---|
| setup triggered (entry script, tools verified) | `trigger`: one soft G4 | solid on |
| AP + page ready (setupd listening) | `ready`: C5 E5 G5 | 1 s blink |
| a phone has the page open (request in the last 10 s) | | 100 ms blip every 2 s |
| a step is running | `tick` every 5 s (35 ms, very quiet) | 200 ms blink |
| writing APP (flash step, restore) | `flashtick` every 2 s (G5, 40 ms) | 60 ms blink: don't unplug |
| step done | `step`: E5 G5 | |
| everything done, restarting | `success`: C5 E5 G5 C6, played to the end *before* the reboot | solid on |
| restore done / backup-only done | `success` | solid on |
| a step, the restore or the restart failed; bad flag file | `error`: A4 E4, twice | short flash every second |

Playback is ak_rtsp's talkback sequence, which replays stock's (§ src/ak_rtsp/audio.c):
`SET_SOURCES 4`, `SET_SPEAKER 1` (amp enable; the driver handles the amp GPIO), `PREPARE`
8 kHz mono 16-bit, 16 periods of 512 frames, `RESUME`, `SET_GAIN 3`, 200 ms of silence
first (start crackle), 1 s of silence after (the driver buffers up to 1 s), `SET_SOURCES 0`.
Tones are sines with an 8 ms attack and a chime-like decay, peak 0.2 of full scale (ticks
0.06), the same "soft only" rule as the talkback tests. Each sound plays in a forked child, so
setupd never blocks on the speaker (except the success jingle, which must finish before the
reboot); if `/dev/pcmC0D0p` can't be opened there is simply no sound. Off: `sound=off` in
`_ht_ap_mode.conf`, or the Sound button on the page. **Heard on hardware 2026-10-30 (T8b re-run): all worked well** (owner).
The flash step was silent in that run; on request it now has its own faster tick (`flashtick`,
G5 40 ms every 2 s) while APP is written. In the last run it played during the whole write with
0/1280 chunks retried and the same 20 s write time, as expected: flash_tool verifies every
chunk and setup.sh the whole partition, so interference would show up as retries.

### 3.4 The steps after "Install" (`setup.sh`, one at a time, driven by setupd)

`setup.sh` runs from `/tmp` with ROOTFS busybox only. It reports with `@msg`, `@pct`, `@info`,
`@error`, `@dirty` lines on stdout; setupd also parses `mksquashfs -percentage` and flash_tool's
`Erasing:`/`Writing:` progress for the percentage bar, and logs everything else to the card.

| # | Step | What it does |
|---|---|---|
| 1 | backup | `original_firmware/` absent → read `/dev/mtd0..7` to `original_firmware.tmp/`, each read twice (file + an independent second read of the device must have the same MD5; up to 3 tries), write `MD5SUMS`, drop caches, `md5sum -c` re-read from the card, then rename to `original_firmware/`. Needs 12 MB free. An existing backup is **kept** if `MD5SUMS` verifies and its UBOOT/DTB/KERNEL/ROOTFS copies equal the flash (this project never writes those, so it is this unit's). Same but no `MD5SUMS` (the backup on this camera's card today) → kept, `MD5SUMS` added (CONFIG/APP can't be compared with the flash, they legitimately change). Anything else (another unit's, damaged) → moved to `original_firmware.oldN`, never deleted, and a fresh backup is written. |
| 2 | unit | Copy this unit's files **from the mounted `/usr`** with `assemble_app.sh`, plus the payload (MD5SUMS checked again); needs 16 MB free RAM. |
| 3 | build | `mksquashfs stage app.squashfs -comp gzip -b 131072 -noappend -all-root -processors 1 -mem 8M -percentage` |
| 4 | verify | Pad with 0xFF to 5,242,880 bytes; MD5; **the same checks as `sd_update.sh`** (loop-mount, `sbin/main.sh` present, every module shared with `/usr` byte-identical, `ak_isp.ko` + WiFi driver present); **boot gates** that keep the card path alive (`sbin/main.sh`, `sbin/sd_update.sh`, `sbin/card_update.sh` present and parse, `bin/flash_tool` present, `main.sh` calls `card_update.sh` before the sensor driver: else *image would lose the card update*); round trip: every staged file, link and directory is in the image unchanged and the entry counts match; payload files match their MD5SUMS. Then frees the stage and saves a copy to `ak_setup/build/app.squashfs` (+ `.md5`). |
| 5 | flash | Image still matches its MD5, watchdog feeder alive, nothing running from `/usr` (else killed). `flash_tool` (the proven `086bd8c1` from the payload) → `/dev/mtd7`, up to 3 tries, each checked with an independent `md5sum /dev/mtd7`. `@dirty 1` before the first write, `@dirty 0` once verified. |
| 6 | settings | setupd writes `/etc/config/wpa_supplicant.conf`, `shadow`, `ak_setup.conf` (§3.3); CONFIG is jffs2 and not touched by the flash. Only after a verified flash. |
| 7 | finish | Rename `_ht_ap_mode.conf` → `.done`, last log line, sync, unmount the card, `reboot -f`; if that is ignored for 10 s, SIGKILL the feeder so the hardware watchdog resets the board (~7 s). |

**Why the unit's files come from the mounted `/usr`, not from unpacking the backup:** the
mounted `/usr` *is* the APP partition (its bytes are what was just backed up and verified as
`mtdblock7.bin`), so the content is the same either way. Copying needs no xz support in our
squashfs-tools (stock APP is xz), no ~6 MB unpacked copy in RAM next to the stage, and no extra
step; the verify step then checks the result against `/usr` itself. (On a unit that already runs
an earlier install it copies that install's per-unit files, which are the unit's own too.)

**mksquashfs on 45 MB of RAM**: unpatched mksquashfs 4.6 refuses to run below 64 MB of physical
memory (`SQUASHFS_LOWMEM`, "requires more physical memory than is available"). The build lowers
that floor to 16 MB, and `setup.sh` passes `-mem 8M`. The image holds ~8 MB of files, so its
caches never get near that.

**Failure handling.** A failing step stops the run; the page shows the error, the log opens,
and the buttons that apply appear:
- **Retry** reruns from the failed step (earlier steps are kept; after a failed flash the
  verified image is still in RAM).
- **Restore stock firmware** (when a verified/kept backup exists): checks
  `original_firmware/mtdblock7.bin` against `MD5SUMS`, its squashfs magic and that it
  loop-mounts with `sbin/main.sh` (the module comparison is skipped: `/usr` may be the
  half-written partition), then flashes it the same way. The flag file stays, so setup starts
  again on the next boot unless the card is removed.
- **Restart camera**, refused while the APP partition is partly written (`@dirty`).
- **Back up only** (also the only choice on an unsupported unit): step 1, then done.

Restoring stock from **our clean image** (outside setup mode) is the SD update hook:
`original_firmware/mtdblock7.bin` as `ak_update/app.squashfs` + its MD5 (§3.6 item 7; T8a).

### 3.5 Not re-running on every boot

- The flag file is renamed only after a verified flash and saved settings. With no
  `/_ht_ap_mode.conf`, the hook does nothing (stock) and the clean image never looks at it.
- A leftover `/hostapd` without the flag does nothing (it is only copied when the flag exists).
- To run setup again on a stock camera: rename `.done` back.
- The flag's content is also copied by stock into `/etc/config/hostapd.conf` on every hook run
  (so the setup AP password ends up in CONFIG; harmless, only the AP path reads it).

### 3.6 The clean APP image

ROOTFS (not reflashed) mounts APP on `/usr` and runs `/usr/sbin/main.sh`. That is the only fixed
entry point, so the clean image replaces the whole stock init chain behind it with one script.

**Our `main.sh` does, in order:**
1. Start feeding `/dev/watchdog` (small loop, or a tiny static helper) before anything slow.
2. Bounded logging (`syslogd` with a size cap, `klogd`).
3. Load drivers: the stock `main.sh` module list minus unused ones (motor, NPU, eth if
   `net_mode=0`), then `sensor_driver.sh`, then the WiFi stack (`cfg80211`, USB, atbm), with the
   chip's power/reset GPIOs from `_ht_hw_settings.ini`.
4. WiFi: `wpa_supplicant` with `/etc/config/wpa_supplicant.conf` + `udhcpc`, retried, no
   factory-file gate.
5. Telnet/FTP only if enabled in `/etc/config/ak_setup.conf`. The root password is whatever
   is in `/etc/config/shadow` (written by setup); nothing copies over it.
6. Run `ak_rtsp` in a respawn loop (replaces vendor `watchdog` + `msgserver` + `cmdserver`).
7. Our own SD hook for updates/recovery: **implemented** as `tools/clean_app/sd_update.sh`
   (2026-10-30, hardware-tested, see the results below). `main.sh` runs it right after the SD and loop drivers
   load, before the sensor/WiFi/`ak_rtsp`, when the card has an `/ak_update/` folder:
   - `wpa_supplicant.conf`, `ak_setup.conf` → installed to `/etc/config/` (WiFi/settings recovery)
   - empty `reset_password` → root password back to `admin` (busybox `mkpasswd -m md5`)
   - empty `reset_rtsp` → `rtsp_user=`/`rtsp_ha1=` removed from `ak_setup.conf`: stream without
     password again (for a lost stream password). Not hardware-tested yet.
   - empty `reset_tuning` → `/etc/config/ak_rtsp_tune.conf` removed: image/audio tuning back to
     the defaults (for a saved tuning that makes the picture unusable). Not hardware-tested yet.
   - `app.squashfs` + `app.squashfs.md5` → flash APP. Checks first: exact size, MD5, loop-mounts
     it, requires `sbin/main.sh`, and every kernel module it shares with the running `/usr` must
     be byte-identical (other hardware revision → rejected; `force` skips only this check).
     `check_only` runs all checks and stops. Restoring stock = the unit's
     `original_firmware/mtdblock7.bin` as `app.squashfs`.
   - Each item is renamed `.done`/`.failed`; log in `ak_update/update.log` (synced per line).
   - It runs from `/tmp` with only ROOTFS tools (`md5sum`/`cut`/`cmp` are linked from ROOTFS
     busybox into `/tmp`), because flashing overwrites `/usr` and its applet links. The running
     watchdog feeder only uses ash builtins + ROOTFS `/bin/sleep`, so it keeps feeding (checked
     on the camera: `printf`/`echo` builtins, `sleep is /bin/sleep`).
   - After a verified flash: `reboot -f`; if the board ignores it, it stops the watchdog feeder
     so the hardware watchdog resets the board. A failed flash (3 tries) does not reboot: LED
     error blink, feeder alive, recover over UART.
   - `flash_tool` is in the image (`/usr/bin/flash_tool`, the proven `086bd8c1` binary).
   The same folder could later trigger the AP setup mode on an installed camera (§3.8, proposed).

   **Hardware results (2026-10-30):**
   - `check_only` dry run on the live system: MD5 checked, image loop-mounted, all checks
     passed, nothing flashed.
   - Negative tests: a wrong MD5 → rejected; an image with one byte changed in `ak_isp.ko` →
     "module ak_isp.ko differs from this unit's (other hardware revision?)". Both renamed
     `.failed`, nothing flashed.
   - The hook at boot with no image: runs at ~3.1 s uptime, logs "no app.squashfs", unmounts.
   - Two real updates from the card (`3a8ef693` re-flashed, then `edd036d2` with a changed
     updater): flash takes ~14 s at boot (uptime 3 → 17.7 s), 0/1280 chunks retried,
     `/dev/mtd7` verified, files renamed `.done`, reboot, and the next boot doesn't re-run.
     About 40 s from reboot to the camera back on WiFi.
   - Hardware watchdog: killing the feeder resets the board after **~7 s**, so it is a
     dependable reboot path.
   - Restore of stock via `mtdblock7.bin` as `app.squashfs`: works (T8a, and before every
     setup re-run). `reset_password`: works (2026-10-30, with the passwd fix).
   - Not yet tested: the `wpa_supplicant.conf`/`ak_setup.conf` items, a flash failure, and
     whether `reboot -f` itself works (the fixed updater now logs it when it falls back).

**Contents:**

| Kept | Dropped |
|---|---|
| per-unit files (§2) | `anyka_ipc`, `rtspserver`, `nvtservice`, `system_upgrade` |
| `bin/ak_rtsp`, our `main.sh`, `hostapd`, `setupd` | vendor `watchdog`, `msgserver`, `cmdserver` |
| stock `wpa_supplicant` (or our own static build from the same hostapd tree) | `service.sh`, `ethernet.sh`, `tf_update.sh`, `update_tmp.sh`, `drop_caches.sh`, LED/recover scripts |
| busybox links | Tuya/pairing sounds (`share/*.mp3`), NPU model, `_ht_process.ini`, `_ht_sw_settings.ini`, `shadow`, fonts |

Open details: which stock libraries in `lib/` anything we keep still needs (our binaries are
static); whether `ak_rtsp` relies on anything `anyka_ipc`'s environment set up (it already runs
without `anyka_ipc` today, but under the vendor `watchdog`); and the CONFIG partition's Tuya files
(`tuya_*.db`), which can stay untouched (harmless) or be removed as an option after the backup.

Later: RTSP credentials from `/etc/config/ak_setup.conf` (issue #6).

### 3.7 Progress reporting

1. **Setup page**: per step state, percentage (backup: bytes read; build: mksquashfs
   `-percentage`; flash: flash_tool's erase ≈ first 10 %, write the rest), the step's last
   message, errors, and the last 60 log lines. Polled every 1 s while busy. The phone stays
   connected throughout: hostapd, udhcpd and setupd run from `/tmp`.
2. **LED** patterns (§3.3).
3. **`ak_setup/setup.log`** on the card, `[uptime] message`, fsync'd per line: the entry script,
   setupd and every step. When the card is unmounted for the restart, the last lines go to
   `/tmp/ak_setup/setup.log` instead (after the flag has been renamed and logged on the card).
4. Sound: not in v1.

### 3.8 Proposed: `ak_update/setup_mode` in our own SD hook

So that an installed camera (running the clean image) can be re-set-up from a phone, e.g.
new WiFi or a lost password, with no UART or telnet: `main.sh` would check for
`/mnt/ak_update/setup_mode` and `/mnt/ak_setup/` right after the WiFi driver loads, and then
run the card's entry flow instead of `net_keepalive` and `ak_rtsp`. Differences from stock:
nothing to stub; main.sh's feeder already holds `/dev/watchdog`, so the entry script must use it
(`AKS_WDT_PID=/tmp/wdt_feeder.pid`) and not start its own; `/usr` is the clean image, whose
per-unit files are the unit's own. Finish renames `setup_mode` to `.done`. This needs a
`main.sh` change and a newly flashed image, so it is **not implemented yet**: proposed after T8b
passes, as its own small change.

## 4. Hardware tests (each needs the owner's OK)

| # | Test | Why / result |
|---|---|---|
| T1 ✅ | Our hostapd on hardware: SSID visible, phone joins, gets a DHCP lease from `udhcpd`. **Can't run in the foreground over WiFi telnet** (the old `test_hostapd.sh` way): turning `wlan0` into an AP drops the telnet session and the RTSP stream. Run it on UART, or as a detached, time-limited script that logs to the card and then restores STA mode by itself | **Passed 2026-10-30** (`t1_ap_test.sh`, 300 s): `AP-ENABLED` 7 s after start, a phone joined (WPA2 4-way handshake completed), got `172.14.10.10` from busybox udhcpd and stayed associated for the whole window. hostapd's "read entropy from /dev/random" caused no rejected handshake. Afterwards STA came back with the same IP on the first try, without a driver reload; RTSP 15.2 fps, no oops/div0. (`dumpleases` showed nothing because udhcpd only writes its lease file periodically; cosmetic.) |
| T6 ✅ | Clean image boots: build it on the PC from this unit's dump, flash over telnet like today, check watchdog feeding, WiFi, RTSP, telnet/FTP toggles, our SD hook | **Passed 2026-10-30**: `ak_rtsp_clean_20261030_005722` (MD5 `f47d1a6d…`) flashed with `install_with_flash_tool.sh`. Boot clean on UART; only our processes run (no vendor watchdog/msgserver/cmdserver/anyka_ipc); WiFi up, telnet root/admin, ftpd running; RTSP 15.2 fps / ~1.48 Mbps; 0 div0, no oops; owner confirmed video and two-way audio on the Synology/go2rtc setup. Multi-minute watchdog stability: see §6. |
| T7 ✅ | **setupd dry run on the clean image** (`t7_setupd_dry_run.sh`, detached, 600 s): AP `LSC-Setup-test`, setupd with `AKS_DRYRUN=1`, card mounted **read-only**, settings to `/tmp`. The phone joins, the page opens (captive portal or `http://172.14.10.1/`), Install runs detect → backup (checks the card's existing backup) → unit → **build on the camera** → verify → (flash, settings target, flag, reboot skipped). After the AP window: STA back by itself, and the built image is compared file for file with the running APP. | **Passed 2026-10-30** (600 s, ak_rtsp kept running): the owner's phone joined, got 172.14.10.10, entered the settings and the page showed all 7 steps green. detect: supported (kernel, gc20c3, 8 partitions); backup: the card's backup matches this camera (would add MD5SUMS); unit: 214 entries, 7,920 KB staged; build on the camera **32 s** (squashfs 2,969,600 B, same as the PC run); verify 4 s (loop mount, module check, round trip); settings written to the test folder (hex SSID). Afterwards STA came back by itself on the first try, ak_rtsp PID unchanged, 0 oops/div0, and **the on-camera image equals the running APP file for file (214 entries)**, MD5 `24e8eaf2…` (differs from edd036d2 only by timestamps). **RAM: lowest MemAvailable 4.3 MB** during the build (stage ~8 MB + image in tmpfs, plus mksquashfs, with ak_rtsp running); in real setup mode neither ak_rtsp nor anyka_ipc runs, so there is more headroom, but this is the tightest point. Logs: `private/setup_mode_t7_20261030/`. |
| T8a ✅ | **Restore stock through our SD hook**: `original_firmware/mtdblock7.bin` → `ak_update/app.squashfs` + `.md5` (the dump's MD5), power cycle | **Passed 2026-10-30.** The card's `mtdblock7.bin` = the PC dump (`edbcdd50…`); `check_only` run live first: all checks passed (stock's modules = the clean image's). Then reset via the watchdog: at boot the hook checked the MD5 (3.1 s), flashed (4.6 → 18.9 s, 0/1280 chunks retried), verified `/dev/mtd7`, renamed the files `.done` and rebooted; stock up on WiFi ~50 s after the reset. `/dev/mtd7` = `edbcdd50…`, vendor watchdog/cmdserver/msgserver/anyka_ipc running, stock reset `/etc/config/shadow` from `/usr/local/shadow` (root/admin). |
| T8b ✅ | **The real thing from stock**: card from `make_card.sh` (own AP password), power cycle. The hook runs, stubs, feeder, AP, page; Install with real settings | **Passed 2026-10-30, with one bug found.** Stock booted, the hook started the AP, the owner's phone used the page; backup kept + MD5SUMS added, on-camera build, verify, flash 138.8 → 158.3 s (0/1280 retries, `/dev/mtd7` verified = `41e11ad1…` = `ak_setup/build/app.squashfs`), settings written, flag `.done`, reboot; the clean image came up on the home WiFi ~3 min after the reset (ak_rtsp, telnet, FTP; 0 oops/div0). Covers the old T2/T3/T5; the vendor watchdog never started (T4). **Bug:** the new root password didn't work, the old one did: this unit's `/etc/config/passwd` has root's hash inline (`root:$1$…:`, the factory CONFIG has `root:x:`), and busybox login then never reads shadow. Fixed in setupd and `sd_update.sh` (root's passwd field set to `x`, §3.3). **Re-run 2026-10-30 with the fix and the sounds** (restore to stock via ak_update, then setup, from one reset): passwd rewritten to `root:x`, the new password works and the old one doesn't; both flashes 0/1280 retries; `/dev/mtd7` = `2f55bd2f…` = the card's build; ~2 min from stock boot to restart. |

| T9 ✅ | **A second, factory-fresh camera of another hardware revision** (3215672.1, vendor firmware 6.2802.50.115, kernel `#5 Tue Sep 23 2025`; the first unit is 3215672.2, 6.2802.61.133, `#1 Fri Nov 14 2025`), no UART | **Passed 2026-10-30.** First run: detect said *backup only* (untested kernel), and the backup-only run saved all 8 partitions (verified, 2 s). Offline comparison of the two units: same sensor and sensor driver version, byte-identical WiFi and audio drivers, older ISP driver and encoder library (AKV V1.1.10 vs V1.1.12), every ioctl number ak_rtsp uses present in both; the IR LED is a DTB LED (`irled`) on GPIO 70 on the new unit. Second run with `ak_setup/allow_untested`: build, verify, flash 0/1280 retries, settings, restart. **The clean image runs on it:** joined WiFi, router reverse name `IPC-frontdoor`, AE converging (lum 56), IR-cut switching, **RTSP 15.2 fps / ~1.43 Mbps**, microphone audio on the L16 track, 0 oops/div0 in dmesg. This is the issue #2 approach (each unit builds its image from its own drivers) working on a second revision. |

Watchdog single-open can also be confirmed directly on the clean image (optional, harmless):
`exec 4>/dev/watchdog` from telnet while main.sh's feeder holds it should fail with
"Device or resource busy".

## 5. Open questions

1. ~~Settings for v1~~ WiFi + root password + telnet/FTP + device name + stream login
   (implemented; the stream login is emulated-tested only). Static IP: later.
2. ~~Stop the stock main app right away or before flashing?~~ It never starts (§3.2 stubs).
3. ~~Rebuild hostapd reproducibly in the repo~~ Done (§1.4).
4. ~~Captive-portal DNS?~~ Implemented (§3.3); in T7 the owner's phone joined, used the page and
   stayed connected for the whole run. (Whether the page popped up by itself: not noted.) Fallback: drop the
   `router`/`dns` options from `ak_setup/udhcpd.conf` (T1 setup, phones stayed joined) and
   browse to `http://172.14.10.1/` by hand.
5. `ak_update/setup_mode` for installed cameras (§3.8): after T8b?

---

## 6. T6 notes: the clean image as built (2026-10-30, PC side only)

Built by `tools/clean_app/build_clean_app.sh` from this unit's stock APP dump +
`ak_rtsp` `f493fd8c` (ee39da6): `ak_rtsp_clean_20261030_005722.squashfs`, MD5
`f47d1a6deb259e7133f68dec122736da`, 2,564,096 B of squashfs + 0xFF pad = 5,242,880 B.
**Not flashed yet.** Differences from §3.6 and things learned:

- **The stock APP is xz**, our flashed images are gzip, and the kernel boots both. The clean
  image uses gzip/128 K like every image flashed so far.
- **Hardware watchdog (disassembly of `/usr/bin/watchdog`):** opens `/dev/watchdog` `O_RDWR`,
  never sets a timeout (driver default), and sends `WDIOC_KEEPALIVE` every 1000 ms from its main
  loop, without any condition. SIGUSR2 only stops the *process* checks (`stopSoftWatchdog`);
  the hardware keepalive continues, so `killall -12 watchdog` (stock updater, setup mode) is
  safe. `main.sh` replaces it with a shell loop that holds the fd and writes `1` every second,
  never `V`. Busybox's `watchdog` applet isn't used: it sets its own timeout and writes `V` on
  fatal signals.
- Nothing `ak_rtsp` needs came from the vendor chain beyond what `main.sh` now does itself:
  modules in stock order, `sensor_driver.sh` (creates `/tmp/sensor_isp.conf`), and WiFi.
  `msgserver`, `cmdserver` and `/tmp/systemmsg` were only for the vendor processes. `ak_rtsp`
  ignores SIGPIPE itself (the vendor watchdog also set it to ignored, and children inherit that).
- Also dropped beyond the §3.6 table: APP `lib/` (libcommon, libssl, libcharset; only vendor
  binaries use them; `wpa_supplicant` needs just ROOTFS uClibc), `ak_tsensor.ko` (never loaded),
  `rf`, `cli`, `mkfs.exfat`, the OSD font and the NPU model.
- **Not in T6:** the SD-card hook (§3.6 step 7). Recovery is telnet, or UART + `restore.sh`.
- **Password:** with no copying, the login is whatever `/etc/config/shadow` holds at flash time.
  On this unit today's patched `service.sh` copies `/usr/local/shadow` there on every boot, so
  it should be the working `root/admin`. Check before flashing (below). The old CONFIG dump's
  root hash differs from the APP seed, so don't assume it for other units.
- The `drop_caches` loop is gone. If memory fragmentation ever makes `ak_rtsp` restarts fail
  after long uptimes, that is the first thing to look at (`min_free_kbytes=2048` is kept).

---

## 7. Building and testing the setup card (2026-10-30)

### 7.1 Tools (WSL)

```sh
bash tools/setup_mode/build_hostapd.sh        # hostapd 2.11 + hostapd_cli (also downloads zig 0.16.0)
bash tools/setup_mode/build_setup_tools.sh    # mksquashfs (squashfs-tools 4.6.1 + zlib 1.3.1) + setupd
```

All pinned by SHA-256, static, `arm-linux-musleabi -mcpu=arm926ej_s`, with the ARMv5 `__sync_*`
stubs from `arm_atomics_kuser.c`. mksquashfs is gzip-only, no xattrs, `SQUASHFS_LOWMEM` 64 → 16
(§3.4). Two builds gave identical binaries (mksquashfs 674,792 B `71b36c94…`).

### 7.2 The card

```sh
FLASH_TOOL=private/tools/flash_tool_086bd8c1 bash tools/setup_mode/make_card.sh AK_RTSP OUT_DIR
```

Lays out §3.1, writes both MD5SUMS, and checks: shell syntax (sh and busybox sh), LF only,
`#!/bin/sh`, flag file < 1 KB, **no `.bin` in the root**, every binary a static 32-bit ARM
ELF. Copy `OUT_DIR`'s contents to the card root and set `wpa_passphrase=` in `_ht_ap_mode.conf`.
With ak_rtsp `f493fd8c` and flash_tool `086bd8c1`, the payload is byte-identical to the four
non-stock files of edd036d2 (the image on this camera now).

`tools/clean_app/assemble_app.sh` is the one file list for both builds (POSIX sh, no `tr` or
`find -lname`, which the camera lacks); `build_clean_app.sh` now calls it. Checked: from the
stock dump it rebuilds edd036d2's tree exactly (214 entries: contents, modes, link targets;
under dash and busybox ash), the same from edd036d2's own tree (what the camera's `/usr` is now),
and a full `build_clean_app.sh` run gives the same per-file MD5 list as edd036d2's manifest.

### 7.3 Emulated end-to-end test (`test_setupd_local.sh`)

`wsl -u root bash tools/setup_mode/test_setupd_local.sh CARD_DIR` runs the real ARM setupd and
mksquashfs under qemu-arm `-cpu arm926` (ARMv6+ instructions would trap) and `setup.sh` under
busybox ash, against this unit's stock dump as the "camera" (mtdblock files as MTD, its APP as
`/usr`, its CONFIG shadow). flash_tool and reboot are fakes. **64/64 pass (2026-10-30)** (47 before the passwd and sound checks, 57 before the stream-login checks):

- detect: untested kernel → backup only with the reason; install refused; `allow_untested`
  works; missing WiFi driver → backup only. Bad form input rejected (password mismatch, short PSK).
- page served; captive `302` for a foreign Host; DNS A → our IP, AAAA → empty NOERROR.
- full install: backup = the dump, `MD5SUMS` verifies; progress percentages for backup, build,
  verify and flash; image 5,242,880 B, gzip/128 K, **contents identical to edd036d2** (modes
  differ only in g+w: stock has 775/664, the PC build's non-root unsquashfs applied umask 022;
  harmless, all root-owned); mtd7 = the built image; hex SSID + quoted PSK with `"`, `#`, `\`;
  root hash verifies, other shadow lines kept; `telnet=1 ftp=0`; flag renamed; no password
  in any log.
- failing flash → stops with APP dirty, settings not written, restart refused; Restore → mtd7 =
  stock, flag kept. Failing flash → Retry resumes at the flash step and finishes.
- an old backup without MD5SUMS (like this card's) is kept and gets MD5SUMS; another unit's
  backup (one changed byte in KERNEL) is moved to `.old1` and a fresh one written.
- `setupd pad`, and the stub exits 0 when run as `/usr/bin/watchdog`.
- passwd with root's hash inline (like this unit) → `root:x:`, other lines kept.
- sounds (`AKS_PCM=FILE` captures the samples): written during a run, peak ≤ 0.2, exact
  durations, `AKS_SOUND=0` and the page toggle mute them, unknown names rejected.
- device name: `IPC-<name>` written to `ak_setup.conf`, `_` and a leading `-` refused.

**Hardware, last run (2026-10-30)**, the same one-reset flow (restore stock via ak_update, then setup)
with the device name and the flash tick: the router resolves the camera as `IPC-hallway`, the
hostname/prompt is `IPC-hallway`, udhcpc sends it; flash with `flashtick` playing: **0/1280
retries**, 20 s as before; `/dev/mtd7` = `d05dfa86…` = the card's build. Then `ak_update/reset_password`
(first time on hardware): `root password reset to admin` at 3.1 s, `passwd` kept `root:x`, renamed `.done`.

Bugs the test found and fixed: the "nothing runs from /usr" preflight matched the literal
`/usr` and SIGKILLed everything on the host (it now uses the APP mount path and never touches
PID 1, itself or its parent); busybox ash runs its own `reboot` applet ahead of `PATH`, so tests
override it by absolute path (`AKS_REBOOT`). Not covered here: the entry script (`/hostapd`),
the watchdog feeder and the LED (they need the camera; T7/T8b).

### 7.4 On-camera dry run

`tools/setup_mode/t7_setupd_dry_run.sh` (T7 in §4). Upload `setupd hostapd_real mksquashfs
setup.sh assemble_app.sh udhcpd.conf` and the script to `/tmp/ak_setup/` (RAM only), start it
detached; results in `/tmp/ak_setup/t7.log` and `setup.log`.
