# LSC Smart Connect Indoor IP Camera (AK3918AV130) Custom Firmware

[![License](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![SoC](https://img.shields.io/badge/SoC-Anyka%20AK3918AV130-orange.svg)]()
[![Sensor](https://img.shields.io/badge/Sensor-GalaxyCore%20GC20C3%201080p-green.svg)]()
[![Stream](https://img.shields.io/badge/Stream-RTSP%20H.264%20%2B%20PCM%20Audio-red.svg)]()

A standalone, 100% cloud-free custom firmware and native RTSP server for the **LSC Smart Connect Smart Indoor IP Camera 1080p HD** (Action SKU `SI B26101`, model `3215672.2`).

This project completely removes the proprietary Tuya cloud agent (`anyka_ipc`) and replaces it with a lightweight, reverse-engineered C application (`ak_rtsp`) that streams pristine 1080p H.264 video and synchronized audio directly to your local network (Home Assistant, Synology Surveillance Station, Frigate, go2rtc, VLC).

---

![Camera Front & PCB](images/1.jpg)

---

## ⚠️ Important Disclaimer & Risks

> ⚠️ **CAUTION: FLASHING AND MODIFYING THIS DEVICE IS STRICTLY AT YOUR OWN RISK.**
>
> - **Experimental Codebase:** This is the public release of a much larger private reverse-engineering project. The reverse engineering itself — reading UART logs, decompiling `anyka_ipc` in Ghidra, strace-capturing the stock RTSP session, cross-referencing ioctl structs, etc. — was done by hand over many sessions. This public repository (its structure, docs, and some cleanup/refactoring) was then compiled and organized with AI assistance from that original project. While core streaming and hardware drivers have been verified on test units, the codebase has **not been exhaustively tested by hand across all conditions or manufacturing batches** and carries inherent experimental risks.
> - **Risk of Permanent Hardware Bricking:** Writing to the SPI NOR flash chip carries a real risk of permanently bricking your camera. In the worst case, a corrupted flash may result in an unrecoverable hard brick that can only be fixed by physically desoldering the flash chip and using an external SPI programmer (e.g. CH341A).
> - **No Liability:** The authors and contributors of this repository accept **zero liability or responsibility** for damaged hardware, bricked cameras, data loss, or voided warranties.
> - **Windows + WSL only.** Every tool, script, and workflow in this repo (the .NET serial console, the `zig cc` cross-build, the WSL `mksquashfs` packaging step) has only ever been developed and tested on Windows 11 with WSL/Ubuntu. Native Linux or macOS hosts, other WSL distros, or other cross-compilers may well work, but they are **completely untested** — you're on your own figuring out any path/tooling differences if you go that route.
> - **Always make a complete flash backup** before attempting to flash any custom image.
> - **Always double-check the flash verification logs** before disconnecting power.
> - If flashing fails or reports errors, **DO NOT power cycle**—attempt to flash your stock backup immediately!

---

## Key Features

- **100% Cloud-Free (De-Tuyafied):** Tuya cloud daemons, MQTT beacons, and telemetry binaries are completely eliminated.
- **Native SmolRTSP Streaming Engine:** Lightweight standalone C server (`ak_rtsp`, ~126 KB) built on [OpenIPC's SmolRTSP](https://github.com/OpenIPC/smolrtsp) library, interfacing directly with the Anyka hardware ISP and H.264 encoder.
- **1080p High-Quality Video:** Full 1920x1080 resolution at 15–25 FPS with calibrated ISP parameters (color correction matrix, white balance gains, noise reduction, and VBR+ rate control).
- **Synchronized Audio:** Captures from on-board microphone via `/dev/pcmC0D0c` streamed over RTP (L16 / 8000 Hz) with RTCP Sender Reports for jitter-free playback in VLC and NVRs.
- **IR-Cut & Night Mode:** Dual GPIO solenoid pulse control for daytime IR-cut filtration and night vision illumination.
- **SD-Card Phone Setup (no UART, no Telnet):** a prepared MicroSD card turns a stock camera into its own WiFi access point with a setup page. The camera backs up its flash to the card, builds the firmware from its own drivers, flashes and verifies it, and joins your WiFi. See [SD-Card Setup Mode](docs/sd_card_ap_setup.md).
- **Hardened MTD Flasher (`flash_tool`):** Chunked 4KB write/verify/retry flasher that avoids the SPI-NOR DMA corruption bugs common when writing flash over active network/camera drivers.
- **Hardware Toolkit:** Includes an automated ESP32 U-Boot interceptor bridge and a high-performance Windows .NET 9 WinUI serial console.

---

## 📷 Current Status & Image Quality

> ℹ️ **Image Quality Notice:**  
> The custom firmware is fully functional and stable for continuous 24/7 streaming. However, **the dynamic image tuning (contrast, wide-dynamic range curves, and auto-exposure adjustments) is still somewhat behind the stock Tuya firmware's proprietary closed-source tuning**.  
> We have calibrated the static white balance gains (`R=460, G=256, B=504`) to fix the raw sensor blue tint and tuned VBR+ rate control to minimize macroblocking, but there is ample room for future community improvement and tuning of the 24-module Anyka ISP pipeline! Pull requests and ISP tuning experiments are very welcome.

| | Stock Tuya (`anyka_ipc`) | This Firmware (`ak_rtsp`) |
|---|:---:|:---:|
| **Static scene** | ![Stock stable](images/video_out/anyka_stable.png) | ![Custom stable](images/video_out/ours_stable.png) |
| **Motion** | ![Stock movement](images/video_out/anyka_movement.png) | ![Custom movement](images/video_out/ours_movement.png) |

### Known Limitations

- **No dynamic auto white balance (AWB).** White balance uses fixed, hand-calibrated gains
  (see above) rather than tracking scene color temperature dynamically. In practice, the stock
  Tuya firmware doesn't appear to do dynamic AWB either in the scenes tested so far, so this may
  not be a real functional gap — but it's worth knowing if your lighting varies a lot.
- **Two-way audio (speaker output) only through an ONVIF backchannel client.** `ak_rtsp`
  offers the backchannel (G.711 PCMA/PCMU) to clients that ask for it, which go2rtc does by
  default, so Home Assistant/Frigate "talk" works through it (hardware-tested through go2rtc).
  The playback ioctl sequence replays stock `anyka_ipc`'s captured one. Speaker routing, gain,
  channel count and buffer depth are live-tunable over the :8091 control port (`talk.*`) if
  your unit needs different values. Plain players (VLC, ffplay) never see the extra track.
  See [Camera & Audio Pipeline](docs/camera_and_audio_pipeline.md#5-two-way-audio-talkback).
- **The :8091 control/log port has no authentication.** It can change ISP and audio settings
  and play audio on the speaker; keep the camera on a trusted network. (RTSP itself can require
  a password, see [RTSP Stream URLs](#rtsp-stream-urls).)

---

## Hardware Overview

| Component | Specification |
|---|---|
| **Retail Model** | LSC Smart Connect Smart Indoor IP Camera 1080p HD (Action) |
| **Model / SKU** | `3215672.2` / `SI B26101` |
| **PCB Revision** | `IPC280KG2-GNA-MAIN-V1.0` (Circular PCB, 2025-08-28) |
| **SoC** | Anyka AK3918AV130 (ARM926EJ-S @ 400 MHz) |
| **Image Sensor** | GalaxyCore GC20C3 (2MP 1/2.9" CMOS, I2C bus) |
| **Flash Memory** | 8 MiB SPI NOR (`XM25QH64D` / Winbond SOIC-8) |
| **Wireless** | Altobeam ATBM6012BX / ATBM6x3x USB WiFi |
| **Power** | USB-C 5V / 1A |

> ℹ️ **NOTE:** This repository is tailored for **Revision 2** (circular PCB, Anyka AK3918AV130). Older revisions with rectangular boards used different SoCs (AK3918EV200 or GK7102) which have different register maps and flash partitioning.

---

## Step 0: MANDATORY — Dump Your Stock Firmware Backup!

Before doing anything else, connect to your camera shell (via UART or Telnet) and create a full backup of all 8 flash partitions:

```sh
# 1. Mount SD card and create backup directory
mount -t vfat /dev/mmcblk0p1 /mnt
mkdir -p /mnt/original_firmware

# 2. Dump all partitions
dd if=/dev/mtdblock0 of=/mnt/original_firmware/mtdblock0.bin bs=64k
dd if=/dev/mtdblock1 of=/mnt/original_firmware/mtdblock1.bin bs=64k
dd if=/dev/mtdblock2 of=/mnt/original_firmware/mtdblock2.bin bs=64k
dd if=/dev/mtdblock3 of=/mnt/original_firmware/mtdblock3.bin bs=64k
dd if=/dev/mtdblock4 of=/mnt/original_firmware/mtdblock4.bin bs=64k
dd if=/dev/mtdblock5 of=/mnt/original_firmware/mtdblock5.bin bs=64k
dd if=/dev/mtdblock6 of=/mnt/original_firmware/mtdblock6.bin bs=64k
dd if=/dev/mtdblock7 of=/mnt/original_firmware/mtdblock7.bin bs=64k
sync
```

Keep a copy of `/mnt/original_firmware/` safely on your computer!

---

## Quick Installation Guide

### Step 1: Prepare the MicroSD Card
Format a MicroSD card as FAT32 and copy the following files:
- `custom_firmware/ak_rtsp_firmware_YYYYMMDD_HHMMSS.squashfs` (the padded firmware image — see
  [Building Your Own Firmware](docs/building_your_own_firmware.md) for how to produce this)
- `flash_tool` (pre-compiled binary from `src/ak_rtsp/`)
- `tools/flash_scripts/install_with_flash_tool.sh`
- `tools/flash_scripts/restore.sh` *(for safety fallback)*
- `original_firmware/mtdblock*.bin` *(your stock backup)*

### Step 2: Connect & Run Flashing Script
Insert the SD card, connect to the camera over Telnet (or UART), mount the card, and execute:
```sh
mount -t vfat /dev/mmcblk0p1 /mnt
sh /mnt/install_with_flash_tool.sh
```

### Step 3: Check Verification Output!
> 🛑 **IMPORTANT: Always verify the tool output before powering down:**
> ```text
> FAULT SUMMARY: 0/1280 chunks needed retry, 0 total failed verify attempts.
> Flashing and verification completed successfully!
> ```
> If any errors are displayed, **DO NOT DISCONNECT POWER!** Run `sh /mnt/restore.sh` to revert to your stock firmware image first.

### Step 4: Power Cycle by Hand
> ℹ️ **NOTE:** The software `reboot` command **does not work reliably** on this hardware platform.  
> **Unplug and reconnect the USB-C power cable by hand** to power cycle the camera.

### Alternative: SD-Card Setup From a Phone (stock cameras)
A stock camera can also be installed with no UART or Telnet at all. The stock firmware has a
factory access-point hook; a card made with `tools/setup_mode/make_card.sh` uses it to start its
own WiFi (`LSC-Setup`) with a setup page. Enter your home WiFi, a new root password, Telnet/FTP
and a device name; the camera then backs up all 8 partitions to `original_firmware/` (verified),
builds the clean firmware from **its own** drivers (so it fits that hardware revision), flashes
and verifies it, and restarts on your network. Soft tones and the status LED report progress.
Details, safety checks and test results: [SD-Card Setup Mode](docs/sd_card_ap_setup.md),
[tools/setup_mode/](tools/setup_mode/README.md).

> ⚠️ So far tested on three units (hardware revisions 3215672.1, .2 and .3). Cameras with a
> different kernel build get *backup only* unless you opt in (`ak_setup/allow_untested`). There
> is no prebuilt card yet: build it from source (WSL).

### Updating an installed camera
Copy the new `ak_setup/` folder (from `make_card.sh`) onto the camera's card and power-cycle it.
At boot the camera sees that the card's firmware differs from its own, builds the new image from
**its own** drivers (like the setup does), checks it, flashes it and restarts; the LED blinks fast
meanwhile and `ak_setup/update.log` on the card says what happened. Your settings are kept, and the
card can stay in: the next boot finds nothing to do. Details:
[tools/clean_app/](tools/clean_app/README.md).

---

## RTSP Stream URLs

Once booted into the custom firmware, the camera serves RTSP on standard port 554.

The custom `ak_rtsp` server serves the 1080p video + audio stream on any requested path or root `/`, and a 640x360 substream on `/sub` (or `/stream2`):

| Format | RTSP URL Example | Notes |
|---|---|---|
| **Root (Simplest)** | `rtsp://<camera-ip>:554/` | 1920x1080 H.264 + Synchronized L16 Audio |
| **Named Path (Optional)** | `rtsp://<camera-ip>:554/live` or `/main_ch` | Any other path works interchangeably |
| **Substream** | `rtsp://<camera-ip>:554/sub` or `/stream2` | 640x360 H.264 (~50-400 kbps) + the same audio; for grids, previews and motion detection |

*(Note: `rtsp://<camera-ip>:554/main_ch` was the legacy path used by the original Tuya firmware, which continues to work seamlessly).*

**Stream password (optional).** With `rtsp_user=` and `rtsp_ha1=` in
`/etc/config/ak_setup.conf`, `ak_rtsp` requires RTSP **Digest** authentication (RFC 2617, MD5)
for everything except `OPTIONS`, including the talkback backchannel. Clients take the
credentials in the URL: `rtsp://<user>:<password>@<camera-ip>:554/`. `rtsp_ha1` is
`md5("<user>:IPCamera:<password>")`, so the password itself is not stored:
```bash
printf '%s' 'viewer:IPCamera:my password' | md5sum   # -> rtsp_ha1=...
```
Basic authentication is not offered (it would send the password in clear on every request).
Without `rtsp_user` the stream is open, as before. A wrong password is answered after 1 s, and
the connection is closed after 5 wrong attempts or 20 s without logging in (client slots are
few, so a stranger can't hold one). `ak_rtsp` reads the file when it starts.

`ak_rtsp` serves **up to 4 RTSP clients at once** (a 5th gets `503`): one thread reads each
frame from the encoder once into a RAM ring, and every client sends from there at its own pace,
so a slow or stalled client doesn't hold up the others (it skips to the next I-frame, or is
dropped when its connection stalls for 3 s). Each client costs about 2 % CPU and 1.5 Mbps of
WiFi (unit 1: 4 clients at 15 fps each, ak_rtsp at ~10 % CPU). Talkback is one client at a time
(one speaker; a second backchannel SETUP gets `503`). For more consumers, put
[go2rtc](https://github.com/AlexxIT/go2rtc) in front and let it fan the stream out; it also picks
up the two-way audio backchannel automatically:
```yaml
streams:
  lsc_cam: rtsp://<camera-ip>:554/
```

## Web Interface

The clean image runs a small web interface on **port 443** (`https://<camera-ip>/`); plain
`http://<camera-ip>/` on port 80 redirects there. Log in with the camera's root password (the one Telnet/FTP use). Tabs:

- **Status**: uptime, memory, load, WiFi signal, stream server state and CPU, RTSP clients, SD card.
- **Live & image**: the live video with sound (press Start; Sound on/off, **Talk**, Screenshot,
  which saves a full-size PNG through the share sheet on a phone, and Fullscreen) next to the
  tuning controls: auto exposure, brightness/contrast/saturation/sharpness, noise reduction
  (day and night, see [docs/camera_and_audio_pipeline.md](docs/camera_and_audio_pipeline.md) §2.4),
  day/night thresholds, mic and speaker gain (the same parameters as the PC tuning tab). Changes apply at
  once; **Save on camera** keeps them across restarts (the settings that differ from the
  defaults go to `/etc/config/ak_rtsp_tune.conf`), **Reset to defaults** removes them.
  **Export/Import** stores the tuning values in a JSON file and sets them from one.
- **Network**: device name, WiFi. **Access**: stream login, root password, Telnet/FTP.
  These write `/etc/config` and apply after a restart (the root password at once).
- **Log**: `ak_rtsp`'s log, live. **System**: restart.

The live view is the H.264 stream itself, repackaged as fragmented MP4 and sent over a
WebSocket to the browser's Media Source Extensions (no transcoding on the camera; about a
second behind). Sound is the mic's raw 8 kHz PCM, played with Web Audio. It works in current
Chrome/Edge/Firefox/Safari, on Android and on iPhone (iOS 17.1+). Up to 2 viewers at once,
next to the RTSP clients.

**Talk** (tap on, tap off) sends your microphone to the camera's speaker as G.711. Browsers
only give a page the microphone over HTTPS, so use the `https://` address: the camera makes
its own self-signed certificate on first start (`/etc/config/webd_tls.*`, a new one when the
device name or address changes), so the browser warns once. On Android the browser app also
needs Android's microphone permission. One talker at a time: while someone talks (web or an
RTSP backchannel such as go2rtc), the others are refused. While the speaker plays, the
camera's mic is muted (`talk.duplex=0`), so the sound you receive pauses.

HTTPS is `webd tls`: a TLS front (BearSSL; TLS 1.2, ChaCha20-Poly1305 preferred) that hands
every connection to `webd` on :80, ~65 ms per handshake on unit 1; connections are kept alive.
Plain HTTP from the network gets a 307 redirect to the same URL on `https://`, as long as the
TLS front is listening; if it isn't (say it failed to make a certificate), :80 serves the
interface itself so you can't be locked out. Logins through HTTPS get a `Secure` session cookie.

`webd` (`src/webd/`) runs at `nice 10`, so it can't take CPU from the stream: on unit 1, 53
requests/s for 28 s left the stream at its normal rate. It talks to `ak_rtsp` over a local
socket (`/tmp/ak_rtsp.sock`), not the :8091 port, so the PC tuning app keeps working next to
it. Sessions are a random cookie (HttpOnly, SameSite=Strict, Secure over HTTPS, 1 h idle); wrong passwords lock
logins for 1 s, 30 s after 5 in a row. Use it on your own network.
`web=0` in `/etc/config/ak_setup.conf` turns it off.

---

## Repository Structure

```
.
├── docs/                                # Technical Documentation & Guides
│   ├── hardware_and_uart.md             # Disassembly, UART pads, U-Boot shell & photos
│   ├── flash_partition_map_and_rootfs.md# Flash layout, stock boot traps, de-Tuyafication
│   ├── firmware_building_and_flashing.md# Build guide & SPI-NOR DMA contention gotchas
│   ├── camera_and_audio_pipeline.md     # ISP registers, div0 kernel fix, audio capture
│   ├── building_your_own_firmware.md    # WSL setup, dump/unsquash/patch/rebuild your own image
│   └── sd_card_ap_setup.md              # SD-card phone setup: design, findings, test results
├── images/                              # Hardware photographs and diagrams
├── src/
│   ├── webd/                            # Web interface (port 80): webd.c + page.html
│   └── ak_rtsp/                         # Standalone C RTSP server & flash_tool source
│       ├── Makefile                     # Cross-compilation Makefile (Zig / Anyka GCC)
│       ├── build_firmware.sh            # Patches your own app_extracted/ dump & repacks squashfs
│       ├── main.c                       # System bring-up and orchestration
│       ├── isp.c / isp.h                # GC20C3 134-reg init & 24-module ISP pipeline
│       ├── vi.c / vi.h                  # Video input channels (1080p slice mode)
│       ├── venc.c / venc.h              # H.264 hardware encoder setup (VBR+)
│       ├── rtsp.c / rtsp.h              # RTSP / RTP server & RTCP Sender Reports
│       ├── audio.c / audio.h            # ALSA PCM mic capture & ring buffer
│       ├── ircut.c / ircut.h            # IR-cut solenoid pulse controller
│       ├── ae.c / night.c               # Hardware auto-exposure & day/night switching
│       ├── flash_tool.c                 # Chunked verified MTD SPI-NOR flasher
│       └── arm_atomics.S                # ARMv5TE legacy atomic stubs
└── tools/
    ├── clean_app/                       # Clean APP image: our init (main.sh), SD update hook, builder
    ├── setup_mode/                      # SD-card phone setup: setupd, card scripts, builds, tests
    ├── flash_scripts/                   # Deployment and flash management scripts
    │   ├── install_with_flash_tool.sh   # Verified MTD flasher (works over Telnet)
    │   ├── pad_build.sh                 # SquashFS padding & timestamp naming script
    │   ├── restore.sh                   # Restore stock APP partition (flash_tool, Telnet OK)
    │   ├── restore_full_firmware.sh     # Restore ALL stock partitions (UART shell only)
    │   └── start_rtsp.sh                # Dev helper: restart ak_rtsp from the SD card
    ├── firmware_patch_templates/        # The actual de-Tuyafication patch (process.ini + wrapper)
    └── hardware_debug/                  # Hardware tools
        ├── lolin32_uart_bridge/         # ESP32 auto U-Boot interception firmware
        └── serial_console_dotnet/       # WinUI 3 serial terminal with base64 transfer
```

---

## Building from Source

### Prerequisite: SmolRTSP
`ak_rtsp` is **not** linked against a prebuilt SmolRTSP library — its `Makefile` compiles
[OpenIPC's SmolRTSP](https://github.com/OpenIPC/smolrtsp) sources directly into the `ak_rtsp`
binary, and expects to find them as a sibling directory: `../smolrtsp` relative to
`src/ak_rtsp/` — i.e. checked out at **`src/smolrtsp`**, next to `src/ak_rtsp/` (not at the repo
root). This is *not* included in this repository. Before building, clone it there and let CMake
populate its own header-only dependencies (`slice99`, `datatype99`, `interface99`, `metalang99`)
via FetchContent — you only need the *configure* step, not a full build:

```bash
cd src
git clone https://github.com/OpenIPC/smolrtsp.git
cd smolrtsp
git checkout 2882cbe   # the version ak_rtsp is built and tested with (includes the #58 parser fix)
cmake -S . -B build   # populates build/_deps/{slice99,datatype99,interface99,metalang99}-src
```

If you don't have (or don't want to install) CMake, you can populate the same four dependencies
by hand instead — this was verified to produce an identical, working build:
```bash
cd src/smolrtsp
mkdir -p build/_deps
cd build/_deps
for pair in "slice99:v0.7.8" "metalang99:v1.13.5" "datatype99:v1.6.5" "interface99:v1.0.2"; do
    name="${pair%%:*}"; tag="${pair##*:}"
    curl -sL "https://github.com/hirrolot/$name/archive/refs/tags/$tag.tar.gz" -o "$name.tar.gz"
    mkdir -p "${name}-src"
    tar xzf "$name.tar.gz" -C "${name}-src" --strip-components=1
    rm "$name.tar.gz"
done
```
(These are the exact versions SmolRTSP's own `CMakeLists.txt` `FetchContent_Declare` calls
pinned at the time this project was built — check that file if the upstream repo has since
bumped them.)

The resulting `src/smolrtsp/` tree (with `include/` and the populated `build/_deps/`) is exactly
what `src/ak_rtsp/Makefile`'s include paths expect. **Verified working end-to-end** (both the
CMake-less dependency fetch above and the full `make` build below were run against this exact
repo and produced statically-linked ARM/EABI5 binaries with no errors). This has only been
tested against the SmolRTSP revision available at the time this project was built — if the
upstream repo has since diverged, some source-level adjustments in `src/ak_rtsp/rtsp.c`/`venc.c`
may be needed.

### Prerequisite: GNU Make for Windows
`make` for compiling `ak_rtsp` is run **natively on Windows, not inside WSL** (WSL is only used
for the separate squashfs-packaging step in
[Building Your Own Firmware](docs/building_your_own_firmware.md)). Windows doesn't ship `make`,
so you need a native GNU Make on your `PATH`. This project was built against
[GnuWin32 Make](https://gnuwin32.sourceforge.net/packages/make.htm) (GNU Make 3.81, installed to
`C:\Program Files (x86)\GnuWin32\bin\make.exe` via its standalone installer) — that's an old,
unmaintained package but it's a plain native `.exe` with no MSYS/Cygwin runtime needed, which is
why it was picked. If you'd rather use a maintained source, a package manager works too and any
recent GNU Make version should be fine:
```powershell
winget install GnuWin32.Make      # or: choco install make   /   scoop install make
```
Whichever you use, make sure `make.exe` ends up on `PATH` (open a new terminal after installing
and confirm with `make --version`).

### Compiling `ak_rtsp`
You can cross-compile using [Zig](https://ziglang.org/) without needing complex toolchains installed:

```powershell
cd src/ak_rtsp
make CC="zig cc -target arm-linux-musleabi -mcpu=arm926ej_s -static"
```

### Compiling `webd` (web interface)
```powershell
cd src/webd
wsl bash build_bearssl.sh   # once: pinned BearSSL 0.6 for the HTTPS front (build/out/*/libbearssl.a)
make          # webd for the camera; `make test-host` + `python3 tools/webd_test.py` (WSL) tests it on the PC
```

### Compiling `flash_tool`
```bash
cd src/ak_rtsp
zig cc -target arm-linux-musleabi -mcpu=arm926ej_s -static -O2 flash_tool.c -o flash_tool
```

### Running the .NET Serial Console & Tuning Suite
```powershell
cd tools/hardware_debug/serial_console_dotnet
dotnet run -c Release
```

---

## Detailed Documentation

- [Hardware & UART Connection Guide](docs/hardware_and_uart.md)
- [Flash Partition Map & De-Tuyafication Details](docs/flash_partition_map_and_rootfs.md)
- [Firmware Packaging & Flash DMA Gotchas](docs/firmware_building_and_flashing.md)
- [Camera ISP, Audio & Div0 Fix Architecture](docs/camera_and_audio_pipeline.md)
- [Serial Console & Live Camera Tuning App Guide](docs/serial_console_and_camera_tuning.md)
- [Building Your Own Firmware From Your Own Dump](docs/building_your_own_firmware.md)
- [SD-Card Setup Mode (phone setup, no UART)](docs/sd_card_ap_setup.md)

---

## Methods & Approach

This firmware exists because of a fairly standard embedded-RE toolchain, applied by hand over
many sessions before this repo was compiled:

1. **UART access first.** Solder to the 4 UART pads, capture the boot log, intercept U-Boot's
   autoboot with a scripted Ctrl+C flood, and get a root shell via `init=/bin/sh` bootargs.
2. **strace the stock behavior.** With the vendor's `anyka_ipc` running its factory RTSP demo
   mode, `strace` every ioctl it makes against the ISP/VI/VENC/audio character devices. This is
   the ground truth for every hardware init sequence this project reimplements — reversing from
   a decompiler alone, without a real reference trace of a known-working session, would have
   been far slower and less reliable.
3. **Decompile in Ghidra.** Where the strace log alone doesn't explain a struct layout or ioctl
   semantics (e.g. why a particular field has to be non-zero), decompile the relevant function
   in `anyka_ipc` or a kernel module to confirm it directly.
4. **Reimplement from scratch, verify against the trace.** `ak_rtsp` doesn't call into any
   vendor `.so` — it drives the same character devices directly, with ioctl sequences derived
   from steps 2–3, and its output is repeatedly checked byte-for-byte against captures of the
   stock session (see `docs/camera_and_audio_pipeline.md`) whenever behavior diverged.
5. **De-Tuyafy at the application layer.** Rather than replacing the kernel or rootfs, only the
   APP partition's process list is patched to launch `ak_rtsp` instead of the vendor's Tuya
   cloud client — see `docs/flash_partition_map_and_rootfs.md`.

## Credits & Acknowledgements

- **Anyka Community & Researchers:** Inspiration and reference implementations from [VGerris's Anyka Hacking Journey](https://github.com/VGerris/Anyka_ak3918_hacking_journey) and [Lawliet95's ANYKA Tuya Journey](https://github.com/Lawliet95/ANYKA-Tuya-Hacking-Journey-AK3918v200EN080-v200). Both cover earlier-generation Anyka SoCs (`AK3918EV200`/`GK7102`) with different register maps and flash layouts than this Revision 2 (`AK3918AV130`) hardware, but were valuable for general ioctl naming conventions and orientation.
- **SmolRTSP (OpenIPC):** High-performance, lightweight RTSP library for embedded systems by [OpenIPC/smolrtsp](https://github.com/OpenIPC/smolrtsp).
