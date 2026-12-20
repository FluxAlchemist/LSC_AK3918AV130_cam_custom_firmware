# Install and update UX: one release, built on the camera — design

Date: 2026-12-20. Status: design, agreed in conversation; not built.

## Why

The project is meant to be used by people who find it on GitHub and own one of these
cameras, without WSL, a cross-compiler or the maintainer's private vendor dumps. Two flows
are clunky today:

- **First setup:** the WiFi name and password are typed by hand on the setup page and
  saved unchecked. A wrong character only shows after the flash and restart, as a camera
  that never appears on the network (a lowercase `l` typed for a capital `I` in the network
  name cost three card round trips on 2026-12-20, found only via `camera_status.txt`).
- **Updates:** a separate, PC-driven flow. Someone has to build a different APP image per
  camera from that camera's own stock dump (`tools/clean_app/build_clean_app.sh`, under
  WSL, with `private/vendor_dump*/`), then carry it to the camera as
  `ak_update/app.squashfs`. A GitHub user can't do that.

## Goals

1. **One release package for every camera.** A GitHub release ships one `update.zip`. The
   same files are the setup card (on a stock camera) and the update (on one of ours).
2. **The camera builds its own image** from the drivers, sensor tuning and board config it
   already runs, for updates exactly as for setup. No per-unit PC builds, no vendor dumps.
3. **Two ways to apply an update, same code path:** (a) on the card at boot, (b) uploaded on
   the camera's web page.
4. **Setup picks the WiFi from a list** of networks the camera can see, instead of typing
   the name.
5. **An installed camera that can't join its WiFi becomes reachable again on its own**: it
   brings its setup access point back up and the web page says what went wrong and lets the
   user fix it. Covers typos at setup, and a new router or changed password years later.

## Non-goals

- The camera downloading updates from GitHub by itself (option 3 in the conversation). It
  needs internet access, which some users deliberately don't give cameras. Can come later on
  top of the web upload.
- Signed releases. Integrity is checked (checksums); authenticity is not. The web upload sits
  behind the root login. Forks must be able to build and install their own packages.
