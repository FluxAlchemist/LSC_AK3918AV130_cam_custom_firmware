#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#include "ak_ioctls.h"
#include "isp.h"
#include "ae.h"

/* -------------------------------------------------------------------------
 * AE init — kernel-driven, ticked from userspace.
 *
 * Root cause of the oscillation we saw with a userspace P-controller:
 * ground-truth isp_hook captures of stock anyka_ipc (ExtractedData/ae_dump*.log)
 * show it calls SET_EXPOSURE exactly ONCE at startup (priv[exp=2 type=1]) and
 * NEVER calls AE_SUSPEND. It then just polls GET_EXPOSURE/GET_AE_RUN_INFO at
 * ~15Hz forever and lets the ISP kernel's own AE state machine converge —
 * smoothly and monotonically every time (e.g. lum 25->43->47->48->49,
 * hw_exp 648->1297->1442->1442->1442, gain flat 1.0x, no overshoot).
 *
 * Our previous approach called AE_SUSPEND(1) to kill that already-tuned
 * kernel algorithm and replaced it with a from-scratch 0.67x/1.5x ratio
 * P-controller with no delay compensation or filtering — a worse
 * reimplementation of something the hardware already does correctly. That
 * mismatch (not a second competing control loop) produced the strobe/
 * oscillation. Fix: don't suspend AE, don't write our own exposure values —
 * just tick GET_EXPOSURE like anyka_ipc does and let the on-chip AE run.
 *
 * AWB_EX struct size: 5124 bytes (0x1404), confirmed by Ghidra from
 * Isp_Struct_len table. isp_reapply_awb_ex() reads the correct payload from
 * sensor_isp.conf (module 0x13, offset +0x7e4) — see isp.c.
 *
 * WB struct: 0x7e0 bytes, layout confirmed by Ghidra (ak_vpss_set_mwb_attr).
 *   bytes  8-11: wb_type=1 (MANUAL)
 *   bytes 12-13: R_gain u16 (256=1x) = 460 (1.80x)
 *   bytes 14-15: G_gain u16 (256=1x) = 256 (reference)
 *   bytes 16-17: B_gain u16 (256=1x) = 504 (1.97x)
 * ------------------------------------------------------------------------- */

#define AE_TICK_US        66000 /* ~15Hz — matches anyka_ipc's GET_EXPOSURE tick rate */
#define AE_WINDOW_TICKS       15 /* ~1s window (15 ticks @ ~66ms) for min/max/peak stats */

static volatile int g_ae_running;
static pthread_t    g_ae_tid;

/* Latest AE sample, updated every tick — read by night.c's day/night monitor
 * so it doesn't need its own ISP polling loop. -1 lum = no sample yet. */
static volatile int      g_last_lum      = -1;
static volatile uint32_t g_last_hw_exp   = 0;
static volatile uint32_t g_last_hw_sgain = 0;
static volatile uint32_t g_last_hw_isp   = 0;

int ae_get_last_stats(int *lum, uint32_t *hw_exp, uint32_t *hw_sgain, uint32_t *hw_isp)
{
    if (g_last_lum < 0) return -1;
    *lum      = g_last_lum;
    *hw_exp   = g_last_hw_exp;
    *hw_sgain = g_last_hw_sgain;
    *hw_isp   = g_last_hw_isp;
    return 0;
}

void ae_report_stats(int lum, uint32_t hw_exp, uint32_t hw_sgain, uint32_t hw_isp)
{
    g_last_lum      = lum;
    g_last_hw_exp   = hw_exp;
    g_last_hw_sgain = hw_sgain;
    g_last_hw_isp   = hw_isp;
}

/* Live-tunable AE parameters, exposed for control.c. Plain (non-volatile)
 * struct: written wholesale by ae_set_tuning() (control thread) and read
 * wholesale by ae_loop()/ae_get_tuning() (AE thread). A torn read is possible
 * in theory but harmless here — this only affects a human-driven debug/tuning
 * path, not correctness-critical control flow, so a mutex isn't worth the
 * complexity (matches this codebase's existing volatile-globals-no-mutex
 * convention for AE/night state). */
