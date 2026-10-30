/*
 * live.c — webd's live view: ak_rtsp's H.264 frames (VIDEO on the local
 * control socket) as fragmented MP4 over a WebSocket, which the page plays
 * with Media Source Extensions. Repackaging only: no decoding or encoding.
 *
 * Plus sound both ways: the mic as raw PCM (the page plays it with Web Audio)
 * and the page's Talk button, G.711 u-law to the camera's speaker.
 *
 * Runs in its own process (webd forks one per viewer): poll() on ak_rtsp's AV
 * connection and the browser, then a blocking read of one whole message.
 *   1. text message {"codec":"avc1.PPCCLL","width":W,"height":H}
 *   2. binary message: init segment (ftyp + moov with the SPS/PPS in avcC)
 *   3. one binary message per frame: moof + mdat (one sample, 90 kHz clock)
 *   4. one binary message per mic period: "AUD1" + sample position (32-bit
 *      big-endian, counts mic samples; a jump = a gap) + 16-bit little-endian
 *      PCM, 8 kHz mono. fMP4 messages start with a box size, never "AUD1".
 * Starts at the newest I-frame ak_rtsp still has, so a picture shows at once.
 * From the browser:
 *   binary "TLK1" + u-law, 8 kHz mono: talk. The first one opens a TALK
 *     connection to ak_rtsp, answered with text {"talk":"on"} or
 *     {"talk":"busy"} (someone else has the speaker); 1 s without one, or
 *     text {"talk":"stop"}, closes it ({"talk":"off"}).
 *   close (opcode 8), or the connection going away: the child exits.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "ak_time.h"   /* src/ak_rtsp */
#include "live.h"

/* ------------------------------------------------------------- SHA-1, base64 */
/* For Sec-WebSocket-Accept only (RFC 6455 fixes the algorithm). */

static uint32_t rol(uint32_t x, int n) { return x << n | x >> (32 - n); }

static void sha1(const uint8_t *msg, size_t len, uint8_t out[20])
{
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *m = calloc(1, total);
    if (!m) { memset(out, 0, 20); return; }
    memcpy(m, msg, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) m[total - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)m[off + 4 * i] << 24 | (uint32_t)m[off + 4 * i + 1] << 16 |
                   (uint32_t)m[off + 4 * i + 2] << 8 | m[off + 4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    free(m);
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(h[i] >> (24 - 8 * j));
}

static void base64(const uint8_t *in, size_t n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63];
        out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

void ws_accept_key(const char *key, char out[29])
{
    char buf[128];
    uint8_t d[20];
    int n = snprintf(buf, sizeof buf, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1((const uint8_t *)buf, (size_t)n, d);
    base64(d, 20, out);
}

/* -------------------------------------------------------------------- I/O */

static int write_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        c += w; n -= w;
    }
    return 0;
}

static int read_full(int fd, void *p, size_t n)
{
    char *c = p;
    while (n) {
        ssize_t r = read(fd, c, n);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        c += r; n -= r;
    }
    return 0;
}

/* One unmasked server frame (RFC 6455 §5.2): opcode 1 = text, 2 = binary. */
static int ws_send(int fd, int opcode, const void *p, size_t n)
{
    uint8_t h[10];
    size_t hl;
    h[0] = 0x80 | (uint8_t)opcode;
    if (n < 126) { h[1] = (uint8_t)n; hl = 2; }
    else if (n < 65536) { h[1] = 126; h[2] = (uint8_t)(n >> 8); h[3] = (uint8_t)n; hl = 4; }
    else { h[1] = 127; for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i)); hl = 10; }
    return write_all(fd, h, hl) || write_all(fd, p, n) ? -1 : 0;
}

/* -------------------------------------------------------- MP4 box writer */

struct mbuf { uint8_t *p; size_t n, cap; };

static void put(struct mbuf *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n) cap *= 2;
        uint8_t *np = realloc(b->p, cap);
        if (!np) return;
        b->p = np; b->cap = cap;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}