- Changing what the image contains or how it boots (kernel, ROOTFS, DTB, U-Boot stay
  untouched; see the U-Boot SD-recovery note in the maintainer's notes for a later project).

## Anti-goals (would make this a failure even if it works)

- Shipping vendor firmware (stock dumps) in the repo, a release or on a card. It is
  proprietary and must never be redistributed.
- An update that can leave a camera unbootable without the card-based way back. The card
  path must keep working whatever the web path does.
- An update that silently changes settings: `/etc/config` (WiFi, passwords, tuning, TLS
  certificate) is never written by an update.
- A fallback access point that keeps a camera off its real network: when the home WiFi comes
  back (router rebooting slower than the camera after a power cut), the camera must rejoin.

## Constraints and facts (from the code and hardware tests)

- **Rebuilding from the running camera is sound.** The clean image keeps the unit's files
  byte-identical to stock (`build_clean_app.sh` compares every one with the dump), and
  `assemble_app.sh` already takes either a stock tree or the camera's mounted `/usr`.
  Hardware test T7 (`docs/sd_card_ap_setup.md` §6) ran the on-camera build as a dry run on
  an installed camera: the result equalled the running APP file for file (214 entries).
  The existing same-unit module check (`sd_update.sh`, `setup.sh verify`) keeps guarding it.
- **Hardware revisions differ** (kernel builds, drivers, DTB): that is why the image is
  always built from the unit's own files. Units met so far: 3215672.1, .2, .3.
- **Memory.** The on-camera build stages ~8 MB in tmpfs plus the 5 MB image, plus
  mksquashfs. MemAvailable is ~21–27 MB with ak_rtsp running; lowest seen during a build with
  ak_rtsp running was 4.3 MB (T7). The setup flow requires 16 MB free before staging.
  At boot (before ak_rtsp) there is room; during normal running ak_rtsp, live viewers and the
  web front must be stopped first.
- **Flashing APP overwrites `/usr`** while it is mounted: everything that runs during and
  after the write must live in `/tmp` and use only ROOTFS tools (as `sd_update.sh` and
  `setup.sh` already do).
- **Restart:** software `reboot` is unreliable on this board. The proven way is stopping the
  watchdog feeder (`/tmp/wdt_feeder.pid`), so the hardware watchdog resets the board.
- **Tools on the camera:** busybox `tar`/`gunzip` exist, `unzip` does not; `iwlist` and
  `wpa_cli` are in the image; there is no `iw` and no stock hostapd (we ship
  `hostapd_real`, 950 KB). The image uses ~3.1 MB of the 5 MB APP partition.
- **Setup-mode hook (stock firmware):** the card's `/hostapd` runs as root after the WiFi
  driver is loaded in AP mode and before the vendor daemons start (`docs/sd_card_ap_setup.md`
  §1). The camera can scan before it starts the access point.
- No firmware version exists today beyond ak_rtsp's build number.

## Approaches considered

**How an update reaches the camera**

1. *Drop on the card* — unzip the release onto the card, power-cycle; built and flashed at
   boot. Works with no network; the recovery path.
2. *Upload on the web page* — Settings → Update; the camera stops the stream, builds,
   flashes, restarts; the page shows progress.
3. *The camera checks GitHub* — needs internet; many moving parts.

**Picked: 1 and 2, same package and same builder.** 3 is a non-goal for now.

**Where the per-unit files come from**

1. *The running camera's own `/usr`* (picked): works for every revision, ships nothing
   proprietary, already proven (T7).
2. *Stock dumps of known revisions on the card*: rejected; proprietary, and refuses every
   revision not yet met.
3. *The card's `original_firmware/` backup*: only exists on the setup card of that unit;
   fine as an extra source in recovery, not as the main one.

**Catching a wrong WiFi at setup**

1. *Test join before installing* (drop the AP ~30 s, try, come back): rejected for now;
   phones rejoin slowly or not at all, and it does not help with later router changes.
2. *Pick from a scan list + fallback AP after install* (picked).

## The design

### 1. Release package (`update.zip`)

One zip per release whose contents are the card root, so "unzip onto the card" is the whole
instruction for both setup and update:

```
/_ht_ap_mode.conf.example   AP name/password template; renamed by the user for setup
/hostapd                    stock setup-mode entry (unchanged role)
/ak_setup/                  setupd, hostapd_real, mksquashfs, setup.sh, assemble_app.sh,
                            udhcpd.conf, MD5SUMS
/ak_setup/payload/          bin/ak_rtsp bin/webd bin/flash_tool bin/hostapd_real
                            sbin/main.sh sbin/sd_update.sh sbin/update.sh VERSION MD5SUMS
```

- `VERSION`: one line, the release tag (e.g. `2026.12.1`), also written into the image as
  `/usr/VERSION` and shown on the web page.
- Setup is no longer triggered by a ready-made `_ht_ap_mode.conf`. The release ships
  `_ht_ap_mode.conf.example`; the README says: for a new camera, copy it to
  `_ht_ap_mode.conf` and set your own password. (Reason: the same card must not put an
  installed camera's user through setup by accident, and the stock hook only fires on the
  real file name.) *Builder may choose a friendlier mechanism if it keeps that property.*
- Zip entries are **stored, not compressed**, so the camera can unpack the web upload with a
  tiny reader in webd (no zlib on the camera). ~6 MB; fine for a download. *Builder's call
  if a better format keeps "one file, works on the card and in the browser".*
- Built by one script on the PC (`tools/release/make_release.sh` or similar) from the built
  binaries; later possibly a GitHub Action.

### 2. Shared on-camera builder

Factor the build out of `setup.sh` (steps `unit`, `build`, `verify`, `flash`) into one script
used by setup, the card update and the web update, e.g. `sbin/update.sh` in the payload,
copied to `/tmp` before use. Inputs: payload directory, scratch directory, unit source
(`/usr`). Output lines in the existing `@msg/@pct/@error` protocol, so setupd's step runner
and the new web progress view can both show it.

**Keeping the card path alive.** The card update runs from the APP image being replaced
(ROOTFS only runs `/usr/sbin/main.sh`), so an image with a broken early boot leaves only UART.
Accepted as a residual risk, reduced by pre-flash gates on the *new* image (both paths):
`sh -n` on its `main.sh` and `sd_update.sh`, the card-update hook present in its `main.sh`
before the sensor/WiFi steps, `sbin/update.sh` and `bin/flash_tool` present. Every release
is tested on all three units through the card path before it is published.

Rules, same as today: payload MD5SUMS checked; enough free memory or stop; staged unit files
compared with `/usr`; image padded, loop-mounted, module check against the running
`/usr/modules`, every file round-trips; flash only with the watchdog feeder alive; flash
with `flash_tool` and verify the read-back; restart via the watchdog. `/etc/config` is never
touched. After the flash, `/usr` is gone: everything runs from `/tmp`.

Memory: staging copies `/usr`'s unit files into tmpfs (~8 MB). *Builder should measure on a
camera and, if needed, avoid the copy (e.g. have mksquashfs read the unit files from `/usr`
directly and overlay the payload).* The update stops ak_rtsp, webd's live viewers and the
TLS front before staging, and refuses with a clear message if memory is still short.

### 3. Update from the card

`main.sh` (boot, step 3b where `sd_update.sh` runs now): if the card has
`ak_setup/payload/VERSION` and it differs from `/usr/VERSION`, run the shared builder at
boot (before the sensor, WiFi and ak_rtsp start). Equal version: nothing happens, so leaving
the card in is harmless. Result written to the card (`ak_setup/update.log`, plus the existing
`camera_status.txt`), with the existing LED/tone patterns. `ak_update/` keeps working as
today for advanced use (restore stock, `wpa_supplicant.conf`, resets).

### 4. Update from the web page

webd: Settings → Update.

- Shows the running version; the user picks `update.zip`.
- Upload streams to `/tmp/update/` (or the card if one is mounted and RAM is short),
  unpacking only `ak_setup/payload/*`, checking MD5SUMS as it goes. webd's 4 KB body
  limit stays for every other endpoint.
- Page shows the new version and asks to confirm: "The stream stops for about a minute; the
  camera restarts on the new version; settings are kept."
- webd starts the shared builder detached (setsid, from `/tmp`), streams its progress to the
  page, and the page reconnects after the restart and shows the new version.
- Refusals are specific: wrong package, damaged file, not enough memory (insert a card),
  module mismatch (wrong revision — should not happen with self-sourcing).

**Unknown hardware.** `setup.sh`'s `KNOWN_KERNELS` lists the three kernel builds met so far
(3215672.1 `#5 Tue Sep 23 11:23:03 CST 2025`, .2 and .3 `#1 Fri Nov 14 19:06:55 CST 2025`). On any other
kernel the setup page says "untested hardware" and offers an **Install anyway** button (the
backup is always taken first); `ak_setup/allow_untested` keeps working. Rationale: the card
update and restore-stock run at boot before the stream server, so stock stays recoverable
from the card even if ak_rtsp misbehaves on new hardware. The update paths (card, web) don't
need the gate: they only run on cameras already on our image.

### 5. Setup page: pick the network

- The card's `/hostapd` scans (`iwlist wlan0 scan`) before it starts the access point and
  saves the result; setupd serves it.
- The page shows a list: name, signal, locked/open, sorted by signal, 2.4 GHz only (all the
  camera can see). Tap to select; "Other network…" keeps manual entry for hidden networks.
- Password field with show/hide. "Rescan" is offered only if it can be done without dropping
  the phone (*builder: check if the driver scans while in AP mode; if not, the list from the
  start is enough*).

### 6. Fallback access point on an installed camera

- `main.sh`: if the camera has no IP address 2 minutes after boot (or after losing it for 2
  minutes), stop wpa_supplicant/udhcpc, start `hostapd_real` + udhcpd on `wlan0` at
  `172.14.10.1` with the AP name/password saved at setup, and point webd at it.
- webd in fallback mode: after login (root password), the page leads with what went wrong,
  from the same logic as `camera_status.txt` (network not seen / wrong password / no DHCP),
  plus a network list (scanned before the AP started) to fix the WiFi.
- **Rejoin:** every 10 minutes in fallback, drop the AP for ~60 s and try the home WiFi; on
  success stay there. (*Builder may tune the timings.*) Saving new WiFi settings restarts
  the network immediately.
- The AP name/password: setupd saves them to `/etc/config/ak_setup.conf` (`ap_ssid=`,
  `ap_psk=`) at install. Cameras installed before this, or updated without setup, have none:
  the fallback stays off and the web page's settings offer to set one.
- `hostapd_real` moves into the image (payload `bin/hostapd_real`; ~1 MB, fits).

## Migration of installed cameras

Only the maintainer's three cameras (units 1, 2, 3) are installed; no public installs need a
path for now. Their running `main.sh` doesn't know the new card update and their webd has no
upload, so each gets **one last PC-built image** (`build_clean_app.sh` from its own dump,
delivered as `ak_update/app.squashfs`) containing the step-1 code. After that they update
like everyone else. `build_clean_app.sh` and `ak_update/app.squashfs` stay as maintainer
tools (and for restore-stock), documented as such; the README's user path is the release.

## Order of work

1. Shared builder + `VERSION` + card update (3) — replaces per-unit PC builds right away.
2. Release package script (1).
3. Web update (4).
4. Setup network list (5).
5. Fallback access point (6).

Each step is usable on its own and gets its own plan.

## Decided in conversation

- Audience: GitHub users, eventually; the maintainer's own three cameras now.
- Update delivery: card and web upload, same package and builder; no self-download now.
- Per-unit files come from the running camera; no vendor dumps anywhere.
- WiFi: pick from a list at setup + fallback AP after install; no pre-install test join.
- The setup AP keeps requiring a WPA2 password set in `_ht_ap_mode.conf`.
- Unknown kernels at setup: warning + "Install anyway" button (option a).
- Migration: one PC-built image per own camera; PC build stays maintainer-only. No public
  installs to migrate yet.

## Calls made by the designer (check these)

- `_ht_ap_mode.conf.example` instead of a live flag file in the release, so a card can't
  start setup on an installed camera by accident.
- Stored (uncompressed) zip so webd can unpack it without zlib.
- Version-differs (not version-newer) triggers the card update; equal = nothing.
- Fallback AP after 2 minutes without IP; retry the home WiFi every 10 minutes for ~60 s;
  fallback off when no AP password was saved at setup.
- Pre-flash gates on the new image to keep the card path alive (§2).

## Left to the builder

Marked *Builder* above: release file format details, staging without the copy, scan in AP
mode, fallback timings, script names and file locations. Tests: extend
`tools/setup_mode/test_setupd_local.sh` (qemu, stock dump as the camera) for the shared
builder and card update; `tools/webd_test.py` for the upload endpoint; hardware test on each
of the three units before a release.
