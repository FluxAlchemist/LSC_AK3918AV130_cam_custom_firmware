# Clean APP image

A replacement for the camera's APP partition (`/usr`) that keeps only this unit's own drivers
and tuning files and replaces the whole stock init chain with one script. Background and
design: [docs/sd_card_ap_setup.md](../../docs/sd_card_ap_setup.md) §3.6 and §6 (T6 notes).

| File | What |
|---|---|
| `main.sh` | Becomes `/usr/sbin/main.sh`, the only thing ROOTFS runs. It feeds `/dev/watchdog` first, then loads the drivers, starts WiFi (wpa_supplicant + udhcpc), telnet/FTP, and runs `ak_rtsp` in a restart loop. |
| `card_update.sh` | Update from a release card (`/ak_setup/payload/` on the card), run by `main.sh` at boot: the camera builds its new image itself (below). |
| `build_clean_app.sh` | **Maintainer tool.** Builds the image under WSL from a stock APP dump + an `ak_rtsp` binary. It runs static checks, round-trips the image, compares every stock-derived file with the dump, pads to 5,242,880 bytes and writes a manifest. Users don't need it: cameras build their own image (setup, card update). |
| `assemble_app.sh` | The image's file list (what is kept from the stock APP + our payload). POSIX sh; used by `build_clean_app.sh` on the PC and on the camera by the setup mode and the card update (`tools/setup_mode/card/setup.sh`), so all build the same tree. |
| `sd_update.sh` | SD-card maintenance hook (`/ak_update/` on the card), run by `main.sh` at boot: WiFi/password/stream-login/tuning resets, and flashing a ready-made image (`app.squashfs`, e.g. restoring stock from `original_firmware/mtdblock7.bin`). |
| `payload_version.sh` | Prints the payload `VERSION` (repo `VERSION` + commit, `-dirty` for uncommitted changes); used by `make_card.sh` and `build_clean_app.sh`. |
| `test_card_update_local.sh` | The card update on the PC (an installed unit-1 image as the camera, qemu for the ARM tools): update, card left in, damaged card, no retry loop, refused image, failing flash. |

**Updating a camera (card update):** copy a new release's `ak_setup/` folder onto the camera's
card, put the card in and power-cycle. At boot, before the sensor and WiFi start, `card_update.sh`
compares the card's `ak_setup/payload/MD5SUMS` with `/usr/payload.md5` (the payload the running
image was built from). If they differ, it runs the setup flow's own steps from the card's
`ak_setup/setup.sh`: `unit` (this camera's drivers and tuning straight from `/usr` + the payload),
`build`, `verify`, `flash`, then restarts. The image records `/usr/VERSION` and `/usr/payload.md5`,
so the card can stay in: the next boot finds nothing to do. Settings in `/etc/config` are never
touched. Progress and the result go to `ak_setup/update.log` on the card (the LED blinks fast while
it works). If the update fails before flashing, the camera boots normally and
`ak_setup/update.failed` stops it from retrying the same payload on every boot (delete the file
to try again). If the flash itself fails three times, APP is partly written: the camera stays up
with the error blink and does not restart; recover with `ak_update/app.squashfs` =
`original_firmware/mtdblock7.bin`, or over UART.

**What keeps the card path alive:** `setup.sh verify` refuses an image in which `sbin/main.sh`,
`sbin/sd_update.sh` or `sbin/card_update.sh` is missing or doesn't parse, `bin/flash_tool` is
missing, or `main.sh` doesn't call `card_update.sh` before the sensor driver. (A broken `main.sh`
before that point would still leave only UART: those lines stay small and early.)

**`camera_status.txt`:** when the card at boot has an `ak_update/` or `ak_setup/` folder, `main.sh`
writes `camera_status.txt` to the card root 60 s after boot, then every 30 s until the camera has an
IP address (5 minutes at most). It holds a one-line verdict (on the network as IP / no WiFi
configured / network not seen: wrong name or 5 GHz only / visible but joining fails: wrong
password / joined but no DHCP), plus the hostname, MAC, `wpa_cli status`, the networks seen and
the WiFi lines of the log. Never the WiFi password. Read the card on a PC when a camera doesn't
show up on the network.

```sh
# WSL, from the repo root (defaults: private/vendor_dump/mtdblock7.bin, the ak_rtsp from the
# flashed 9643725f image, output in private/clean_app_build_YYYYMMDD/)
bash tools/clean_app/build_clean_app.sh [STOCK_APP] [AK_RTSP] [OUT_DIR] [ROOTFS_DIR]
```

Kept from the stock APP: `modules/*.ko` (minus NPU, temperature sensor, and motor/Ethernet
unless the hw ini enables them), `local/isp_*.conf`, `local/_ht_hw_settings.ini`,
`sbin/sensor_driver.sh`, `sbin/tf_mount.sh`/`tf_umount.sh`, `share/udhcpc/default.script`,
`wpa_supplicant`/`wpa_cli`/`iw*`, and the busybox links. Everything else is dropped (see the
manifest).

`/etc/config/ak_setup.conf` (optional, `key=value`): `telnet=0|1`, `ftp=0|1` (default 1),
`hostname=NAME` (default `IPCamera`; letters, digits, `-`, up to 63): sent as the DHCP host name,
which is what routers show, and set as the system hostname. The setup page writes `IPC-<name>`.
`web=0|1` (default 1): the web interface (`bin/webd`, port 80 redirecting to `webd tls` on 443, in the image
when the payload has it). Other files `/etc/config` gets from the running image: `webd_tls.{key,crt,san}`
(the HTTPS certificate, made by `webd tls`) and `ak_rtsp_tune.conf` (saved tuning, written by the
web page's Save on camera / `SAVE` on :8091).
`rtsp_user=NAME` + `rtsp_ha1=md5(NAME:IPCamera:PASSWORD)` turn on RTSP Digest authentication in
`ak_rtsp` (no `rtsp_user` = open stream; see the main README's RTSP section).
The root password is whatever `/etc/config/shadow` holds; nothing overwrites it. (busybox login
only reads shadow when root's field in `/etc/config/passwd` is `x`; the setup page and
`ak_update/reset_password` make sure it is.)
