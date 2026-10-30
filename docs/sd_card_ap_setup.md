# SD-Card Setup Mode (AP + Phone Setup Page) — Findings & Design

> **Status: DESIGN ONLY (2026-10-30).** Nothing here is built or hardware-tested yet. The
> findings in §1 are from reading the stock firmware and our patched APP; the hardware tests
> in §4 still have to be run before any of it is relied on.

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
  stops the vendor chain) must keep feeding `/dev/watchdog`, or stop it cleanly. Stock's own
  updater uses `killall -12 watchdog` before flashing (T4).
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
- Stock's own updater (`update_tmp.sh`) stops the watchdog with `killall -12 watchdog` and then
  kills `anyka_ipc` before it flashes, which suggests that is a safe way to stop it (to verify, §4).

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

## 3. Proposed design

### 3.1 What goes on the card

```
/_ht_ap_mode.conf          flag + hostapd config (< 1 KB): ssid=, wpa_passphrase=, channel=
/hostapd                   entry script (LF, #!/bin/sh) -- the hook runs this
/ak_setup/
    hostapd_real           static hostapd 2.11 (+ libnl-tiny), rebuilt reproducibly in-repo
    setupd                 static web + DNS server (zig cc, like ak_rtsp), see 3.3
    flash_tool             existing erase/write/verify tool (src/ak_rtsp/flash_tool.c)
    mksquashfs             static squashfs-tools build (gzip) to assemble the image on the camera
    udhcpd.conf            172.14.10.10-.50, router + DNS = 172.14.10.1
    payload.tar            our side of the clean APP (§3.6) + MD5SUMS, same for every unit
    setup.log              written by the camera (progress + errors)
/original_firmware/        backup is written here (restore.sh already expects this path)
```

`_ht_ap_mode.conf` doubling as the hostapd config means the user only edits one small text file
(AP name and password). Release zips ship it with a placeholder password the user must change;
the entry script refuses passwords shorter than 8 characters (WPA2 minimum) and the default one.

### 3.2 The entry script (`/hostapd`)

Runs inside `wifi_driver.sh`, so it does only the quick parts and backgrounds the rest:

1. Lock: if `/tmp/ak_setup/pid` names a live process, just make sure `hostapd_real` runs and exit 0
   (covers the 3-try loop and its `killall hostapd`).
2. `mkdir /tmp/sd && mount --bind /mnt /tmp/sd`, so the card stays reachable after `service.sh`
   runs `umount -l /mnt`. Open `/tmp/sd/ak_setup/setup.log`.
3. Copy `hostapd_real`, `setupd`, `flash_tool` and `udhcpd.conf` to `/tmp/ak_setup/` (run from RAM,
   not from the card).
4. Replace stock's `udhcpd` (its range includes the camera's own IP) with ours.
5. Start `hostapd_real -B /etc/config/hostapd.conf` (the copy of the flag file).
6. `setsid` the supervisor (the rest of the script) and return 0, so boot continues.
7. Supervisor: once `/usr/bin/watchdog` appears, stop it like stock's updater
   (`killall -12 watchdog`), then kill `anyka_ipc` and the rest of the vendor chain.
   Setup mode has no camera function. This frees RAM and stops the main app from touching
   `wlan0` or `telnetd`. Start `setupd`. LED: slow blink = "waiting for phone".

### 3.3 The setup page (`setupd`)

A small static C program (same `zig cc -target arm-linux-musleabi -static` toolchain), because
busybox has no `httpd` and parsing form POSTs in shell is fragile for passwords:

- **HTTP on :80**: one page and a `/status` JSON endpoint the page polls.
- **DNS on :53** that answers every name with `172.14.10.1`, plus redirects for the phone OS
  captive-portal probes (`/generate_204`, `/hotspot-detect.html`, …), so the page opens by itself
  when the phone joins. Fallback: browse to `http://172.14.10.1/`.
