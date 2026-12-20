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

/* Video: per stream, a byte ring with every frame stored contiguously (a frame
 * that wouldn't fit before the end starts again at 0), plus an index of the
 * last VIDX frames. 1.5 MB holds ~7 s of the main stream at its 1.5 Mbps
 * target, several GOPs (I-frames up to ~134 KB seen on hardware); the
 * substream's 512 KB holds longer than that at its lower rate. */
#define VBYTES_MAIN (1536 * 1024)
#define VBYTES_SUB  (512 * 1024)
#define VIDX   128
/* Audio: the last AIDX mic periods (32 ms each, ~4 s). */
#define AIDX   128

typedef struct { uint32_t off, len; uint64_t ts_ms; int idr; } vent_t;

typedef struct {
    const char *name;
    uint32_t    bytes;
    int         active;          /* an encoder feeds it */
    uint8_t    *buf;
    vent_t      idx[VIDX];
    uint32_t    head, tail;      /* frames [tail, head) are valid */
    uint32_t    write;           /* byte offset of the next frame */
    uint8_t     sps[STREAM_PARAM_MAX], pps[STREAM_PARAM_MAX];
    size_t      sps_len, pps_len;
} vring_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static vring_t g_v[STREAM_COUNT] = {
    [STREAM_MAIN] = { .name = "main", .bytes = VBYTES_MAIN },
    [STREAM_SUB]  = { .name = "sub",  .bytes = VBYTES_SUB  },
};

static int16_t   g_apcm[AIDX][AUDIO_PERIOD_SAMPLES];
static size_t    g_an[AIDX];
static uint64_t  g_apos[AIDX];
static uint32_t  g_ahead, g_atail;
static uint64_t  g_asamples;           /* running mic sample count */

static vring_t *ring(int s) { return (s >= 0 && s < STREAM_COUNT) ? &g_v[s] : &g_v[STREAM_MAIN]; }

static int overlaps(const vent_t *e, uint32_t off, uint32_t len)
{
    return e->off < off + len && off < e->off + e->len;
}

/* Keeps the SPS (7) and PPS (8) the encoder puts in front of a keyframe, for
 * the SDP. They come first in the access unit, so the scan stops at the first
 * slice (1 or 5) instead of walking through the picture data. Caller holds
 * g_lock. */
static void remember_params(vring_t *r, const uint8_t *p, uint32_t len)
{
    uint32_t i = 0;
    while (i + 3 < len) {
        /* the next start code, 00 00 01 (a 4-byte 00 00 00 01 ends the same way) */
        if (!(p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1)) { i++; continue; }
        uint32_t start = i + 3;
        if (start >= len) return;
        int type = p[start] & 0x1f;
        if (type == 1 || type == 5) return;
        uint32_t end = start + 1;
        while (end + 2 < len && !(p[end] == 0 && p[end + 1] == 0 && (p[end + 2] == 1 || (end + 3 < len && p[end + 2] == 0 && p[end + 3] == 1))))
            end++;
        if (end + 2 >= len) end = len;
        uint32_t n = end - start;
        if (type == 7 && n <= STREAM_PARAM_MAX) { memcpy(r->sps, p + start, n); r->sps_len = n; }
        if (type == 8 && n <= STREAM_PARAM_MAX) { memcpy(r->pps, p + start, n); r->pps_len = n; }
        i = end;
    }
}

/* Caller holds g_lock. */
static void video_put(vring_t *r, const uint8_t *data, uint32_t len, uint64_t ts_ms, int idr)
{
    if (len == 0 || len > r->bytes / 2) {
        printf("[stream] %s: frame of %u bytes dropped (ring %u)\n", r->name, len, r->bytes);
        return;
    }
    if (idr) remember_params(r, data, len);
    if (r->write + len > r->bytes) r->write = 0;
    /* Drop every frame this one overwrites, and all older ones. After a wrap
     * the oldest frame (near the end) may not overlap while a newer one at
     * offset 0 does, so look at all of them, not just the oldest. */
    for (uint32_t s = r->tail; s < r->head; s++)
        if (overlaps(&r->idx[s % VIDX], r->write, len)) r->tail = s + 1;
    if (r->head - r->tail >= VIDX) r->tail = r->head - VIDX + 1;   /* index bounded */
    memcpy(r->buf + r->write, data, len);
    vent_t *e = &r->idx[r->head % VIDX];
    e->off = r->write; e->len = len; e->ts_ms = ts_ms; e->idr = idr;
    r->write += len;
    r->head++;
}