static void u8(struct mbuf *b, uint8_t v) { put(b, &v, 1); }
static void u16(struct mbuf *b, uint16_t v) { uint8_t x[2] = { v >> 8, v }; put(b, x, 2); }
static void u32(struct mbuf *b, uint32_t v) { uint8_t x[4] = { v >> 24, v >> 16, v >> 8, v }; put(b, x, 4); }
static void u64(struct mbuf *b, uint64_t v) { u32(b, (uint32_t)(v >> 32)); u32(b, (uint32_t)v); }
static void zeros(struct mbuf *b, size_t n) { while (n--) u8(b, 0); }

/* box(): writes size placeholder + type, returns the offset to close with end(). */
static size_t box(struct mbuf *b, const char *type) { size_t at = b->n; u32(b, 0); put(b, type, 4); return at; }
static size_t fbox(struct mbuf *b, const char *type, uint8_t ver, uint32_t flags)
{
    size_t at = box(b, type);
    u32(b, (uint32_t)ver << 24 | flags);
    return at;
}
static void end(struct mbuf *b, size_t at)
{
    uint32_t sz = (uint32_t)(b->n - at);
    b->p[at] = sz >> 24; b->p[at + 1] = sz >> 16; b->p[at + 2] = sz >> 8; b->p[at + 3] = sz;
}

/* ------------------------------------------------------------ H.264 bits */

struct bits { const uint8_t *p; size_t n, pos; };   /* pos in bits, emulation bytes removed */

static uint32_t rb(struct bits *s, int k)
{
    uint32_t v = 0;
    while (k--) {
        if (s->pos >= s->n * 8) return v << 1;
        v = v << 1 | (s->p[s->pos >> 3] >> (7 - (s->pos & 7)) & 1);
        s->pos++;
    }
    return v;
}
static uint32_t ue(struct bits *s)
{
    int z = 0;
    while (z < 32 && rb(s, 1) == 0) z++;
    return (1u << z) - 1 + rb(s, z);
}
static int32_t se(struct bits *s) { uint32_t k = ue(s); return k & 1 ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2); }

static void skip_scaling_list(struct bits *s, int n)
{
    int last = 8, next = 8;
    for (int j = 0; j < n; j++) {
        if (next) next = (last + se(s) + 256) % 256;
        last = next ? next : last;
    }
}

/* Width/height from an SPS (NAL header byte included). 0 on success. */
static int sps_size(const uint8_t *nal, size_t n, int *w, int *h)
{
    uint8_t rbsp[256];
    size_t k = 0;
    for (size_t i = 1; i < n && k < sizeof rbsp; i++) {          /* drop emulation prevention bytes */
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
        rbsp[k++] = nal[i];
    }
    struct bits s = { rbsp, k, 0 };
    int profile = (int)rb(&s, 8);
    rb(&s, 16);                                     /* constraint flags, level */
    ue(&s);                                         /* sps id */
    int chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
        profile == 83 || profile == 86 || profile == 118 || profile == 128) {
        chroma = (int)ue(&s);
        if (chroma == 3) rb(&s, 1);
        ue(&s); ue(&s); rb(&s, 1);
        if (rb(&s, 1))
            for (int i = 0; i < (chroma != 3 ? 8 : 12); i++)
                if (rb(&s, 1)) skip_scaling_list(&s, i < 6 ? 16 : 64);
    }
    ue(&s);                                         /* log2_max_frame_num */
    uint32_t poc = ue(&s);
    if (poc == 0) ue(&s);
    else if (poc == 1) { rb(&s, 1); se(&s); se(&s); uint32_t c = ue(&s); for (uint32_t i = 0; i < c && i < 256; i++) se(&s); }
    ue(&s); rb(&s, 1);                              /* max refs, gaps */
    uint32_t wmb = ue(&s) + 1, hmu = ue(&s) + 1;
    int frame_mbs_only = (int)rb(&s, 1);
    if (!frame_mbs_only) rb(&s, 1);
    rb(&s, 1);
    int cl = 0, cr = 0, ct = 0, cb = 0;
    if (rb(&s, 1)) { cl = (int)ue(&s); cr = (int)ue(&s); ct = (int)ue(&s); cb = (int)ue(&s); }
    int cx = chroma == 0 || chroma == 3 ? 1 : 2, cy = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
    *w = (int)wmb * 16 - (cl + cr) * cx;
    *h = (int)hmu * 16 * (2 - frame_mbs_only) - (ct + cb) * cy;
    return *w > 0 && *h > 0 && *w <= 8192 && *h <= 8192 ? 0 : -1;
}

