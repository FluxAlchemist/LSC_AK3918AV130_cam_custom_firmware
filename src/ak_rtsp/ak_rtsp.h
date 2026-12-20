#pragma once
/* Shared constants, device paths, and global state for the ak_rtsp binary.
 * All globals are defined in main.c and declared extern here so each
 * translation unit can access them without passing them as parameters. */

#include <stdint.h>
#include <stdbool.h>
#include <sys/mman.h>

/* -------------------------------------------------------------------------
 * Device paths
 * ------------------------------------------------------------------------- */
#define DEV_ISP         "/dev/isp-param-0"
#define DEV_SUBDEV      "/dev/v4l-subdev0"
#define DEV_VIDEO_MAIN  "/dev/video-0-0"
#define DEV_VIDEO_SUB   "/dev/video-0-1"
#define DEV_VIDEO_TD    "/dev/video-0-2"
#define DEV_VENC        "/dev/venc"
#define DEV_VENC_CHN0   "/dev/venc-chn0"
#define DEV_VENC_CHN1   "/dev/venc-chn1"
#define SENSOR_ISP_CONF "/tmp/sensor_isp.conf"
#define DEV_PCM_CAPTURE  "/dev/pcmC0D0c"  /* confirmed by isp_hook capture */
#define DEV_PCM_PLAYBACK "/dev/pcmC0D0p"  /* AoPlayPcmThread's fd — opened but unused */
#define DEV_PCM_LOOPBACK "/dev/pcmC0D0l"  /* LoopbackThread's fd — opened but unused */

/* -------------------------------------------------------------------------
 * Main channel encoding parameters (from _ht_hw_settings.ini / boot log)
 * ------------------------------------------------------------------------- */
#define ENC_WIDTH       1920
#define ENC_HEIGHT      1080
#define ENC_FPS         15
#define ENC_GOP         30
#define ENC_VENC_SIZE   777600   /* bitstream ring size observed in boot log */
#define ENC_RING_SIZE   4120384  /* H.264 1080p ring pool size from boot log */

/* -------------------------------------------------------------------------
 * Substream: encoder channel 1 on VI channel 1 (640x360, already captured for
 * the grab), served at rtsp://<camera>/sub. Same frame rate and GOP as the
 * main stream, so both have a keyframe every 2 s. Off with --no-substream; if
 * its encoder can't be set up the camera carries on with the main stream.
 * ------------------------------------------------------------------------- */
#define SUB_ENC_CHN        1
#define SUB_ENC_WIDTH      640
#define SUB_ENC_HEIGHT     360
#define SUB_ENC_KBPS       384
#define SUB_ENC_LEVEL      30       /* H.264 Level 3.0: 640x360 at 15 fps, with room */
#define SUB_ENC_VENC_SIZE  393216   /* bitstream ring: I-frames at this size stay well under 64 KB */

#define VI_BUF_COUNT    1        /* Only 1 buffer needed — kernel encode mode */

#define RTSP_SERVER_PORT 554

/* -------------------------------------------------------------------------
 * Global device file descriptors (defined in main.c)
 * ------------------------------------------------------------------------- */
extern int g_isp_fd;
extern int g_subdev;
extern int g_vid_main;
extern int g_vid_sub;
extern int g_vid_td;
extern int g_venc_fd;
extern int g_chn0_fd;
extern int g_chn1_fd;        /* substream encoder; -1 when it isn't running */

/* -------------------------------------------------------------------------
 * VENC DMA state (defined in main.c, populated by venc_create_pool)
 * ------------------------------------------------------------------------- */
extern void     *g_venc_virt;   /* userspace mmap of bitstream ring */
extern uint32_t  g_venc_phys;   /* physical base address of ring    */
extern void     *g_venc1_virt;  /* the same two for the substream    */
extern uint32_t  g_venc1_phys;

/* -------------------------------------------------------------------------
 * VI capture buffer state (defined in main.c, populated by vi_start_capture)
 * ------------------------------------------------------------------------- */
extern void     *g_vi_bufs[VI_BUF_COUNT];
extern uint32_t  g_vi_buf_sizes[VI_BUF_COUNT];

#define VI_SUB_BUF_COUNT 2
extern void     *g_vi_sub_bufs[VI_SUB_BUF_COUNT];
extern uint32_t  g_vi_sub_buf_sizes[VI_SUB_BUF_COUNT];
extern uint32_t  g_vi_sub_mmap_offsets[VI_SUB_BUF_COUNT]; /* QUERYBUF.m_offset — used in QBUF/re-QBUF */

#define VI_TD_BUF_COUNT  2
extern void     *g_vi_td_bufs[VI_TD_BUF_COUNT];
extern uint32_t  g_vi_td_buf_sizes[VI_TD_BUF_COUNT];