/*
 * Exposure attr public section layout (pub = expo + 0x1c), from stock
 * anyka_ipc (found by armSeb, issue #2): ak_vpss_wait_exp_stable() logs
 * pub+0x00 as "exp_time_max" and pub+0x20 as "exp_step";
 * ak_vpss_set_ae_attr() validates two exp_time words, then six gains
 * (>=256), then exp_step:
 *   pub[0] exp_time_max   (conf: 2284 = VTS @15fps)
 *   pub[1] exp_time_min   (conf: 2)
 *   pub[2..7] gains, pub[8] exp_step
 *   pub[9] stable_range, pub[10] hold_range, pub[11] speed, pub[12] target lumi
 *
 * Earlier builds wrote exp_max into pub[1] — i.e. they raised the exposure
 * FLOOR to 1039 lines (32767 before that), so bright scenes could never
 * expose short enough: washed-out, flat, "hazy" images versus stock. The
 * conf's pub[1]=2 is a sane 2-line minimum, not a broken max. Stock never calls
 * ak_vpss_set_ae_attr() at all — it sends the conf's AE block as-is
 * (isp_pipeline_init(), module 0x14) — so the defaults are now "no
 * override". The dead-band/speed overrides were tuning around hunting that
 * the bogus floor itself likely caused; they stay live-tunable if needed.
 */
static ae_tuning_t g_tuning = { .stable_range = 0, .hold_range = 0, .speed = 0,
                                 .exp_max = 0, .enabled = 1 };

void ae_get_tuning(ae_tuning_t *out) { *out = g_tuning; }

int ae_set_tuning(const ae_tuning_t *in)
{
    g_tuning = *in;

    /* Nothing overridden: leave the conf-loaded AE attr untouched (stock). */
    if (g_tuning.exp_max <= 0 && g_tuning.stable_range <= 0 &&
        g_tuning.hold_range <= 0 && g_tuning.speed <= 0)
        return 0;

    static uint8_t expo[0x720];
    memset(expo, 0, sizeof(expo));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) return -1;
    uint32_t *pub = (uint32_t *)(expo + 0x1c);
    /* pub[1] (exp_time_min) is never written, like stock. */
    if (g_tuning.exp_max > 0)      pub[0]  = (uint32_t)g_tuning.exp_max;
    if (g_tuning.stable_range > 0) pub[9]  = (uint32_t)g_tuning.stable_range;
    if (g_tuning.hold_range > 0)   pub[10] = (uint32_t)g_tuning.hold_range;
    if (g_tuning.speed > 0)        pub[11] = (uint32_t)g_tuning.speed;
    return isp_tunnel(ISP_INNER_SET_EXPOSURE, expo);
}

/* One-time ISP parameter setup (exposure, frame-rate/sensor-fps, AWB_EX,
 * 3D NR ref). MUST be called before vi_set_channel_attr()/vi_start_capture()
 * (i.e. before STREAMON), not just "early" relative to venc bind.
 *
 * Verified via anyka_ipc's own strace capture (2026-07-14,
 * ExtractedData/strace_ioctl_anyka_ipc_combined_capture/): stock issues
 * every one of these ISP tunnel calls (including SET_FRAME_RATE/
 * SET_SENSOR_FPS) BEFORE it ever touches a VI channel (crop/S_FMT), let
 * alone STREAMON. ak_rtsp used to call this from ae_start() — after
 * vi_start_capture() — which left the ISP driver's per-channel cached-fps
 * field (camera_device+0x40 / the gate flag at +0x44 in ak_isp.ko) still at
 * its zeroed default when the first VI frame interrupt landed, hitting a
 * `1000/0` in the closed-source driver's _send_frame_or_slice_to_bridge and
 * ak_vb2_start_streaming ("Division by zero in kernel." dmesg spam).
 * Matching stock's ordering closes the race
 * at the source instead of patching around it. */