/* Calls fn for each NAL unit (without start code) of an Annex-B frame. */
typedef void (*nal_fn)(const uint8_t *nal, size_t n, void *ctx);
static void each_nal(const uint8_t *d, size_t len, nal_fn fn, void *ctx)
{
    size_t i = 0, start = 0;
    int in = 0;
    while (i + 2 < len) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (in) {
                size_t e = i;
                while (e > start && d[e - 1] == 0) e--;       /* 4-byte start code / trailing zeros */
                if (e > start) fn(d + start, e - start, ctx);
            }
            i += 3; start = i; in = 1;
        } else i++;
    }
    if (in && start < len) fn(d + start, len - start, ctx);
}

struct params { uint8_t sps[256], pps[64]; size_t sps_n, pps_n; };
static void grab_params(const uint8_t *nal, size_t n, void *ctx)
{
    struct params *p = ctx;
    int t = nal[0] & 0x1f;
    if (t == 7 && n <= sizeof p->sps) { memcpy(p->sps, nal, n); p->sps_n = n; }
    if (t == 8 && n <= sizeof p->pps) { memcpy(p->pps, nal, n); p->pps_n = n; }
}

/* AVCC sample data: each slice/SEI NAL with a 4-byte length; SPS, PPS and AUD
 * are left out (avc1: the parameter sets live in avcC). */
static void to_avcc(const uint8_t *nal, size_t n, void *ctx)
{
    int t = nal[0] & 0x1f;
    if (t == 7 || t == 8 || t == 9) return;
    u32(ctx, (uint32_t)n);
    put(ctx, nal, n);
}

/* ------------------------------------------------------------ fragmented MP4 */

#define TIMESCALE 90000