- Form fields (v1):
  - home WiFi SSID + password (optional scan list from `iwlist wlan0 scan`, if it works while in
    AP mode; manual entry always available);
  - root password for telnet/FTP (stored as an MD5-crypt hash made with busybox `mkpasswd`, run
    with the password on stdin, never on a command line or through a shell);
  - checkboxes: enable telnet, enable FTP;
  - reserved for later: RTSP user/password (issue #6), hostname, static IP.
- Shows: what was detected (kernel, sensor, module set; or "unsupported unit → backup only"),
  and whether a backup already exists.
- Input checks: SSID 1–32 bytes, WPA password 8–63 printable ASCII; reject `"`, `\` and newlines
  in anything written into `wpa_supplicant.conf`.

### 3.4 What happens after "Install"

| Step | Action | LED |
|---|---|---|
| 1 | Write `/etc/config/wpa_supplicant.conf` and `/etc/config/ak_setup.conf` (CONFIG jffs2: survives the APP flash) and `sync` | fast blink |
| 2 | If `/tmp/sd/original_firmware/` has no complete backup: dump `mtdblock0..7` there + `MD5SUMS`, `sync`, re-read and verify | fast blink |
| 3 | Check `payload.tar` against its MD5SUMS; stage per-unit files from `/usr` + payload in `/tmp`; `mksquashfs`; pad to 5,242,880 bytes; loop-mount and verify (§2) | fast blink |
| 4 | `flash_tool <image> /dev/mtd7` (erase/write/read-back per 4 KB, with retries), then an independent `md5sum /dev/mtd7` | very fast blink |
| 5 | Success: rename `/_ht_ap_mode.conf` → `/_ht_ap_mode.conf.done` on the card, write `setup.log`, `sync`, unmount | solid on |
| 6 | `reboot -f`; the page says to unplug/replug if the camera doesn't come back within ~1 min | — |

Failure at step 4: **no reboot**. The flag stays, the page and the log show the error, and "retry"
and "restore stock APP" (same flash path, using the backup) buttons appear. The LED shows a
distinct error pattern (red blink).

From step 4 on, nothing is run from `/usr` (it is being overwritten). Everything runs from
`/tmp` or `/bin`, and the LED runs on the kernel timer.

"Save settings only" (no image, or the user doesn't want to flash): steps 1, 5, 6.

### 3.5 Not re-running on every boot

- The flag file is renamed only after a verified flash (or a settings-only save). With no
  `/_ht_ap_mode.conf`, the hook does nothing and the camera boots normally on the home WiFi.
- A leftover `/hostapd` without the flag does nothing (it is only copied when the flag exists).
- To run setup again later (new image, changed password): rename `.done` back.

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
   Later the same folder can trigger the AP setup mode, once `setupd` exists.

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
   - Not yet tested: the settings items (`wpa_supplicant.conf`, `ak_setup.conf`,
     `reset_password`), a restore of stock via `mtdblock7.bin`, a flash failure, and whether
     `reboot -f` itself works (the fixed updater now logs it when it falls back).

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

1. **Setup page** (`/status`): step, percentage from `flash_tool`'s chunk counter, errors.
   The phone stays connected throughout, because `hostapd_real` and `setupd` run from `/tmp`.
2. **LED** patterns (state LED via sysfs `timer` trigger), as in the table above.
3. **`/ak_setup/setup.log`** on the card, `sync`ed after every line, for reading on the PC
   afterwards.
4. Sound: not in v1. If added later, keep it to a short soft chime at low volume.

---

## 4. Hardware tests needed before building on this (each needs the owner's OK)

| # | Test | Why |
|---|---|---|
| T1 ✅ | Our hostapd on hardware: SSID visible, phone joins, gets a DHCP lease from `udhcpd`. **Can't run in the foreground over WiFi telnet** (the old `test_hostapd.sh` way): turning `wlan0` into an AP drops the telnet session and the RTSP stream. Run it on UART, or as a detached, time-limited script that logs to the card and then restores STA mode by itself | **Passed 2026-10-30** (`t1_ap_test.sh`, 300 s): `AP-ENABLED` 7 s after start, a phone joined (WPA2 4-way handshake completed), got `172.14.10.10` from busybox udhcpd and stayed associated for the whole window. hostapd's "read entropy from /dev/random" caused no rejected handshake. Afterwards STA came back with the same IP on the first try, without a driver reload; RTSP 15.2 fps, no oops/div0. (`dumpleases` showed nothing because udhcpd only writes its lease file periodically; cosmetic.) |
| T2 | Hook end-to-end with a trivial `/hostapd` that only logs to the card and starts `hostapd_real` | proves exec, timing, the 3-try loop, and the camera still booting |
| T3 | Bind mount at `/tmp/sd` survives `service.sh`'s `umount -l /mnt` | card access after the hook |
| T4 | `killall -12 watchdog` + killing the main app: no reset for 5 min | safe to stop before flashing |
| T5 | `reboot -f` from setup mode reboots reliably | "software reboot is unreliable" note; otherwise the page asks for a replug |
| T6 ✅ | Clean image boots: build it on the PC from this unit's dump, flash over telnet like today, check watchdog feeding, WiFi, RTSP, telnet/FTP toggles, our SD hook | **Passed 2026-10-30**: `ak_rtsp_clean_20261030_005722` (MD5 `f47d1a6d…`) flashed with `install_with_flash_tool.sh`. Boot clean on UART; only our processes run (no vendor watchdog/msgserver/cmdserver/anyka_ipc); WiFi up, telnet root/admin, ftpd running; RTSP 15.2 fps / ~1.48 Mbps; 0 div0, no oops; owner confirmed video and two-way audio on the Synology/go2rtc setup. Multi-minute watchdog stability: see §6. |
| T7 | `mksquashfs` on the camera: build from the running `/usr` + payload, loop-mount, compare with the PC-built image of T6 (no flashing) | proves the on-camera build |
| T8 | Full flow from stock (after `restore.sh`), with `anyka_ipc` present | the real first-install case; stock's main app behaviour in AP mode is unknown |

## 5. Open questions

1. Settings for v1: WiFi + root password + telnet/FTP toggles enough, or also RTSP auth,
   hostname, static IP?
2. Should setup mode stop the stock main app right away (proposed), or only right before flashing?
3. ~~Rebuild hostapd reproducibly in the repo~~ Done (§1.4).
4. Captive-portal DNS in `setupd` (page opens by itself), or only the plain `http://172.14.10.1/`?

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