int ae_init_isp_params(void)
{
    static uint8_t expo[0x720];
    memset(expo, 0, sizeof(expo));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) {
        fprintf(stderr, "[ae] get_exposure_attr failed\n");
        return -1;
    }
    uint32_t *priv = (uint32_t *)expo;
    uint32_t *pub  = (uint32_t *)(expo + 0x1c);
    printf("[ae] init: priv[exp=%u type=%u sgain=%u] pub[emax=%u emin=%u]\n",
           priv[1], priv[2], priv[3], pub[0], pub[1]);
    /* pub[8..12] = exp_step, exp_stable_range, exp_hold_range, exp_speed,
     * anti_flicker_target_lumi. Never touched before
     * now — log the raw sensor_isp.conf defaults so we know what we're
     * overriding below. */
    printf("[ae] init: pub[step=%u stable_range=%u hold_range=%u speed=%u "
           "anti_flicker_lumi=%u] (raw defaults from sensor_isp.conf)\n",
           pub[8], pub[9], pub[10], pub[11], pub[12]);

    /* Apply any live overrides (control.c, see ae_set_tuning()). With the
     * default all-zero tuning this is a no-op and the conf-loaded AE attr is
     * left exactly as stock leaves it. Never widen the gain ceilings
     * (pub[3]/[5]/[7]): extra headroom stock doesn't have made the on-chip AE
     * swing into high gain and hunt on sudden brightness steps. */
    if (ae_set_tuning(&g_tuning) != 0) {
        fprintf(stderr, "[ae] set_exposure_attr failed\n");
        return -1;
    }

    /* Read back to confirm the driver actually accepted these values —
     * some ISP fields silently clamp/reject out-of-range writes. */
    memset(expo, 0, sizeof(expo));
    if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) == 0) {
        uint32_t *pub2 = (uint32_t *)(expo + 0x1c);
        printf("[ae] readback: pub[emax=%u emin=%u step=%u stable_range=%u hold_range=%u speed=%u]\n",
               pub2[0], pub2[1], pub2[8], pub2[9], pub2[10], pub2[11]);
    }

    /* No manual SET_WB here. The conf's WB block (module 0x13, sent by
     * isp_pipeline_init()) already carries the same 460/256/504 gains plus
     * the AWB parameters after them; isp_set_wb_manual() zeroes those, and
     * that caused the ~256-frame "Division by zero" burst in aec_work after
     * STREAMON (hardware A/B tests 2026-10-29). Stock sends WB once, from the
     * conf. */

    /* Frame timing — the full 24-byte FRAME_RATE struct from the conf's AE
     * block was already sent by isp_pipeline_init() (stock isp_set_attr,
     * module 0x14). The old hardcoded uint32_t[4] {15,2284,8,15} sent here
     * was 8 bytes short of that struct, so the driver read stack garbage for
     * the low-light max_exp_time / switch-back gain. Only the sensor fps
     * remains, taken from that same conf struct like stock init_fps_info(). */
    if (isp_apply_conf_sensor_fps() == 0)
        printf("[ae] SET_SENSOR_FPS OK (%u fps from sensor_isp.conf)\n", isp_conf_fps());

    /* AWB_EX — correct 5124-byte payload from sensor_isp.conf.
     * Previous 16/256-byte buffers caused EFAULT; kernel reads 0x1404 bytes. */
    isp_reapply_awb_ex();

    /* 3D NR reference frame dimensions */
    uint32_t nr_ref[2] = {1920, 1080};
    if (isp_tunnel(ISP_INNER_3D_NR_REF, nr_ref) == 0)
        printf("[ae] 3D_NR_REF OK\n");

    return 0;
}

/* Windowed AE diagnostics: sample lum/hw_exp every tick (~15Hz) instead of
 * once every ~1.3s, and summarize each ~1s window as min/max/last plus a
 * "reversal" count (how many times lum changed direction within the
 * window) so real high-frequency hunting is visible even though we only
 * print once per window. A window with reversals >= ~4-6 or a lum
 * min/max spread that swings between near-black and near-white is
 * oscillation; a window that's flat (spread small, reversals 0-1) is
 * genuinely stable. */
