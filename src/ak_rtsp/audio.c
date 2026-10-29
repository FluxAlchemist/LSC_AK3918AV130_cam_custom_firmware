#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <pthread.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "audio.h"
#include "ak_time.h"

static int g_audio_fd = -1;

/* Opened alongside capture, O_WRONLY like real anyka_ipc. Driven by the
 * talkback thread below (speaker output); idle until audio arrives. */
static int g_audio_playback_fd = -1;
static int g_audio_loopback_fd = -1;

static volatile int g_audio_running = 0;
static pthread_t    g_audio_tid;

static void audio_close_aux(void); /* closes g_audio_playback_fd/g_audio_loopback_fd */

#define AUDIO_RING_SLOTS 8

struct audio_slot {
    int16_t samples[AUDIO_PERIOD_SAMPLES];
    size_t  n_samples;
};

static struct audio_slot g_ring[AUDIO_RING_SLOTS];
static volatile uint32_t g_ring_write = 0; /* total periods produced */
static volatile uint32_t g_ring_read  = 0; /* total periods consumed */

/* Reports exactly which step failed (added after a real hardware run came
 * back with a bare "audio_init: config ioctl: Not a tty" (ENOTTY) and no
 * way to tell which of the 9 calls it was — turned out to be GET_CAPS
 * specifically). */
#define AUDIO_IOC(step_name, expr) \
    do { \
        if ((expr) < 0) { \
            fprintf(stderr, "audio_init: step '%s' failed: %s (errno=%d)\n", \
                    step_name, strerror(errno), errno); \
            goto fail; \
        } \
    } while (0)

/* Same as AUDIO_IOC but non-fatal — for calls confirmed to be pure
 * informational reads in the real capture (their result was never fed into
 * any later SET call, only logged). GET_CAPS (nr=0x81) failed with ENOTTY
 * on a real hardware test of a capture-only client — best-supported theory
 * is it needs some cross-stream precondition only met when anyka_ipc's
 * playback+capture+loopback streams are all open together, which a
 * capture-only client like this one has no reason to replicate. Applied to
 * the other pure-GET informational
 * calls too on the same reasoning, since they were never load-bearing. */
#define AUDIO_IOC_WARN(step_name, expr) \
    do { \
        if ((expr) < 0) { \
            fprintf(stderr, "audio_init: step '%s' failed (non-fatal): %s (errno=%d)\n", \
                    step_name, strerror(errno), errno); \
        } \
    } while (0)

/* Hard-capped retry count for both the capture and playback streaming loops,
 * added 2026-07-04 after a real hardware test: with read() returning EPERM
 * immediately (not blocking), the previous unbounded "retry every 10ms
 * forever" loop hammered the driver at ~100Hz with no backoff, and the
 * camera hard-rebooted partway through that run. A capture/playback loop must never retry
 * a failing syscall indefinitely at that rate — give up after a handful of
 * consecutive failures and stop cleanly instead. */
#define AUDIO_MAX_CONSECUTIVE_FAILS 5

/* -------------------------------------------------------------------------
 * Talkback (speaker output, fed by rtsp.c's ONVIF audio backchannel).
 *
 * History: this used to be a silence-writer thread kept around on the theory
 * that capture needed a running sibling stream. Its write() always failed
 * with EPERM, and adding SET_MODE(0) crashed the kernel. Both are explained
 * by the real ioctl names (see ak_ioctls.h, "REAL NAMES"): SET_MODE is
 * RESUME, and playback was never PREPAREd — the same missing commit step
 * that blocked capture until GET_PARS was understood. Capture has since been
 * proven to work on its own, so the thread is gone and the playback fd is
 * only driven when there is something to play.
 *
 * Flow: rtsp.c decodes G.711 RTP payloads into g_talk_ring (8 kHz mono).
 * talk_loop() waits for TALK_PREFILL samples of jitter buffer, starts the
 * stream with stock's exact playback sequence, writes one chunk at a time
 * (silence-padded through short gaps — write() blocks at the DAC's rate,
 * which paces the loop), and after TALK_IDLE_MS without data mutes the
 * route and stops writing. The next burst re-PREPAREs from scratch (armSeb's
 * hardware-tested talkback patch does the same).
 *
 * Stock values are the defaults. talk.gain/src/channels/periods (control.c)
 * substitute into stock's sequence; talk.gain also applies mid-session.
 * History: an earlier sequence that used the 0x8004 codes as "sets" (and 4
 * periods) was silent on hardware; the stock replay plays (2026-10-29).
 * ------------------------------------------------------------------------- */
