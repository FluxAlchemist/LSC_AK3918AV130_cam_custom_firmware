/* Host-side harness: runs rtsp.c's real request handling (incl. Digest auth)
 * and stream.c's frame distribution on the PC with the camera hardware
 * stubbed out, so RTSP clients can be pointed at it without a camera:
 *   make test-rtsp-host            (builds test_rtsp_host, x86_64 Linux)
 *   wsl ./test_rtsp_host 8554 auth.conf [tune.conf]
 * Two fake encoders (main on fd 100, the substream on fd 101) deliver 15 fps
 * H.264-shaped frames each (SPS+PPS+IDR every 30 frames, ~30 KB; P-frames
 * ~6 KB in between; each a valid Annex-B NAL sequence, not decodable video;
 * the SPS starts like a real one: Main profile, level 4.0 resp. 3.0) and the fake mic a 256-sample period every
 * 32 ms, so several clients, stalls and skips can be tested. Talkback audio
 * is counted and logged. control.c runs too (with the tuning modules stubbed),
 * so the local socket's VIDEO/AV/TALK serve webd_host the same way. */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "ae.h"
#include "audio.h"
#include "control.h"
#include "isp.h"
#include "night.h"
#include "rtsp.h"
#include "rtsp_auth.h"
#include "stream.h"

int       g_chn0_fd = 100;
int       g_chn1_fd = 101;
void     *g_venc_virt;
uint32_t  g_venc_phys;
void     *g_venc1_virt;
uint32_t  g_venc1_phys;

static uint8_t g_frame[2][64 * 1024];

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static size_t nal(uint8_t *p, uint8_t hdr, size_t len, uint8_t fill)
{
    p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 1; p[4] = hdr;
    memset(p + 5, fill, len);
    return 5 + len;
}

/* Replaces libc's ioctl: the only callers are stream.c's VENC GET_STREAM /
 * RELEASE_STREAM. One frame every 66.7 ms, EAGAIN in between. */
int ioctl(int fd, int req, ...)
{
    static double t0[2], next[2];
    static uint32_t count[2];
    int c = fd == g_chn1_fd ? 1 : 0;
    uint8_t *frame = g_frame[c];
    if ((unsigned)req != (unsigned)VENC_IOCTL_GET_STREAM) return 0;   /* RELEASE */
    double t = now_ms();
    if (!t0[c]) { t0[c] = next[c] = t; }
    if (t < next[c]) { errno = EAGAIN; return -1; }
    next[c] += 1000.0 / ENC_FPS;
    va_list ap;
    va_start(ap, req);
    struct venc_stream_req *r = va_arg(ap, struct venc_stream_req *);
    va_end(ap);
    size_t len = 0;
    uint32_t n = count[c];
    int idr = n % ENC_GOP == 0;
    if (idr) {
        size_t at = len;
        len += nal(frame + len, 0x67, 12, 0x11);       /* SPS: Main (77), level 4.0 / 3.0 */
        frame[at + 5] = 77; frame[at + 6] = 0; frame[at + 7] = c ? 30 : 40;
        len += nal(frame + len, 0x68, 4, 0x22);        /* PPS */
        len += nal(frame + len, 0x65, c ? 8000 : 30000, 0x33);  /* IDR slice */
    } else
        len += nal(frame + len, 0x41, c ? 1500 : 6000, 0x44);   /* P slice */
    uint64_t ts = (uint64_t)(n * 1000 / ENC_FPS);
    r->len = (int32_t)len;
    r->ts_lo = (int32_t)(uint32_t)ts;
    r->ts_hi = (int32_t)(ts >> 32);
    r->frame_type_raw = idr ? FRAME_TYPE_I : FRAME_TYPE_P;
    r->frame_offset = 0;
    count[c]++;
    return 0;
}

int audio_get_frame(int16_t *buf, size_t max_samples, size_t *out_samples)
{
    static double next;
    double t = now_ms();
    if (!next) next = t;
    if (t < next || max_samples < AUDIO_PERIOD_SAMPLES) { *out_samples = 0; return 0; }
    next += 1000.0 * AUDIO_PERIOD_SAMPLES / AUDIO_SAMPLE_RATE;
    for (int i = 0; i < AUDIO_PERIOD_SAMPLES; i++) buf[i] = (int16_t)(i * 64);
    *out_samples = AUDIO_PERIOD_SAMPLES;
    return 1;
}

void audio_talk_push_g711(const uint8_t *data, size_t len, int payload_type)
{
    (void)data;
    static size_t total, last_log;
    total += len;
    if (total - last_log >= 8000) {          /* about once a second of talk */
        printf("[talk] %zu bytes PT %d so far\n", total, payload_type);
        last_log = total;
    }
}

/* control.c's tuning backends: plain values, no hardware */
static ae_tuning_t    g_ae;
static night_tuning_t g_night;
static talk_cfg_t     g_tc = { 4, 4, 1, 4, 0 };
void ae_get_tuning(ae_tuning_t *out) { *out = g_ae; }
int  ae_set_tuning(const ae_tuning_t *in) { g_ae = *in; return 0; }
void night_get_tuning(night_tuning_t *out) { *out = g_night; }
void night_set_tuning(const night_tuning_t *in) { g_night = *in; }
int  night_is_night(void) { return 0; }
int  isp_set_saturation(int v) { (void)v; return 0; }
int  isp_set_contrast(int v) { (void)v; return 0; }
int  isp_set_brightness(int v) { (void)v; return 0; }
int  isp_set_sharpness(int v) { (void)v; return 0; }
static int g_nr[2][3] = { { 4, 1, -1 }, { 4, 1, 0 } };
void isp_nr_range(int kind, int *lo, int *hi) { *lo = kind == 2 ? -1 : 1; *hi = kind == 2 ? 15 : 16; }
int  isp_set_nr(int night, int kind, int x) { g_nr[night][kind] = x; return 0; }
int  isp_get_nr(int night, int kind) { return g_nr[night][kind]; }
static int g_mic = 2;
int  audio_get_mic_gain(void) { return g_mic; }
int  audio_set_mic_gain(int g) { g_mic = g; return 0; }
void audio_talk_get_cfg(talk_cfg_t *out) { *out = g_tc; }
void audio_talk_set_cfg(const talk_cfg_t *in) { g_tc = *in; }
int  audio_talk_active(void) { return 0; }

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 8554;
    signal(SIGPIPE, SIG_IGN);
    if (control_start() < 0) return 1;          /* also makes stdout line-buffered */
    control_load_tuning(argc > 3 ? argv[3] : "/tmp/ak_rtsp_tune_host.conf");
    rtsp_auth_load(argc > 2 ? argv[2] : RTSP_AUTH_CONF);
    g_venc_virt = g_frame[0];
    g_venc_phys = 0;
    g_venc1_virt = g_frame[1];
    g_venc1_phys = 0;
    if (stream_start() < 0) return 1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 5) < 0) {
        perror("bind/listen");
        return 1;
    }
    printf("[host] listening on %d\n", port);
    for (;;) {
        struct sockaddr_storage ca;
        socklen_t cl = sizeof(ca);
        int c = accept(fd, (struct sockaddr *)&ca, &cl);
        if (c >= 0) rtsp_accept_client(c, &ca, cl);
    }
}
