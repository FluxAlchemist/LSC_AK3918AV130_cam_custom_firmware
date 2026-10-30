# SD-card setup mode

Install the clean firmware on a **stock** camera with nothing but a MicroSD card and a phone:
the stock firmware's factory AP hook starts our access point, the phone gets a setup page, and
the camera backs up its flash, builds the new APP image from its own drivers, flashes it,
saves the settings and restarts on your WiFi. Design, findings and test results:
[docs/sd_card_ap_setup.md](../../docs/sd_card_ap_setup.md).

**Status (2026-10-30):** working on hardware (one unit: four installs from stock, 0 flash retries)
and passing the emulated end-to-end test (64/64). The page sets home WiFi, the root password,
Telnet/FTP, a device name (`IPC-<name>`, what the router shows) and an optional stream
user/password (RTSP Digest in ak_rtsp; emulated test only so far). Soft tones and LED patterns
report progress (trigger, AP ready, each step, busy, writing flash, success, error;
`sound=off` in `_ht_ap_mode.conf` or the page's button mutes them).

| File | What |
|---|---|
| `setupd/setupd.c`, `setupd/page.html` | The setup server: HTTP page + JSON API, captive DNS, step runner, settings writer, watchdog feeder (`setupd wdt`), `pad`, and stubs for the vendor daemons. |
| `card/hostapd` | Entry script the stock hook runs (`/hostapd` on the card). |
| `card/setup.sh` | The install steps (detect, backup, unit, build, verify, flash, finish, restore, reboot). |
| `card/udhcpd.conf`, `card/_ht_ap_mode.conf` | DHCP for the AP; the flag file / AP settings template. |
| `build_hostapd.sh` | Static hostapd 2.11 (WSL). |
| `build_setup_tools.sh` | Static mksquashfs (gzip, low-memory floor lowered) and setupd (WSL). |
| `make_card.sh` | Lays out a complete card in a folder and checks it. |
| `test_setupd_local.sh` | Emulated end-to-end test on the PC (qemu-arm, stock dump as the camera). |
| `t1_ap_test.sh` | Hardware test T1 (hostapd AP). |
| `t7_setupd_dry_run.sh` | Hardware test T7: setupd + on-camera build as a dry run on the clean image. |
| `arm_atomics_kuser.c` | `__sync_*` for ARMv5 (no ldrex/strex). |

```sh
# WSL, from the repo root
bash tools/setup_mode/build_hostapd.sh
bash tools/setup_mode/build_setup_tools.sh
FLASH_TOOL=path/to/proven/flash_tool bash tools/setup_mode/make_card.sh path/to/ak_rtsp /path/to/card_dir
wsl -u root bash tools/setup_mode/test_setupd_local.sh /path/to/card_dir   # from Windows
```

Card use: copy the folder's contents to a FAT32 card root, set your own `wpa_passphrase=` in
`_ht_ap_mode.conf`, put the card in the stock camera and power it on. Join the AP
(`LSC-Setup` by default) with a phone; the page opens by itself, or browse to
`http://172.14.10.1/`. The log is `ak_setup/setup.log` on the card.