#define TALK_RING        16384  /* samples (~2 s @ 8 kHz) */
#ifndef TALK_PREFILL
#define TALK_PREFILL       480  /* 60 ms jitter buffer before starting */
#endif
/* Start-of-session crackle (hardware A/B by ear, 2026-10-29, amp 0.25):
 * TALK_LEAD_SILENCE_MS=200 (silence written before the first real audio)
 * took it from clearly audible to little or none; a 300 ms TALK_PREFILL
 * helped less and inconsistently; TALK_ROUTE_AFTER_RESUME=1 (route + amp
 * after RESUME/SET_GAIN instead of stock's before-PREPARE) made no
 * difference and stays off. */
#ifndef TALK_ROUTE_AFTER_RESUME
#define TALK_ROUTE_AFTER_RESUME 0
#endif
#ifndef TALK_LEAD_SILENCE_MS
#define TALK_LEAD_SILENCE_MS 200
#endif
#define TALK_IDLE_MS      1000  /* no data for this long -> stop + mute */
#define TALK_CHUNK         256  /* mono samples per write() (32 ms) */
#define TALK_PERIOD_FRAMES 512  /* PREPARE period, in frames: 1024 B mono = stock */

static pthread_mutex_t g_talk_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t  g_talk_ring[TALK_RING];
static uint32_t g_talk_head, g_talk_tail;           /* head = write, tail = read */

/* Stock's values: mono, gain 3, route 4 = DAC, 16 periods of 64 ms. */
static talk_cfg_t g_talk_cfg = { .gain = 3, .src = 4, .channels = 1,
                                 .periods = 16, .duplex = 0 };

static volatile int g_talk_active = 0;
static volatile int g_talk_running = 0;
static volatile int g_talk_thread_started = 0;
static pthread_t    g_talk_tid;

static int g_mic_gain = 2;   /* stock's capture SET_GAIN(2) in audio_init_capture() */

void audio_talk_get_cfg(talk_cfg_t *out)
{
    pthread_mutex_lock(&g_talk_lock);
    *out = g_talk_cfg;
    pthread_mutex_unlock(&g_talk_lock);
}

void audio_talk_set_cfg(const talk_cfg_t *in)
{
    pthread_mutex_lock(&g_talk_lock);
    g_talk_cfg = *in;
    pthread_mutex_unlock(&g_talk_lock);
}

int audio_talk_active(void) { return g_talk_active; }

/* ITU-T G.711 decoders (classic Sun reference implementation). */
static int16_t alaw2lin(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0f) << 4;
    int seg = (a & 0x70) >> 4;
    switch (seg) {
    case 0:  t += 8; break;
    case 1:  t += 0x108; break;
    default: t += 0x108; t <<= seg - 1; break;
    }
    return (int16_t)((a & 0x80) ? t : -t);
}