static void init_segment(struct mbuf *b, const struct params *p, int w, int h)
{
    size_t a = box(b, "ftyp");
    put(b, "isom", 4); u32(b, 0x200); put(b, "isomiso5avc1mp41", 16);
    end(b, a);

    size_t moov = box(b, "moov");
    a = fbox(b, "mvhd", 0, 0);
    u32(b, 0); u32(b, 0); u32(b, 1000); u32(b, 0);             /* times, timescale, duration */
    u32(b, 0x00010000); u16(b, 0x0100); zeros(b, 10);           /* rate, volume */
    static const uint32_t matrix[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) u32(b, matrix[i]);
    zeros(b, 24); u32(b, 2);                                    /* next track id */
    end(b, a);

    size_t trak = box(b, "trak");
    a = fbox(b, "tkhd", 0, 3);                                  /* enabled, in movie */
    u32(b, 0); u32(b, 0); u32(b, 1); u32(b, 0); u32(b, 0);      /* times, track 1, reserved, duration */
    zeros(b, 8); u16(b, 0); u16(b, 0); u16(b, 0); u16(b, 0);    /* layer, group, volume */
    for (int i = 0; i < 9; i++) u32(b, matrix[i]);
    u32(b, (uint32_t)w << 16); u32(b, (uint32_t)h << 16);
    end(b, a);
    size_t mdia = box(b, "mdia");
    a = fbox(b, "mdhd", 0, 0);
    u32(b, 0); u32(b, 0); u32(b, TIMESCALE); u32(b, 0); u16(b, 0x55c4); u16(b, 0);   /* "und" */
    end(b, a);
    a = fbox(b, "hdlr", 0, 0);
    u32(b, 0); put(b, "vide", 4); zeros(b, 12); put(b, "Video\0", 6);
    end(b, a);
    size_t minf = box(b, "minf");
    a = fbox(b, "vmhd", 0, 1); zeros(b, 8); end(b, a);
    size_t dinf = box(b, "dinf");
    size_t dref = fbox(b, "dref", 0, 0); u32(b, 1);
    a = fbox(b, "url ", 0, 1); end(b, a);
    end(b, dref); end(b, dinf);
    size_t stbl = box(b, "stbl");
    size_t stsd = fbox(b, "stsd", 0, 0); u32(b, 1);
    size_t avc1 = box(b, "avc1");
    zeros(b, 6); u16(b, 1);                                     /* data reference index */
    zeros(b, 16); u16(b, (uint16_t)w); u16(b, (uint16_t)h);
    u32(b, 0x00480000); u32(b, 0x00480000); u32(b, 0); u16(b, 1);
    zeros(b, 32); u16(b, 0x18); u16(b, 0xffff);
    a = box(b, "avcC");
    u8(b, 1); u8(b, p->sps[1]); u8(b, p->sps[2]); u8(b, p->sps[3]);
    u8(b, 0xff);                                                /* 4-byte NAL lengths */
    u8(b, 0xe1); u16(b, (uint16_t)p->sps_n); put(b, p->sps, p->sps_n);
    u8(b, 1); u16(b, (uint16_t)p->pps_n); put(b, p->pps, p->pps_n);
    end(b, a);
    end(b, avc1); end(b, stsd);
    a = fbox(b, "stts", 0, 0); u32(b, 0); end(b, a);
    a = fbox(b, "stsc", 0, 0); u32(b, 0); end(b, a);
    a = fbox(b, "stsz", 0, 0); u32(b, 0); u32(b, 0); end(b, a);
    a = fbox(b, "stco", 0, 0); u32(b, 0); end(b, a);
    end(b, stbl); end(b, minf); end(b, mdia); end(b, trak);

    size_t mvex = box(b, "mvex");
    a = fbox(b, "trex", 0, 0); u32(b, 1); u32(b, 1); u32(b, 0); u32(b, 0); u32(b, 0); end(b, a);
    end(b, mvex);
    end(b, moov);
}

/* One frame: moof (mfhd, traf: tfhd, tfdt, trun with 1 sample) + mdat. */
static void fragment(struct mbuf *b, uint32_t seqno, uint64_t dts, uint32_t dur, int idr,
                     const struct mbuf *sample)
{
    size_t moof = box(b, "moof");
    size_t a = fbox(b, "mfhd", 0, 0); u32(b, seqno); end(b, a);
    size_t traf = box(b, "traf");
    a = fbox(b, "tfhd", 0, 0x020000); u32(b, 1); end(b, a);     /* default-base-is-moof */
    a = fbox(b, "tfdt", 1, 0); u64(b, dts); end(b, a);
    a = fbox(b, "trun", 0, 0x000701);                           /* data offset, duration, size, flags */
    u32(b, 1);
    size_t data_off_at = b->n; u32(b, 0);
    u32(b, dur); u32(b, (uint32_t)sample->n);
    u32(b, idr ? 0x02000000 : 0x01010000);                     /* sync / depends-on, non-sync */
    end(b, a);
    end(b, traf); end(b, moof);
    uint32_t off = (uint32_t)(b->n - moof + 8);                 /* from moof start to mdat payload */
    b->p[data_off_at] = off >> 24; b->p[data_off_at + 1] = off >> 16;
    b->p[data_off_at + 2] = off >> 8; b->p[data_off_at + 3] = off;
    u32(b, (uint32_t)(sample->n + 8)); put(b, "mdat", 4);
    put(b, sample->p, sample->n);
}

