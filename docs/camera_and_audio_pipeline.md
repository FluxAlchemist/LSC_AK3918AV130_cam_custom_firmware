# Camera, ISP & Audio Pipeline Architecture

This document details the reverse-engineered hardware control mechanisms for the GC20C3 image sensor, Anyka ISP pipeline, H.264 hardware encoder, and PCM microphone capture.

---

## 1. Video Subsystem (`ak_rtsp`)

```
[GC20C3 CMOS Sensor] (I2C)
        │
        ▼
[Anyka ISP Pipeline (ak_isp.ko)] ──> 24 Processing Modules (BLC, LSC, CCM, NR, Gamma, AE)
        │
        ▼
[VI Subsystem (ak_vi.ko)] ─────────> Ch0: 1920x1080 (Main) | Ch1: 640x360 (Sub)
        │
        ▼
[B2I Bridge & VENC (ak_venc.ko)] ──> Hardware H.264 Main Profile Encoder (VBR+)
        │
        ▼
[RTSP Server Engine] ──────────────> RTP / RTSP Video Stream (Port 554: main on any path, sub on /sub)
```

### 1.1 Sensor Initialization (GC20C3)
The GalaxyCore GC20C3 1080p CMOS sensor is initialized over the I2C bus with a 134-register configuration sequence.

### 1.2 ISP 24-Module Processing Pipeline
The ISP hardware pipeline consists of 24 distinct hardware stages configured in sequence:
- **BLC** (Black Level Correction)
- **LSC** (Lens Shading Correction)
- **CCM** (Color Correction Matrix)
- **NR** (2D/3D Noise Reduction)
- **WDR** (Wide Dynamic Range & Tone Mapping)
- **Gamma Curve Correction**
- **White Balance:** Calibrated static gains (`R=460, G=256, B=504`) eliminate the harsh blue cast present on raw uncalibrated boots.

---

### 1.3 Two Encoders: Main Stream and Substream

VI channel 1 (640x360) was always captured, for the YUV grab. It now also feeds encoder channel 1
(`/dev/venc-chn1`): the same sequence as channel 0 (`QUERY_DMA` → `CREATE_POOL` ring + ext → `CREATE_ENC`
→ `BIND_VI_CHN` to VI 1 → `ACTIVATE`), run after channel 0 is fully up, with its own size, level 3.0 and a
384 kbps VBR+ ceiling (`g_venc_sub_cfg` in `venc.c`). `stream.c`'s pump reads both channels into a ring each.
RTSP clients pick the substream with `/sub` or `/stream2`; every other path is the main stream, as before.
Setting it up is non-fatal: if any step fails, the camera runs with the main stream only, and
`--no-substream` turns it off. Measured on unit 1 (2026-12-19): both encoders leave the CPU idle (the encoding
is in hardware), about 2 MB more RAM in use, the substream at ~45 kbps on a still night scene.

### 1.4 SPS/PPS in the SDP

`DESCRIBE` answers with `profile-level-id` and `sprop-parameter-sets` from the encoder's own SPS and PPS
(`stream.c` keeps the newest pair it sees in front of a keyframe; right after boot `DESCRIBE` waits up to one
GOP for it). Without them go2rtc started its MSE stream with a 128x96 placeholder SPS until the real one came in
the stream, and browsers took the picture's shape from that placeholder: a 1080p picture shown as 1920x1440.

## 2. Important Discoveries & Kernel Fixes

### 2.1 The `ak_isp.ko` Divide-By-Zero Race Condition (Site A)
During early testing, the kernel log would continuously emit `Division by zero in kernel.` warnings during stream start.

- **Root Cause:** If stream capture (`vi_start_capture()` / `STREAMON`) begins before the AE module completes parameter initialization, the kernel ISP worker evaluates uninitialized frame timing denominators.
- **The Fix:** In `src/ak_rtsp/isp.c`, moving `ae_init_isp_params()` to execute strictly **before** `vi_set_channel_attr()` and `vi_start_capture()` completely closes the race condition.