static int16_t ulaw2lin(uint8_t u)
{
    u = (uint8_t)~u;
    int t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

void audio_talk_push_g711(const uint8_t *data, size_t len, int pt)
{
    static int warned_pt = -1;
    if (pt != 0 && pt != 8) {
        if (warned_pt != pt) {
            printf("[talk] unsupported RTP payload type %d (want 0=PCMU or 8=PCMA)\n", pt);
            warned_pt = pt;
        }
        return;
    }
    if (g_audio_playback_fd < 0) return;

    pthread_mutex_lock(&g_talk_lock);
    for (size_t i = 0; i < len; i++) {
        if (g_talk_head - g_talk_tail >= TALK_RING)
            g_talk_tail++;   /* full: drop the oldest sample, keep latency bounded */
        g_talk_ring[g_talk_head % TALK_RING] = (pt == 8) ? alaw2lin(data[i]) : ulaw2lin(data[i]);
        g_talk_head++;
    }
    pthread_mutex_unlock(&g_talk_lock);
}

static size_t talk_avail(void)
{
    pthread_mutex_lock(&g_talk_lock);
    size_t n = g_talk_head - g_talk_tail;
    pthread_mutex_unlock(&g_talk_lock);
    return n;
}

/* Pops up to n samples; zero-fills the remainder. Returns samples popped. */
static size_t talk_pop(int16_t *dst, size_t n)
{
    pthread_mutex_lock(&g_talk_lock);
    size_t avail = g_talk_head - g_talk_tail, got = avail < n ? avail : n;
    for (size_t i = 0; i < got; i++)
        dst[i] = g_talk_ring[(g_talk_tail + i) % TALK_RING];
    g_talk_tail += got;
    pthread_mutex_unlock(&g_talk_lock);
    for (size_t i = got; i < n; i++) dst[i] = 0;
    return got;
}

static void talk_flush(void)
{
    pthread_mutex_lock(&g_talk_lock);
    g_talk_tail = g_talk_head;
    pthread_mutex_unlock(&g_talk_lock);
}

/* Stock's playback start sequence, code for code and in order, from
 * stock_compare_20261028/run2/isp_hook_hooked.log (fd 8, tag=p), with the
 * tunables substituted for stock's values (gain 3, src 4, mono, 16 periods).
 * The GET calls are stock's too and kept as-is. */
static void talk_enable_route(int fd, const talk_cfg_t *c)
{
    int32_t v;
    v = c->src; AUDIO_IOC_WARN("talk SET_SOURCES", ioctl(fd, AKPCM_IOC_SET_SOURCES, &v));
    v = 1;      AUDIO_IOC_WARN("talk SET_SPEAKER", ioctl(fd, AKPCM_IOC_SET_SPEAKER, &v));
}

static int talk_start_stream(int fd, const talk_cfg_t *c)
{
    int32_t v;
    struct akpcm_pars pars;

    AUDIO_IOC_WARN("talk GET_SOURCES", ioctl(fd, AKPCM_IOC_GET_SOURCES, &v));
    if (!TALK_ROUTE_AFTER_RESUME) talk_enable_route(fd, c);

    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = AUDIO_SAMPLE_RATE;
    pars.channels     = (uint32_t)c->channels;
    pars.bits         = AUDIO_BITS;
    pars.period_size  = TALK_PERIOD_FRAMES * (AUDIO_BITS / 8) * (uint32_t)c->channels;
    pars.period_count = (uint32_t)c->periods;
    if (ioctl(fd, AKPCM_IOC_PREPARE, &pars) < 0) {
        printf("[talk] PREPARE failed: %s\n", strerror(errno));
        return -1;
    }
    if (ioctl(fd, AKPCM_IOC_RESUME, 0) < 0) {
        printf("[talk] RESUME failed: %s\n", strerror(errno));
        return -1;
    }

    AUDIO_IOC_WARN("talk GET_RATE",    ioctl(fd, AKPCM_IOC_GET_RATE, &v));
    AUDIO_IOC_WARN("talk GET_GAIN",    ioctl(fd, AKPCM_IOC_GET_GAIN, &v));
    AUDIO_IOC_WARN("talk GET_SOURCES", ioctl(fd, AKPCM_IOC_GET_SOURCES, &v));
    v = c->gain;
    AUDIO_IOC_WARN("talk SET_GAIN",    ioctl(fd, AKPCM_IOC_SET_GAIN, &v));
    if (TALK_ROUTE_AFTER_RESUME) talk_enable_route(fd, c);

    printf("[talk] speaker ON (gain=%d src=%d ch=%d periods=%d prefill=%d "
           "route_after=%d lead=%dms)\n", c->gain, c->src, c->channels, c->periods,
           TALK_PREFILL, TALK_ROUTE_AFTER_RESUME, TALK_LEAD_SILENCE_MS);
    return 0;
}

static void talk_stop_stream(int fd)
{
    int32_t v = 0;
    ioctl(fd, AKPCM_IOC_SET_SOURCES, &v);   /* mute the route, stock's idle call */
    g_talk_active = 0;
    printf("[talk] speaker OFF\n");
}

static void *talk_loop(void *arg)
{
    (void)arg;
    int16_t   mono[TALK_CHUNK];
    int16_t   stereo[TALK_CHUNK * 2];
    int       channels = 1;
    int       gain_applied = -1;
    long long last_data_ms = 0;
    int       consecutive_fails = 0;

    while (g_talk_running) {
        int fd = g_audio_playback_fd;
        size_t avail = talk_avail();

        if (!g_talk_active) {
            if (avail < TALK_PREFILL) { usleep(20000); continue; }
            talk_cfg_t c;
            audio_talk_get_cfg(&c);
            if (talk_start_stream(fd, &c) < 0) {
                talk_flush();
                if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                    fprintf(stderr, "[talk] stream start failed %d times in a row — "
                                    "talkback disabled\n", consecutive_fails);
                    break;
                }
                usleep(500000);
                continue;
            }
            channels      = c.channels;
            gain_applied  = c.gain;
            g_talk_active = 1;
            last_data_ms  = ak_mono_ms();
            if (TALK_LEAD_SILENCE_MS > 0) {
                static const int16_t zeros[TALK_CHUNK * 2];
                size_t left = (size_t)TALK_LEAD_SILENCE_MS * AUDIO_SAMPLE_RATE / 1000
                              * sizeof(int16_t) * (size_t)channels;
                while (left > 0) {
                    size_t len = left < sizeof(zeros) ? left : sizeof(zeros);
                    if (write(fd, zeros, len) < 0 && errno != EINTR) break;
                    left -= len;
                }
            }
        } else {
            /* talk.gain changes apply mid-session, between writes. */
            talk_cfg_t c;
            audio_talk_get_cfg(&c);
            if (c.gain != gain_applied) {
                int32_t v = c.gain;
                AUDIO_IOC_WARN("talk SET_GAIN", ioctl(fd, AKPCM_IOC_SET_GAIN, &v));
                gain_applied = c.gain;
                printf("[talk] gain = %d\n", c.gain);
            }
        }

        long long now = ak_mono_ms();
        if (avail > 0) {
            last_data_ms = now;
        } else if (now - last_data_ms > TALK_IDLE_MS) {
            talk_stop_stream(fd);
            continue;
        }

        talk_pop(mono, TALK_CHUNK);   /* zero-filled through short gaps */
        const void *buf = mono;
        size_t      len = sizeof(mono);
        if (channels == 2) {
            for (size_t i = 0; i < TALK_CHUNK; i++)
                stereo[2 * i] = stereo[2 * i + 1] = mono[i];
            buf = stereo;
            len = sizeof(stereo);
        }

        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            printf("[talk] playback write failed: %s\n", strerror(errno));
            talk_stop_stream(fd);
            talk_flush();
            if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                fprintf(stderr, "[talk] playback write failed %d times in a row — "
                                "talkback disabled\n", consecutive_fails);
                break;
            }
            usleep(500000);
            continue;
        }
        consecutive_fails = 0;
    }
    if (g_talk_active) talk_stop_stream(g_audio_playback_fd);
    return NULL;
}