/* --------------------------------------------------------------- the view */

static int ctl_open(const char *ctl, const char *cmd)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", ctl);
    struct timeval tv = { 5, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 || write_all(s, cmd, strlen(cmd)) < 0) { close(s); return -1; }
    return s;
}

static int read_line(int s, char *line, size_t n)
{
    size_t k = 0;
    for (;;) {
        char c;
        if (read(s, &c, 1) != 1) return -1;
        if (c == '\n') break;
        if (k < n - 1) line[k++] = c;
    }
    line[k] = 0;
    return 0;
}

/* not libc's clock_gettime: it returns garbage on this kernel (ak_time.h) */
static double now_s(void) { return ak_mono_ms() / 1000.0; }

static void ws_text(int cfd, const char *s) { ws_send(cfd, 1, s, strlen(s)); }

/* One browser message (RFC 6455: masked; the page sends nothing bigger than a
 * talk chunk, unfragmented). Returns the opcode, -1 = gone or not understood. */
#define WS_MAX_IN 16384
static int ws_recv(int fd, uint8_t *p, size_t *n)
{
    uint8_t h[8];
    if (read_full(fd, h, 2)) return -1;
    int op = h[0] & 0x0f;
    uint64_t len = h[1] & 0x7f;
    if (!(h[0] & 0x80) || !(h[1] & 0x80)) return -1;       /* fragmented, or not masked */
    if (len == 126) { if (read_full(fd, h + 2, 2)) return -1; len = (uint64_t)h[2] << 8 | h[3]; }
    else if (len == 127) return -1;
    if (len > WS_MAX_IN || read_full(fd, h + 4, 4) || read_full(fd, p, (size_t)len)) return -1;
    for (size_t i = 0; i < len; i++) p[i] ^= h[4 + (i & 3)];
    *n = (size_t)len;
    return op;
}

/* The Talk button's connection to ak_rtsp's TALK. */
struct talk { int fd; double last, refused_until; };

static void talk_stop(struct talk *t, int cfd)
{
    if (t->fd < 0) return;
    close(t->fd);
    t->fd = -1;
    ws_text(cfd, "{\"talk\":\"off\"}");
}

static void talk_audio(struct talk *t, int cfd, const char *ctl, const uint8_t *ulaw, size_t n)
{
    double now = now_s();
    if (t->fd < 0) {
        if (now < t->refused_until) return;
        char line[64] = "";
        int s = ctl_open(ctl, "TALK\n");
        if (s < 0 || read_line(s, line, sizeof line) || strcmp(line, "OK")) {
            if (s >= 0) close(s);
            t->refused_until = now + 2;
            ws_text(cfd, strstr(line, "busy") ? "{\"talk\":\"busy\"}" : "{\"talk\":\"error\"}");
            return;
        }
        t->fd = s;
        ws_text(cfd, "{\"talk\":\"on\"}");
    }
    char hdr[24];
    int hl = snprintf(hdr, sizeof hdr, "T %zu\n", n);
    if (write_all(t->fd, hdr, (size_t)hl) || write_all(t->fd, ulaw, n)) { talk_stop(t, cfd); return; }
    t->last = now;
}

