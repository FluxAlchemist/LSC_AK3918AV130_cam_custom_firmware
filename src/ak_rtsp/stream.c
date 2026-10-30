#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/ioctl.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "audio.h"
#include "stream.h"

/* Video: a byte ring with every frame stored contiguously (a frame that
 * wouldn't fit before the end starts again at 0), plus an index of the last
 * VIDX frames. 1.5 MB holds ~7 s at the 1.5 Mbps target, several GOPs
 * (I-frames up to ~134 KB seen on hardware). */
#define VBYTES (1536 * 1024)
#define VIDX   128
/* Audio: the last AIDX mic periods (32 ms each, ~4 s). */
#define AIDX   128

typedef struct { uint32_t off, len; uint64_t ts_ms; int idr; } vent_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t  *g_vbuf;
static vent_t    g_vidx[VIDX];
static uint32_t  g_vhead, g_vtail;     /* frames [tail, head) are valid */
static uint32_t  g_vwrite;             /* byte offset of the next frame */

static int16_t   g_apcm[AIDX][AUDIO_PERIOD_SAMPLES];
static size_t    g_an[AIDX];
static uint64_t  g_apos[AIDX];
static uint32_t  g_ahead, g_atail;
static uint64_t  g_asamples;           /* running mic sample count */

static int overlaps(const vent_t *e, uint32_t off, uint32_t len)
{
    return e->off < off + len && off < e->off + e->len;
}

/* Caller holds g_lock. */
static void video_put(const uint8_t *data, uint32_t len, uint64_t ts_ms, int idr)
{
    if (len == 0 || len > VBYTES / 2) {
        printf("[stream] frame of %u bytes dropped (ring %u)\n", len, VBYTES);
        return;
    }
    if (g_vwrite + len > VBYTES) g_vwrite = 0;
    /* Drop every frame this one overwrites, and all older ones. After a wrap
     * the oldest frame (near the end) may not overlap while a newer one at
     * offset 0 does, so look at all of them, not just the oldest. */
    for (uint32_t s = g_vtail; s < g_vhead; s++)
        if (overlaps(&g_vidx[s % VIDX], g_vwrite, len)) g_vtail = s + 1;
    if (g_vhead - g_vtail >= VIDX) g_vtail = g_vhead - VIDX + 1;   /* index bounded */
    memcpy(g_vbuf + g_vwrite, data, len);
    vent_t *e = &g_vidx[g_vhead % VIDX];
    e->off = g_vwrite; e->len = len; e->ts_ms = ts_ms; e->idr = idr;
    g_vwrite += len;
    g_vhead++;
}

uint32_t stream_video_next(void)
{
    pthread_mutex_lock(&g_lock);
    uint32_t h = g_vhead;
    pthread_mutex_unlock(&g_lock);
    return h;
}

static uint32_t last_idr_locked(void)
{
    for (uint32_t s = g_vhead; s > g_vtail; s--)
        if (g_vidx[(s - 1) % VIDX].idr) return s - 1;
    return g_vhead;
}

uint32_t stream_video_last_idr(void)
{
    pthread_mutex_lock(&g_lock);
    uint32_t s = last_idr_locked();
    pthread_mutex_unlock(&g_lock);
    return s;
}