static void *ae_loop(void *arg)
{
    uint8_t  run_info[36];
    static uint8_t expo[0x720];
    int      tick = 0;

    int      win_n = 0;
    int      lum_min = 256, lum_max = -1, lum_last = -1, lum_prev = -1;
    uint32_t exp_min = 0xffffffffu, exp_max = 0;
    int      reversals = 0;
    int      dir = 0; /* -1 falling, 0 unknown/flat, +1 rising */

    (void)arg;
    printf("[ae] hardware AE tick started (~15Hz GET_EXPOSURE, no writes, no suspend — "
           "on-chip AE has exclusive control, matching anyka_ipc)\n");

    while (g_ae_running) {
        usleep(AE_TICK_US);

        /* control.c's "ae.enabled=0" freezes exposure at whatever it
         * currently is (skip the tick entirely) for A/B testing AE on vs
         * off without recompiling. Last known stats keep being returned by
         * ae_get_last_stats() unchanged. */
        if (!g_tuning.enabled) continue;

        /* GET_EXPOSURE is the tick that advances the ISP's on-chip AE state
         * machine — see the header comment. We never write it back. */
        memset(expo, 0, sizeof(expo));
        if (isp_tunnel(ISP_INNER_GET_EXPOSURE, expo) != 0) continue;

        memset(run_info, 0, sizeof(run_info));
        if (isp_tunnel(ISP_INNER_GET_AE_RUN_INFO, run_info) != 0) continue;

        int      lum      = run_info[0];
        uint32_t hw_exp   = *(uint32_t *)(run_info + 4);
        uint32_t hw_sgain = *(uint32_t *)(run_info + 8);
        uint32_t hw_isp   = *(uint32_t *)(run_info + 12);

        ae_report_stats(lum, hw_exp, hw_sgain, hw_isp);

        if (lum < lum_min) lum_min = lum;
        if (lum > lum_max) lum_max = lum;
        if (hw_exp < exp_min) exp_min = hw_exp;
        if (hw_exp > exp_max) exp_max = hw_exp;
        lum_last = lum;

        if (lum_prev >= 0 && lum != lum_prev) {
            int new_dir = (lum > lum_prev) ? 1 : -1;
            if (dir != 0 && new_dir != dir) reversals++;
            dir = new_dir;
        }
        lum_prev = lum;
        win_n++;

        if (++tick < AE_WINDOW_TICKS) continue;
        tick = 0;

        uint32_t priv_exp = ((uint32_t *)expo)[1];

        printf("[ae] window n=%2d  lum[min=%3d max=%3d last=%3d]  "
               "hw_exp[min=%5u max=%5u]  reversals=%d  sgain=%.1fx isp=%.1fx priv_exp=%u%s\n",
               win_n, lum_min, lum_max, lum_last, exp_min, exp_max, reversals,
               hw_sgain/256.0f, hw_isp/256.0f, priv_exp,
               (reversals >= 4 || lum_max - lum_min >= 100) ? "  <-- HUNTING" : "");

        win_n = 0; lum_min = 256; lum_max = -1; lum_prev = -1;
        exp_min = 0xffffffffu; exp_max = 0; reversals = 0; dir = 0;
    }

    printf("[ae] hardware AE tick stopped\n");
    return NULL;
}

int ae_start(void)
{
    /* ISP param setup already done by ae_init_isp_params() (called before
     * vi_start_capture() -- see that function's comment). This just spins
     * up the polling thread. */
    g_ae_running = 1;
    if (pthread_create(&g_ae_tid, NULL, ae_loop, NULL) != 0) {
        perror("[ae] pthread_create");
        g_ae_running = 0;
        return -1;
    }
    return 0;
}

void ae_stop(void)
{
    g_ae_running = 0;
    pthread_join(g_ae_tid, NULL);
}