int stream_video_available(int s)
{
    if (s < 0 || s >= STREAM_COUNT) return 0;
    pthread_mutex_lock(&g_lock);
    int a = g_v[s].active;
    pthread_mutex_unlock(&g_lock);
    return a;
}

uint32_t stream_video_next(int s)
{
    pthread_mutex_lock(&g_lock);
    uint32_t h = ring(s)->head;
    pthread_mutex_unlock(&g_lock);
    return h;
}

static uint32_t last_idr_locked(const vring_t *r)
{
    for (uint32_t s = r->head; s > r->tail; s--)
        if (r->idx[(s - 1) % VIDX].idr) return s - 1;
    return r->head;
}

uint32_t stream_video_last_idr(int s)
{
    pthread_mutex_lock(&g_lock);
    uint32_t q = last_idr_locked(ring(s));
    pthread_mutex_unlock(&g_lock);
    return q;
}

int stream_video_get(int s, uint32_t *seq, uint8_t **buf, size_t *cap, stream_frame_t *info)
{
    pthread_mutex_lock(&g_lock);
    vring_t *r = ring(s);
    if (*seq < r->tail) {                       /* fell behind */
        *seq = last_idr_locked(r);
        pthread_mutex_unlock(&g_lock);
        return 2;
    }
    if (*seq >= r->head) { pthread_mutex_unlock(&g_lock); return 0; }
    const vent_t *e = &r->idx[*seq % VIDX];
    if (*cap < e->len) {
        uint8_t *nb = realloc(*buf, e->len);
        if (!nb) { pthread_mutex_unlock(&g_lock); return 0; }
        *buf = nb; *cap = e->len;
    }
    memcpy(*buf, r->buf + e->off, e->len);
    info->seq = *seq; info->len = e->len; info->ts_ms = e->ts_ms; info->idr = e->idr;
    (*seq)++;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int stream_video_params(int s, uint8_t *sps, size_t *sps_len, uint8_t *pps, size_t *pps_len)
{
    pthread_mutex_lock(&g_lock);
    const vring_t *r = ring(s);
    int known = r->sps_len > 0 && r->pps_len > 0;
    if (known) {
        memcpy(sps, r->sps, r->sps_len); *sps_len = r->sps_len;
        memcpy(pps, r->pps, r->pps_len); *pps_len = r->pps_len;
    }
    pthread_mutex_unlock(&g_lock);
    return known;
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

/* One encoder channel as the pump reads it. */
typedef struct {
    int       s;             /* STREAM_* */
    int       fd;
    uint32_t  chn_id;
    void     *virt;          /* mmap of the channel's bitstream ring */
    uint32_t  phys;          /* the kernel-virtual base its frame_offset counts from */
    int       max_len;
    uint32_t  frames;
    uint64_t  win_start, win_bytes;
    int       win_frames;
    uint64_t  win_ms;
} source_t;

/* Takes one frame from the channel if it has one: 1 = got one, 0 = none yet. */
static int pull(source_t *src)
{
    struct venc_stream_req req;
    memset(&req, 0, sizeof(req));
    req.chn_id = (int32_t)src->chn_id;
    req.len    = src->max_len;
    if (ioctl(src->fd, VENC_IOCTL_GET_STREAM, &req) < 0) {
        if (errno != EAGAIN && errno != EFAULT && errno != EINTR) {
            perror(src->s == STREAM_SUB ? "[stream] sub: VENC_IOCTL_GET_STREAM" : "[stream] VENC_IOCTL_GET_STREAM");
            return -1;
        }
        return 0;
    }
    const uint8_t *data = (const uint8_t *)src->virt + (req.frame_offset - src->phys);
    uint64_t ts = (uint64_t)req.ts_hi << 32 | (uint64_t)(uint32_t)req.ts_lo;
    int idr = req.frame_type_raw == FRAME_TYPE_I;
    vring_t *r = &g_v[src->s];

    pthread_mutex_lock(&g_lock);
    video_put(r, data, (uint32_t)req.len, ts, idr);
    pthread_mutex_unlock(&g_lock);

    if (ioctl(src->fd, VENC_IOCTL_RELEASE_STREAM, &req) < 0)
        perror("[stream] VENC_IOCTL_RELEASE_STREAM");

    if (idr || src->frames % 150 == 0)
        printf("[ak_rtsp] %s frame#%u type=%s len=%d ts=%u\n", r->name, src->frames,
               idr ? "I" : req.frame_type_raw == FRAME_TYPE_P ? "P" : "B",
               req.len, (uint32_t)(ts * 90));
    src->frames++;
    /* bitrate over 2 GOPs, from the encoder's own clock: see the old comment
     * in rtsp.c's history (a 1 s window alternated between I- and P-only). */
    if (src->win_start == 0) src->win_start = ts;
    src->win_bytes += (uint64_t)req.len;
    src->win_frames++;
    if (ts - src->win_start >= src->win_ms) {
        printf("[ak_rtsp] %s bitrate: %.0f kbps (%d frames, %llu bytes over %llums, ~2 GOPs)\n", r->name,
               (double)(src->win_bytes * 8) / (double)(ts - src->win_start), src->win_frames,
               (unsigned long long)src->win_bytes, (unsigned long long)(ts - src->win_start));
        src->win_start = ts; src->win_bytes = 0; src->win_frames = 0;
    }
    return 1;
}

static source_t g_src[STREAM_COUNT];
static int      g_nsrc;

static void *pump(void *arg)
{
    (void)arg;
    for (;;) {
        drain_audio();
        int got = 0, failed = 0;
        for (int i = 0; i < g_nsrc; i++) {
            int r = pull(&g_src[i]);
            if (r > 0) got = 1;
            if (r < 0) failed = 1;
        }
        /* A hard error on a channel gets a pause, as the single-channel pump
         * had; otherwise only wait when no channel had a frame. */
        if (failed) usleep(100000);
        else if (!got) usleep(2000);
    }
    return NULL;
}

static void add_source(int s, int fd, uint32_t chn_id, void *virt, uint32_t phys, int width, int height)
{
    source_t *src = &g_src[g_nsrc++];
    memset(src, 0, sizeof(*src));
    src->s = s; src->fd = fd; src->chn_id = chn_id; src->virt = virt; src->phys = phys;
    src->max_len = venc_max_frame_size(width, height);
    src->win_ms = (uint64_t)(ENC_GOP * 2) * 1000 / ENC_FPS;
    g_v[s].active = 1;
}

int stream_start(void)
{
    for (int s = 0; s < STREAM_COUNT; s++) {
        g_v[s].buf = malloc(g_v[s].bytes);
        if (!g_v[s].buf) { perror("[stream] malloc"); return -1; }
    }
    add_source(STREAM_MAIN, g_chn0_fd, 0, g_venc_virt, g_venc_phys, ENC_WIDTH, ENC_HEIGHT);
    if (g_chn1_fd >= 0)
        add_source(STREAM_SUB, g_chn1_fd, SUB_ENC_CHN, g_venc1_virt, g_venc1_phys, SUB_ENC_WIDTH, SUB_ENC_HEIGHT);

    pthread_t t;
    if (pthread_create(&t, NULL, pump, NULL) != 0) { perror("[stream] pthread_create"); return -1; }
    pthread_detach(t);
    printf("[stream] frame pump started (video rings: main %u KB%s, %d frames each; audio %d periods)\n",
           VBYTES_MAIN / 1024, g_chn1_fd >= 0 ? ", sub 512 KB" : ", no substream", VIDX, AIDX);
    return 0;
}