int audio_get_mic_gain(void) { return g_mic_gain; }

int audio_set_mic_gain(int gain)
{
    if (gain < 0 || gain > 7) return -1;
    if (g_audio_fd < 0) return -1;
    int32_t v = gain;
    if (ioctl(g_audio_fd, AKPCM_IOC_SET_GAIN, &v) < 0) {
        printf("[audio] set mic gain %d failed: %s\n", gain, strerror(errno));
        return -1;
    }
    g_mic_gain = gain;
    v = -1;
    ioctl(g_audio_fd, AKPCM_IOC_GET_GAIN, &v);
    printf("[audio] mic gain = %d (driver reads back %d)\n", gain, (int)v);
    return 0;
}

/* Config sequence replayed byte-for-byte from a real, path-tagged anyka_ipc
 * capture session — superseding an earlier
 * sequence, which had the wrong SET_STATE/SET_PERIODS values and was
 * missing RESET_BUF entirely, due to a since-corrected fd mislabeling bug in
 * the original capture method). Several ioctl semantics are still
 * unconfirmed (see ak_ioctls.h comments) — this deliberately replays the
 * exact same calls/values in the exact same order rather than trying to
 * "clean up" a sequence we don't fully understand yet.
 *
 * Split from playback config: the real
 * capture shows playback's SET_MODE(0) succeeds while capture is ALREADY
 * ACTIVELY READING (interleaved reads visible in the log between playback's
 * config ioctls), not merely after capture's config ioctls returned success.
 * An earlier "configure capture fully, then playback" reorder crashed on
 * SET_MODE again — this function now only opens+configures the capture fd;
 * the caller (audio_start()) starts the capture read thread before calling
 * audio_init_playback(), so playback configures while capture is genuinely
 * mid-stream, matching the real timing as closely as this code can. */