### 2.2 Auto-Exposure Floor Bug (washed-out bright scenes)
The AE attr's public section starts with `pub[0] = exp_time_max` and `pub[1] = exp_time_min`.
Stock's own capture shows `{2284, 2}`: max = the 15 fps VTS, min = 2 lines. Earlier builds read
it the other way round. They treated the `2` as a "broken exp_time_max" and overwrote `pub[1]`
with 32767, later 1039, which actually raised the exposure **floor**. Bright scenes could never
expose short enough, which produced the flat, hazy look versus stock. `ak_rtsp` now leaves the
conf-loaded AE attr untouched (like stock). `ae.exp_max` and the dead-band/speed knobs are
optional live overrides where `0` means "use the conf value". Credit: armSeb (issue #2).

Related: the separately sent `SET_FRAME_RATE` used a 16-byte payload for what the driver reads
as a 24-byte struct. It has been removed, because each `sensor_isp.conf` subfile's AE block
already carries the full struct and is sent during pipeline init (day and night).

### 2.3 VENC Rate Control Optimization
Initial builds suffered from macroblocking during rapid motion. Reverse-engineering `anyka_ipc` revealed that the stock firmware uses **VBR+** mode instead of standard AVBR. Enabling VBR+ with adjusted QP bounds provides crisp 1080p video with low bitrates.

### 2.4 Noise Reduction Strength (`isp.nr3d_*`, `isp.nr1_*`, `isp.nr3d_keep_*`)
Sensor noise costs bitrate: every I-frame has to code it, and the P-frames spend bits on it that
motion then lacks. Measured on unit 1 (I-frames over RTSP, interleaved A/B runs, 2026-10-31):

- Each NR block in `sensor_isp.conf` (Bayer NR1, luma NR2, chroma UVNR, 3D-NR) holds a manual
  entry plus 16 linkage entries, one per doubling of analog gain (1x, 2x, 4x, ...). An entry's
  strength is its weight table `w[i] = round(1023 * exp(-256 * i^2 / calc_k))`, which the vendor
  tool computed from `calc_k`. Changing `calc_k` alone does nothing: the table has to be
  regenerated.
- The day profile hands over to night at about 7x gain, so in daylight only the 1x-4x entries are
  ever used. The vendor tuning keeps those weak and only turns NR up from 16x.
- Scaling the 3D-NR spatial luma strength (`ynr_calc_k`) by 4: I-frames 13-20% smaller, P-frame
  QP 1-3 lower, a picture closer to a clean low-gain reference, text still legible. By 16 it
  smears text. Scaling Bayer NR1 saves more bits but softens text. NR2 changes little, UVNR
  nothing. The temporal half of 3D-NR shows no effect at all, day or night, off or maxed (open
  question).
- The 3D-NR field `ynr_k` (0-15) is how much of the unfiltered picture is mixed back into the
  filtered one: higher is noisier, not stronger. The vendor night profile uses 2 below 16x gain,
  the day profile 10, 10 and 8 at 1x-4x, which is why the day NR is so weak.

`ak_rtsp` applies a multiplier per profile while it sends each subfile (startup and every
day/night switch), so the setting survives the full ISP reload a switch does:
`isp.nr3d_day` and `isp.nr3d_night` (default 4), `isp.nr1_day`, `isp.nr1_night` (default 1),
range 1-16, 1 = as shipped. At night (IR, about 12x gain) the encoder is already over its bitrate
budget, so a cleaner picture shows as lower QP rather than smaller frames: 3D-NR x4 lowers P-frame
QP by about 3 for 13% more bitrate and removes the blotchy grain without visible detail loss; x8
looks the same, and Bayer NR1 adds little (unit 2, 2026-11-01).

`isp.nr3d_keep_day` and `isp.nr3d_keep_night` replace `ynr_k` in every entry of that profile
(0-15, -1 = as shipped). Night defaults to 0: with x4 it cuts frame-to-frame noise by 21% and
P-frame QP from 36 to 30 at the same bitrate, makes flat areas almost as clean as a 40-frame
average (+5.5 dB) and keeps texture fidelity (+0.5 dB), with slightly softer edges. With x2 or x8
instead of x4 it loses texture. Day stays as shipped (-1) until it has been measured in daylight.
A change to the loaded profile is re-sent at once (modules 3 and 4 only); a change to the other
one applies at the next switch.

Side finding: the value `ak_rtsp` logs as `hw_exp` in the AE lines (and that `night.c`'s
`trigger_hw_exp`/`day_hw_exp` compare against) is the analog gain, 256 = 1x, not an exposure time.

---

## 3. Audio Subsystem (`audio.c`)

```
[Microphone Hardware]
        │
        ▼
[/dev/pcmC0D0c] (ak_pcm.ko)
        │
        ▼
[L16 / 8000 Hz / Mono PCM Capture Loop]
        │
        ▼
[RTP Audio Packets + RTCP Sender Reports] ──> VLC / Synology NAS Synced Audio
```

### 3.1 The PCM Ioctl Setter Discovery
The stock audio driver `/dev/pcmC0D0c` required a specific ioctl call before audio captures would succeed. 

Decompiling `ak_pcm.ko` in Ghidra revealed that ioctl `0x401c50e0` (which had been mistakenly presumed to be a parameter query "GET_PARS") is actually a **copy-from-user commit operation** that writes audio configuration into the kernel buffer. Replaying the structure correctly eliminated all audio read errors.

### 3.2 Audio-Video Synchronization (RTCP Sender Reports)
While `ffplay` tolerated simple RTP timestamps, VLC suffered from periodic audio dropouts. Implementing **RTCP Sender Reports** (SR packets sent every 5 seconds mapping RTP timestamps to NTP wall-clock time) resolved playback stutters, ensuring stable audio across all RTSP media players.

---

## 4. Day / Night & IR-Cut Solenoid Control (`ircut.c`, `night.c`)

The camera features an electromechanical IR-cut filter switched via dual GPIO solenoid pulses:
- **Day Mode:** IR-cut filter engaged (blocks infrared, accurate daytime colors).
- **Night Mode:** IR-cut filter disengaged + IR LED illuminator on.

At boot, a two-click polarity reset pulse initializes the physical solenoid to a known state.

On some units GPIO 70 (IR LED) is claimed by the `ak_leds` driver and can't be exported. In that
case the illuminator is driven through `/sys/class/leds/irled/brightness` instead (issue #3), and
a failed LED write is now logged rather than reported as success.

---

## 5. Two-Way Audio (Talkback)

```
[go2rtc / HA / Frigate] --RTSP backchannel (G.711 PCMA/PCMU, 8 kHz)--> [rtsp.c]
        --> G.711 decode --> jitter ring (audio.c) --> /dev/pcmC0D0p --> speaker
```

- **Signalling:** when DESCRIBE carries `Require: www.onvif.org/ver20/backchannel`, the SDP
  gets a third `m=audio` track (`streamid=2`, `a=sendonly`, PT 8/0). Both UDP and
  TCP-interleaved transports are supported. Other clients see the same SDP as before.
- **Why playback never worked before:** the PCM ioctls had been named from guesses. The real
  names (AK3918AV100 SDK `ak_pcm.h`, see `ak_ioctls.h`) show that the "SET_MODE(0) crashes the
  kernel" call was `RESUME` on a stream that had never been `PREPARE`d (0xE0, the same
  "commit params" step that fixed capture). The talkback thread replays stock's captured
  sequence: `SET_SOURCES(0)` → `PREPARE{8000 Hz, mono, 16-bit, 1024 B, n}` → `RESUME` →
  `SET_RATE` → `SET_GAIN(4)` → `SET_SOURCES(4 = DAC)`.
- **Behaviour:** the stream starts after 60 ms of buffered audio and is muted again after 1 s of
  silence. While it plays, the microphone track is muted (half-duplex, to avoid echo) unless
  `talk.duplex=1`.
- **Tuning (control port 8091):** `talk.gain`, `talk.src`, `talk.channels` (berobloom's
  working `aoplay` uses stereo), `talk.periods` (driver buffer depth; 4 × 64 ms by default),
  `talk.duplex`, plus `audio.mic_gain` (0–7, stock 2) for the microphone. These apply at the next
  talk activation.
