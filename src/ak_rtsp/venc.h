#pragma once
#include <stdint.h>

/* One encoder channel's settings: the main stream (channel 0 on VI channel 0)
 * and the substream (channel 1 on VI channel 1). */
typedef struct {
    const char *name;
    const char *dev;        /* /dev/venc-chnN */
    uint32_t    chn_id;
    uint32_t    vi_chn;
    int         width, height, fps, gop;
    int         max_kbps;   /* VBR+ ceiling */
    int         level;      /* H.264 level x10 */
    uint32_t    venc_size;  /* bitstream ring (CREATE_POOL ext + mmap) */
} venc_cfg_t;

extern const venc_cfg_t g_venc_main_cfg;
extern const venc_cfg_t g_venc_sub_cfg;

/* Clear stale VENC channel state left by a previously killed anyka_ipc, on
 * both channels. Safe to call unconditionally — a clean channel is a no-op. */
void venc_reset_stale_channel(void);
void venc_reset_stale_channel_ex(const venc_cfg_t *cfg);

/* The main stream (channel 0, g_chn0_fd / g_venc_virt / g_venc_phys). */
/* VENC_IOCTL_QUERY_DMA → CREATE_POOL (ring) → CREATE_POOL (ext) → mmap. */
int venc_create_pool(void);
/* VENC_IOCTL_CREATE_ENC — configure H.264 Main 1920×1080 encoder. */
int venc_create_encoder(void);
/* VENC_IOCTL_BIND_VI_CHN — bind encoder channel 0 to VI channel 0 (kernel mode). */
int venc_bind_vi(void);
/* VENC_IOCTL_ACTIVATE — start frame production. */
int venc_activate(void);

/* The same four for any channel. */
int venc_create_pool_ex(const venc_cfg_t *cfg, int chn_fd, void **virt, uint32_t *kv_base);
int venc_create_encoder_ex(const venc_cfg_t *cfg, int chn_fd);
int venc_bind_vi_ex(const venc_cfg_t *cfg, int chn_fd);
int venc_activate_ex(const venc_cfg_t *cfg, int chn_fd);

/* Sets up the substream's encoder (channel 1); on success g_chn1_fd,
 * g_venc1_virt and g_venc1_phys are set. Non-fatal: -1 leaves them unset and
 * the camera runs with the main stream only. Call after channel 0 is active. */
int venc_open_sub(void);