int live_serve(int cfd, const char *ctl)
{
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int s = ctl_open(ctl, "AV\n");
    if (s < 0) {
        ws_text(cfd, "{\"error\":\"ak_rtsp is not answering\"}");
        return 1;
    }
    struct mbuf frame = { 0 }, out = { 0 }, sample = { 0 };
    struct params p = { 0 };
    struct talk talk = { -1, 0, 0 };
    uint8_t *in = malloc(WS_MAX_IN + 1);
    int started = 0, rc = 0;
    uint32_t frag = 0, dur = TIMESCALE / 15;
    unsigned long long ts0 = 0, prev_ts = 0;
    char err[128] = "";
    while (in) {
        struct pollfd pf[2] = { { s, POLLIN, 0 }, { cfd, POLLIN, 0 } };
        if (poll(pf, 2, 250) < 0 && errno != EINTR) break;
        if (talk.fd >= 0 && now_s() - talk.last > 1) talk_stop(&talk, cfd);

        if (pf[1].revents) {                                /* the browser */
            size_t n = 0;
            int op = ws_recv(cfd, in, &n);
            if (op < 0 || op == 8) { if (op == 8) ws_send(cfd, 8, "", 0); goto done; }
            if (op == 9) ws_send(cfd, 10, in, n);           /* ping -> pong */
            else if (op == 2 && n > 4 && !memcmp(in, "TLK1", 4)) talk_audio(&talk, cfd, ctl, in + 4, n - 4);
            else if (op == 1) {
                in[n] = 0;
                if (strstr((char *)in, "\"stop\"")) { talk_stop(&talk, cfd); talk.refused_until = 0; }
            }
        }
        if (!pf[0].revents) continue;

        char line[128];                                     /* ak_rtsp: one message */
        unsigned seq, len;
        unsigned long long ts;
        int idr;
        if (read_line(s, line, sizeof line)) break;
        if (sscanf(line, "A %llu %u", &ts, &len) == 2) {
            uint8_t a[8 + 4096];
            if (len > 4096 || read_full(s, a + 8, len)) break;
            if (!started) continue;
            memcpy(a, "AUD1", 4);
            a[4] = (uint8_t)(ts >> 24); a[5] = (uint8_t)(ts >> 16); a[6] = (uint8_t)(ts >> 8); a[7] = (uint8_t)ts;
            if (ws_send(cfd, 2, a, 8 + len)) goto done;
            continue;
        }
        if (sscanf(line, "F %u %u %llu %d", &seq, &len, &ts, &idr) != 4) { snprintf(err, sizeof err, "%s", line); break; }
        if (len > 4u << 20) break;
        frame.n = 0;
        if (frame.cap < len) { uint8_t *np = realloc(frame.p, len); if (!np) break; frame.p = np; frame.cap = len; }
        if (read_full(s, frame.p, len)) break;
        frame.n = len;

        if (!started) {
            if (!idr) continue;
            each_nal(frame.p, frame.n, grab_params, &p);
            int w = 0, h = 0;
            if (!p.sps_n || !p.pps_n || sps_size(p.sps, p.sps_n, &w, &h)) {
                snprintf(err, sizeof err, "no usable SPS/PPS in the I-frame");
                break;
            }
            char js[128];
            int jn = snprintf(js, sizeof js, "{\"codec\":\"avc1.%02x%02x%02x\",\"width\":%d,\"height\":%d}",
                              p.sps[1], p.sps[2], p.sps[3], w, h);
            out.n = 0;
            init_segment(&out, &p, w, h);
            if (ws_send(cfd, 1, js, (size_t)jn) || ws_send(cfd, 2, out.p, out.n)) { rc = 0; goto done; }
            ts0 = prev_ts = ts;
            started = 1;
        }
        if (ts > prev_ts && ts - prev_ts < 2000) dur = (uint32_t)((ts - prev_ts) * 90);
        prev_ts = ts;
        sample.n = 0;
        each_nal(frame.p, frame.n, to_avcc, &sample);
        if (!sample.n) continue;
        out.n = 0;
        fragment(&out, ++frag, (ts - ts0) * 90, dur, idr, &sample);
        if (ws_send(cfd, 2, out.p, out.n)) goto done;     /* the viewer left */
    }
    if (err[0]) {
        char js[200];
        int jn = snprintf(js, sizeof js, "{\"error\":\"%s\"}", err);
        ws_send(cfd, 1, js, (size_t)jn);
        rc = 1;
    }
done:
    if (talk.fd >= 0) close(talk.fd);
    close(s);
    free(in); free(frame.p); free(out.p); free(sample.p);
    return rc;
}
