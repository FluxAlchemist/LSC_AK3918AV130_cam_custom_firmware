#pragma once

#include <stdint.h>

/* Load the GC20C3 sensor I2C register table from /tmp/sensor_isp.conf and
 * program it into the sensor via ioctl on /dev/v4l-subdev0. */
int isp_load_sensor_conf(void);

/* Program all 24 ISP image-pipeline modules from /tmp/sensor_isp.conf via
 * the tunnel ioctl on /dev/isp-param-0. */
int isp_pipeline_init(void);

/* Program the NIGHT ISP calibration — a real, separate 24-module subfile
 * (mode=1) found concatenated after the day subfile inside the same
 * sensor_isp.conf, not a separate file. See isp.c's comment above
 * isp_pipeline_init_night() for the full discovery trail. Call this
 * instead of isp_pipeline_init() when entering night mode; call
 * isp_pipeline_init() again to restore day. Returns -1 (and logs, without
 * sending anything) if the second subfile isn't present or doesn't
 * validate as mode=1 — never sends unverified data. */
int isp_pipeline_init_night(void);

/* FRAME_RATE struct (6 x u32, 24 bytes) of the AE block (module 0x14,
 * +0x724) last sent by isp_pipeline_init()/isp_pipeline_init_night():
 * {high_light_fps, high_light_max_exp_time, to_low_light_gain,
 *  low_light_fps,  low_light_max_exp_time,  to_high_light_gain}.
 * isp_conf_fps() returns its first field (0 if no subfile loaded yet). */
uint32_t isp_conf_fps(void);

/* Program the sensor fps from that conf struct, like stock anyka_ipc's
 * init_fps_info() does right after loading the AE block. */
int isp_apply_conf_sensor_fps(void);

/* Re-send the AWB_EX sub-payload (5124 bytes at module-0x13 block offset +0x7e4)
 * from sensor_isp.conf. Needed in ae_setup() because 256-byte stub buffers
 * cause EFAULT — the kernel reads all 5124 bytes via copy_from_user. */
int isp_reapply_awb_ex(void);

/* Shared ISP tunnel call — wraps ioctl(g_isp_fd, ISP_IOCTL_CMD, {flag=1,
 * inner_cmd, payload}). Used by ae.c and night.c for runtime AE/WB/frame-rate
 * control (isp.c's own pipeline-init code uses the ISP_SEND macro directly
 * since it iterates over module blocks with computed offsets). */
int isp_tunnel(uint32_t inner_cmd, void *payload);

/* Set manual white balance gains (256 = 1.0x). Used at startup (day WB) and
 * by night.c when switching day/night (night mode uses neutral gains since
 * color is meaningless under IR illumination). */
int isp_set_wb_manual(uint16_t r_gain, uint16_t g_gain, uint16_t b_gain);

/* Live-tunable picture controls (-50..50, matching anyka_ipc's own UI
 * slider range). All GET-modify-SET against real hardware, verified via
 * Ghidra disassembly (not just decompiled C, which proved unreliable for
 * exact field offsets/case numbers in this area — see isp.c's comments on
 * each function for the full trace and what's verified vs. what's a known
 * gap):
 *   - saturation/contrast: small "effect" struct (module 0x0f).
 *   - brightness: the LIVE 0x720-byte exposure-attr struct ae.c's AE
 *     thread also polls — a different, riskier mechanism than the other
 *     three; see isp_set_brightness()'s comment for the safety reasoning.
 *   - sharpness: rescales most of a ~46KB blob (module 0x0b) from a cached
 *     baseline; a secondary 16-group sub-block is a known, documented gap
 *     (not the dominant visual effect). */
int isp_set_saturation(int value);
int isp_set_contrast(int value);
int isp_set_brightness(int value);
int isp_set_sharpness(int value);

/* Forget cached picture-control baselines — call after any full pipeline
 * reload (isp_pipeline_init()/isp_pipeline_init_night()) so a subsequent
 * slider move computes its delta against the freshly-loaded calibration,
 * not a stale one captured before the reload. See isp.c for detail. */
void isp_reset_picture_baselines(void);

/* NR strength per profile (night = 0 day, 1 night), a calc_k multiplier
 * (1 = as shipped, 1..16) with the weight tables regenerated. ISP_NR_3D =
 * 3D-NR spatial luma (ynr), ISP_NR_1 = Bayer NR1. Applied on every load of
 * that subfile, and re-sent live by isp_set_nr() when that subfile is the
 * loaded one. See isp.c for the measurements behind the defaults.
 * ISP_NR_KEEP is not a multiplier: it replaces the 3D-NR ynr_k of every
 * entry (how much of the unfiltered picture is mixed back, 0..15; -1 = as
 * shipped). isp_nr_range() gives each kind's valid values.
 * isp_set_nr: -1 = bad value or re-send failed (the value is kept). */
enum { ISP_NR_3D, ISP_NR_1, ISP_NR_KEEP, ISP_NR_KINDS };
#define ISP_NR3D_DAY_DEFAULT    4
#define ISP_NR1_DAY_DEFAULT     1
#define ISP_NRKEEP_DAY_DEFAULT  (-1)
#define ISP_NR3D_NIGHT_DEFAULT  4
#define ISP_NR1_NIGHT_DEFAULT   1
#define ISP_NRKEEP_NIGHT_DEFAULT 0
#define ISP_NR_MAX              16
#define ISP_NRKEEP_MAX          15
void isp_nr_range(int kind, int *lo, int *hi);
int isp_set_nr(int night, int kind, int x);
int isp_get_nr(int night, int kind);