int stream_video_get(uint32_t *seq, uint8_t **buf, size_t *cap, stream_frame_t *info)
{
    pthread_mutex_lock(&g_lock);
    if (*seq < g_vtail) {                       /* fell behind */
        *seq = last_idr_locked();
        pthread_mutex_unlock(&g_lock);
        return 2;
    }
    if (*seq >= g_vhead) { pthread_mutex_unlock(&g_lock); return 0; }
    const vent_t *e = &g_vidx[*seq % VIDX];
    if (*cap < e->len) {
        uint8_t *nb = realloc(*buf, e->len);
        if (!nb) { pthread_mutex_unlock(&g_lock); return 0; }
        *buf = nb; *cap = e->len;
    }
    memcpy(*buf, g_vbuf + e->off, e->len);
    info->seq = *seq; info->len = e->len; info->ts_ms = e->ts_ms; info->idr = e->idr;
    (*seq)++;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

uint32_t stream_audio_next(void)
{
    pthread_mutex_lock(&g_lock);
    uint32_t h = g_ahead;
    pthread_mutex_unlock(&g_lock);
    return h;
}

int stream_audio_get(uint32_t *seq, int16_t *pcm, size_t max, size_t *n, uint64_t *sample_pos)
{
    pthread_mutex_lock(&g_lock);
    if (*seq < g_atail) { *seq = g_ahead; pthread_mutex_unlock(&g_lock); return 2; }
    if (*seq >= g_ahead) { pthread_mutex_unlock(&g_lock); return 0; }
    uint32_t k = *seq % AIDX;
    size_t cnt = g_an[k] < max ? g_an[k] : max;
    memcpy(pcm, g_apcm[k], cnt * sizeof(int16_t));
    *n = cnt;
    *sample_pos = g_apos[k];
    (*seq)++;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

/* -------------------------------------------------------------------------
 * The pump: the only GET_STREAM/RELEASE_STREAM caller. Also the one place
 * that logs frames and the bitrate (it used to be the per-client send path).
 * ------------------------------------------------------------------------- */
static void drain_audio(void)
{
    int16_t pcm[AUDIO_PERIOD_SAMPLES];
    size_t n = 0;
    while (audio_get_frame(pcm, AUDIO_PERIOD_SAMPLES, &n) > 0) {
        pthread_mutex_lock(&g_lock);
        if (g_ahead - g_atail >= AIDX) g_atail++;
        uint32_t k = g_ahead % AIDX;
        memcpy(g_apcm[k], pcm, n * sizeof(int16_t));
        g_an[k] = n;
        g_apos[k] = g_asamples;
        g_asamples += n;
        g_ahead++;
        pthread_mutex_unlock(&g_lock);
    }
}

static void *pump(void *arg)
{
    (void)arg;
    const int max_len = venc_max_frame_size(ENC_WIDTH, ENC_HEIGHT);
    uint32_t frames = 0;
    /* bitrate over 2 GOPs, from the encoder's own clock: see the old comment
     * in rtsp.c's history (a 1 s window alternated between I- and P-only). */
    uint64_t win_start = 0, win_bytes = 0;
    int win_frames = 0;
    const uint64_t win_ms = (uint64_t)(ENC_GOP * 2) * 1000 / ENC_FPS;

    for (;;) {
        drain_audio();

        struct venc_stream_req req;
        memset(&req, 0, sizeof(req));
        req.chn_id = 0;
        req.len    = max_len;
        if (ioctl(g_chn0_fd, VENC_IOCTL_GET_STREAM, &req) < 0) {
            if (errno != EAGAIN && errno != EFAULT && errno != EINTR) {
                perror("[stream] VENC_IOCTL_GET_STREAM");
                usleep(100000);
            } else
                usleep(2000);
            continue;
        }
        const uint8_t *data = (const uint8_t *)g_venc_virt + (req.frame_offset - g_venc_phys);
        uint64_t ts = (uint64_t)req.ts_hi << 32 | (uint64_t)(uint32_t)req.ts_lo;
        int idr = req.frame_type_raw == FRAME_TYPE_I;

        pthread_mutex_lock(&g_lock);
        video_put(data, (uint32_t)req.len, ts, idr);
        pthread_mutex_unlock(&g_lock);

        if (ioctl(g_chn0_fd, VENC_IOCTL_RELEASE_STREAM, &req) < 0)
            perror("[stream] VENC_IOCTL_RELEASE_STREAM");

        if (idr || frames % 150 == 0)
            printf("[ak_rtsp] frame#%u type=%s len=%d ts=%u\n", frames,
                   idr ? "I" : req.frame_type_raw == FRAME_TYPE_P ? "P" : "B",
                   req.len, (uint32_t)(ts * 90));
        frames++;
        if (win_start == 0) win_start = ts;
        win_bytes += (uint64_t)req.len;
        win_frames++;
        if (ts - win_start >= win_ms) {
            printf("[ak_rtsp] bitrate: %.0f kbps (%d frames, %llu bytes over %llums, ~2 GOPs)\n",
                   (double)(win_bytes * 8) / (double)(ts - win_start), win_frames,
                   (unsigned long long)win_bytes, (unsigned long long)(ts - win_start));
            win_start = ts; win_bytes = 0; win_frames = 0;
        }
    }
    return NULL;
}

int stream_start(void)
{
    g_vbuf = malloc(VBYTES);
    if (!g_vbuf) { perror("[stream] malloc"); return -1; }
    pthread_t t;
    if (pthread_create(&t, NULL, pump, NULL) != 0) { perror("[stream] pthread_create"); return -1; }
    pthread_detach(t);
    printf("[stream] frame pump started (video ring %u KB, %d frames; audio %d periods)\n",
           VBYTES / 1024, VIDX, AIDX);
    return 0;
}
