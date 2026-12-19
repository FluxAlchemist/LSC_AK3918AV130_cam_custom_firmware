# Clean APP image

A replacement for the camera's APP partition (`/usr`) that keeps only this unit's own drivers
and tuning files and replaces the whole stock init chain with one script. Background and
design: [docs/sd_card_ap_setup.md](../../docs/sd_card_ap_setup.md) §3.6 and §6 (T6 notes).

| File | What |
|---|---|
| `main.sh` | Becomes `/usr/sbin/main.sh`, the only thing ROOTFS runs. It feeds `/dev/watchdog` first, then loads the drivers, starts WiFi (wpa_supplicant + udhcpc), telnet/FTP, and runs `ak_rtsp` in a restart loop. |
| `build_clean_app.sh` | Builds the image under WSL from a stock APP dump + an `ak_rtsp` binary. It runs static checks, round-trips the image, compares every stock-derived file with the dump, pads to 5,242,880 bytes and writes a manifest. |
| `assemble_app.sh` | The image's file list (what is kept from the stock APP + our payload). POSIX sh; used by `build_clean_app.sh` on the PC and by the SD-card setup mode on the camera (`tools/setup_mode/`), so both build the same tree. |
| `sd_update.sh` | SD-card update/recovery hook (`/ak_update/` on the card), run by `main.sh` at boot. |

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