static int audio_init_capture(void)
{
    g_audio_fd = open(DEV_PCM_CAPTURE, O_RDONLY);
    if (g_audio_fd < 0) {
        perror("audio_init: open " DEV_PCM_CAPTURE);
        return -1;
    }

    int32_t v;
    struct akpcm_pars pars;

    /* Real order (ground truth, stock run2 fd 6): GET_SOURCES -> SET_GAIN(2)
     * -> PREPARE -> RESET_BUF(-1) -> RESUME -> GET_RATE -> GET_SOURCES ->
     * GET_GAIN. Same codes as the earlier "SET_STATE/GET_PERIODS/SET_RATE"
     * naming, which had the directions backwards (see ak_ioctls.h); the
     * SET_GAIN is the real mic gain write. */
    v = 2;
    AUDIO_IOC("GET_SOURCES", ioctl(g_audio_fd, AKPCM_IOC_GET_SOURCES, &v));

    v = g_mic_gain;
    AUDIO_IOC_WARN("SET_GAIN (mic)", ioctl(g_audio_fd, AKPCM_IOC_SET_GAIN, &v));

    /* GET_PARS is misnamed — a Ghidra relocation-fix session
     * decompiled ak_pcm.ko's real capture_ioctl dispatch and found this exact
     * ioctl (req=0x401c50e0) does a copy_FROM_user of this 28-byte struct into the
     * kernel, validates rate!=0, period_size!=0 && period_size%64==0, and
     * period_count in [1,0x50], computes the hardware rate divisor, and ONLY ON
     * SUCCESS sets the ready bit at +0x304 that capture_read() requires (bit 0x2).
     * Every previous session called this with a zeroed struct (treating
     * it as a pure informational GET) — that fails validation every time
     * (rate=0), which is exactly the observed EINVAL, and is why the ready bit
     * was never set regardless of what SET_MODE/SET_RATE/SET_STATE/SET_PERIODS
     * did. Fill it with the real captured values instead. */
    memset(&pars, 0, sizeof(pars));
    pars.format       = 0;
    pars.rate         = AUDIO_SAMPLE_RATE;
    pars.channels     = AUDIO_CHANNELS;
    pars.bits         = AUDIO_BITS;
    pars.period_size  = AUDIO_PERIOD_BYTES;
    pars.period_count = 16;
    AUDIO_IOC("GET_PARS (commit params)", ioctl(g_audio_fd, AKPCM_IOC_GET_PARS, &pars));

    /* dir=NONE — value goes directly in the ioctl request, not via pointer.
     * Real capture calls this with arg=-1, not NULL/0 (see ak_ioctls.h) —
     * previously entirely missing from this sequence, a leading candidate
     * for (part of) the actual EPERM fix. */
    AUDIO_IOC("RESET_BUF(-1)", ioctl(g_audio_fd, AKPCM_IOC_RESET_BUF, (void *)(long)-1));

    /* dir=NONE — value goes directly in the ioctl request, not via pointer */
    AUDIO_IOC("SET_MODE(0)", ioctl(g_audio_fd, AKPCM_IOC_SET_MODE, 0));

    v = AUDIO_SAMPLE_RATE;
    AUDIO_IOC("GET_RATE", ioctl(g_audio_fd, AKPCM_IOC_GET_RATE, &v));

    v = 2;
    AUDIO_IOC("GET_SOURCES#2", ioctl(g_audio_fd, AKPCM_IOC_GET_SOURCES, &v));

    v = 2;
    AUDIO_IOC("GET_GAIN", ioctl(g_audio_fd, AKPCM_IOC_GET_GAIN, &v));

    printf("[ak_rtsp] audio: %s opened, capture configured (%dHz/%dch/%dbit, "
           "period=%d samples)\n",
           DEV_PCM_CAPTURE, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, AUDIO_BITS,
           AUDIO_PERIOD_SAMPLES);
    return 0;

fail:
    close(g_audio_fd);
    g_audio_fd = -1;
    return -1;
}

/* Opens playback/loopback — called AFTER the capture read thread is already
 * running (see audio_start() and the comment above audio_init_capture()),
 * which is when real anyka_ipc opens them. Best-effort: not fatal if these
 * fail, capture is already working by this point regardless. O_WRONLY for
 * playback matches real anyka_ipc's own open() flags. Playback is left
 * unconfigured here; talk_loop() PREPAREs it when there's audio to play. */
static void audio_init_playback(void)
{
    g_audio_playback_fd = open(DEV_PCM_PLAYBACK, O_WRONLY);
    if (g_audio_playback_fd < 0)
        fprintf(stderr, "audio_init: open %s failed (non-fatal): %s\n",
                DEV_PCM_PLAYBACK, strerror(errno));
    g_audio_loopback_fd = open(DEV_PCM_LOOPBACK, O_RDWR);
    if (g_audio_loopback_fd < 0)
        fprintf(stderr, "audio_init: open %s failed (non-fatal): %s\n",
                DEV_PCM_LOOPBACK, strerror(errno));
    printf("[ak_rtsp] audio: playback_fd=%d (talkback, idle) loopback_fd=%d "
           "(held open, unconfigured)\n",
           g_audio_playback_fd, g_audio_loopback_fd);
}

static void audio_close_aux(void)
{
    if (g_audio_playback_fd >= 0) { close(g_audio_playback_fd); g_audio_playback_fd = -1; }
    if (g_audio_loopback_fd >= 0) { close(g_audio_loopback_fd); g_audio_loopback_fd = -1; }
}

static void audio_close(void)
{
    if (g_audio_fd >= 0) {
        close(g_audio_fd);
        g_audio_fd = -1;
    }
    audio_close_aux();
}

static void *audio_capture_loop(void *arg)
{
    (void)arg;

    int consecutive_fails = 0;
    while (g_audio_running) {
        struct audio_slot *slot = &g_ring[g_ring_write % AUDIO_RING_SLOTS];
        ssize_t n = read(g_audio_fd, slot->samples, sizeof(slot->samples));
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("[audio] read");
            if (++consecutive_fails >= AUDIO_MAX_CONSECUTIVE_FAILS) {
                fprintf(stderr,
                        "[audio] read failed %d times in a row — stopping capture "
                        "thread (not retrying further)\n",
                        consecutive_fails);
                g_audio_running = 0; /* so audio_get_frame() reports "not running" immediately */
                break;
            }
            usleep(200000); /* 200ms backoff, not 10ms — this is a slow retry, not a poll */
            continue;
        }
        consecutive_fails = 0;
        if (n == 0) {
            usleep(10000);
            continue;
        }
        slot->n_samples = (size_t)n / sizeof(int16_t);
        g_ring_write++;
    }
    return NULL;
}

/* Tracks whether pthread_create succeeded, independent of g_audio_running
 * (which the capture thread itself may clear on a fatal read() streak — see
 * audio_capture_loop). Needed so audio_stop() always joins a thread that was
 * actually started, even if it already exited on its own. */
static volatile int g_audio_thread_started = 0;

int audio_start(void)
{
    if (audio_init_capture() < 0) return -1;

    g_ring_write = 0;
    g_ring_read  = 0;
    g_audio_running = 1;

    if (pthread_create(&g_audio_tid, NULL, audio_capture_loop, NULL) != 0) {
        perror("[audio] pthread_create");
        g_audio_running = 0;
        audio_close();
        return -1;
    }
    g_audio_thread_started = 1;

    /* Deliberately started only now — see the comment above
     * audio_init_capture(): real anyka_ipc's playback SET_MODE succeeds
     * while capture is already mid-read, not merely after capture's config
     * ioctls returned success. */
    audio_init_playback();

    if (g_audio_playback_fd >= 0) {
        g_talk_running = 1;
        if (pthread_create(&g_talk_tid, NULL, talk_loop, NULL) != 0) {
            perror("[talk] pthread_create");
            g_talk_running = 0;
        } else {
            g_talk_thread_started = 1;
        }
    }

    return 0;
}

void audio_stop(void)
{
    g_talk_running = 0;
    if (g_talk_thread_started) {
        pthread_join(g_talk_tid, NULL);
        g_talk_thread_started = 0;
    }

    g_audio_running = 0;
    if (g_audio_thread_started) {
        pthread_join(g_audio_tid, NULL);
        g_audio_thread_started = 0;
    }
    audio_close();
}

int audio_get_frame(int16_t *buf, size_t max_samples, size_t *out_samples)
{
    if (!g_audio_running) return -1;
    if (g_ring_read >= g_ring_write) return 0;

    /* Producer lapped us — drop the oldest slots we can no longer trust. */
    if (g_ring_write - g_ring_read > AUDIO_RING_SLOTS)
        g_ring_read = g_ring_write - AUDIO_RING_SLOTS;

    struct audio_slot *slot = &g_ring[g_ring_read % AUDIO_RING_SLOTS];
    size_t n = slot->n_samples;
    if (n > max_samples) n = max_samples;
    memcpy(buf, slot->samples, n * sizeof(int16_t));
    /* Half-duplex: while the speaker is talking the mic mostly picks up the
     * speaker itself (the talker hears their own voice echoed back) — send
     * silence instead, unless talk.duplex was enabled. */
    if (g_talk_active && !g_talk_cfg.duplex)
        memset(buf, 0, n * sizeof(int16_t));
    *out_samples = n;
    g_ring_read++;
    return 1;
}
