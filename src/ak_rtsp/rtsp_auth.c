#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#include "md5.h"
#include "rtsp_auth.h"

static bool g_enabled;
static char g_user[64];
static char g_ha1[33];      /* empty = invalid config, nothing matches */

static bool valid_user(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= sizeof(g_user)) return false;
    for (; *s; s++)
        if (*s < 0x21 || *s > 0x7e || *s == ':' || *s == '"' || *s == '\\') return false;
    return true;
}

/* Lower-cases in place; false unless exactly 32 hex digits. */
static bool valid_ha1(char *s) {
    if (strlen(s) != 32) return false;
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'F') *s += 'a' - 'A';
        if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return false;
    }
    return true;
}

void rtsp_auth_load(const char *path) {
    g_enabled = false;
    g_user[0] = g_ha1[0] = '\0';

    FILE *f = fopen(path, "r");
    if (!f) {
        printf("[auth] %s not readable: RTSP authentication off\n", path);
        return;
    }
    char line[256], user[256] = "", ha1[256] = "";
    bool have_user = false;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        /* Last one wins, like main.sh's setup_opt. */
        if (strncmp(line, "rtsp_user=", 10) == 0) {
            snprintf(user, sizeof(user), "%s", line + 10);
            have_user = true;
        } else if (strncmp(line, "rtsp_ha1=", 9) == 0) {
            snprintf(ha1, sizeof(ha1), "%s", line + 9);
        }
    }
    fclose(f);

    if (!have_user || user[0] == '\0') {
        printf("[auth] no rtsp_user in %s: RTSP authentication off\n", path);
        return;
    }
    g_enabled = true;
    if (!valid_user(user) || !valid_ha1(ha1)) {
        printf("[auth] rtsp_user/rtsp_ha1 in %s invalid: refusing all RTSP clients\n", path);
        return;
    }
    snprintf(g_user, sizeof(g_user), "%s", user);
    snprintf(g_ha1, sizeof(g_ha1), "%s", ha1);
    printf("[auth] RTSP Digest authentication on (user \"%s\")\n", g_user);
}

bool rtsp_auth_enabled(void) { return g_enabled; }

void rtsp_auth_new_nonce(char out[33]) {
    uint8_t r[16];
    int fd = open("/dev/urandom", O_RDONLY);
    ssize_t got = fd >= 0 ? read(fd, r, sizeof(r)) : -1;
    if (fd >= 0) close(fd);
    if (got != (ssize_t)sizeof(r)) {
        /* Never seen; still unique per connection, just guessable. */
        struct { struct timespec ts; int rnd; void *p; } seed;
        clock_gettime(CLOCK_MONOTONIC, &seed.ts);
        seed.rnd = rand();
        seed.p = out;
        md5_ctx c;
        md5_init(&c);
        md5_update(&c, &seed, sizeof(seed));
        md5_final(&c, r);
    }
    md5_to_hex(r, out);
}

/* -------------------------------------------------------------------------
 * Authorization: Digest k=v, k="v", ...
 * ------------------------------------------------------------------------- */
typedef struct {
    char username[64], realm[64], nonce[64], uri[512], response[40];
    char qop[16], nc[16], cnonce[128], algorithm[16];
} digest_params;

/* Copies [p, p+n) into dst; false if it doesn't fit (rejects the header). */
static bool put(char *dst, size_t cap, const char *p, size_t n) {
    if (n >= cap) return false;
    memcpy(dst, p, n);
    dst[n] = '\0';
    return true;
}

static bool parse_digest(const char *s, size_t n, digest_params *d) {
    memset(d, 0, sizeof(*d));
    const char *end = s + n;
    while (s < end && (*s == ' ' || *s == '\t')) s++;
    if (end - s < 7 || strncasecmp(s, "Digest", 6) != 0 || (s[6] != ' ' && s[6] != '\t'))
        return false;
    s += 7;

    while (s < end) {
        while (s < end && (*s == ' ' || *s == '\t' || *s == ',')) s++;
        if (s >= end) break;
        const char *k = s;
        while (s < end && *s != '=' && *s != ',' && *s != ' ') s++;
        size_t klen = (size_t)(s - k);
        while (s < end && *s == ' ') s++;
        if (s >= end || *s != '=') return false;
        s++;
        while (s < end && *s == ' ') s++;

        const char *v;
        size_t vlen;
        if (s < end && *s == '"') {
            v = ++s;
            while (s < end && *s != '"') s++;
            if (s >= end) return false;          /* unterminated quote */
            vlen = (size_t)(s - v);
            s++;
        } else {
            v = s;
            while (s < end && *s != ',' && *s != ' ' && *s != '\t') s++;
            vlen = (size_t)(s - v);
        }

#define FIELD(name) \
        if (klen == sizeof(#name) - 1 && strncasecmp(k, #name, klen) == 0) { \
            if (!put(d->name, sizeof(d->name), v, vlen)) return false;      \
            continue;                                                        \
        }
        FIELD(username) FIELD(realm) FIELD(nonce) FIELD(uri) FIELD(response)
        FIELD(qop) FIELD(nc) FIELD(cnonce) FIELD(algorithm)
#undef FIELD
        /* opaque, userhash, ...: ignored */
    }
    return true;
}

/* Constant-time for equal lengths (the 32-char response compare). */
static bool ct_eq(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    unsigned diff = (unsigned)(na ^ nb);
    for (size_t i = 0; i < na && i < nb; i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

static void md5_parts(char out[33], const char *const *parts, int count) {
    md5_ctx c;
    uint8_t dig[16];
    md5_init(&c);
    for (int i = 0; i < count; i++) {
        if (i) md5_update(&c, ":", 1);
        md5_update(&c, parts[i], strlen(parts[i]));
    }
    md5_final(&c, dig);
    md5_to_hex(dig, out);
}

rtsp_auth_result rtsp_auth_check(const char *hdr, size_t hdr_len,
                                 const char *method, size_t method_len,
                                 const char *nonce) {
    if (!g_enabled) return RTSP_AUTH_OK;
    if (!hdr) return RTSP_AUTH_MISSING;

    digest_params d;
    if (!parse_digest(hdr, hdr_len, &d)) {
        /* "Basic ..." or anything else: answered with the Digest challenge. */
        size_t i = 0;
        while (i < hdr_len && (hdr[i] == ' ' || hdr[i] == '\t')) i++;
        return (hdr_len - i >= 6 && strncasecmp(hdr + i, "Digest", 6) == 0)
               ? RTSP_AUTH_BAD : RTSP_AUTH_MISSING;
    }
    if (g_ha1[0] == '\0') return RTSP_AUTH_BAD;
    if (!d.response[0] || !d.nonce[0] || !d.uri[0]) return RTSP_AUTH_BAD;
    if (d.algorithm[0] && strcasecmp(d.algorithm, "MD5") != 0) return RTSP_AUTH_BAD;
    if (strcmp(d.realm, RTSP_AUTH_REALM) != 0) return RTSP_AUTH_BAD;

    char m[16];
    if (!put(m, sizeof(m), method, method_len)) return RTSP_AUTH_BAD;

    /* d.uri is not compared with the request line: VLC 3 (live555
     * 2016.11.28) sends the base URL as uri= on its SETUP/PLAY for
     * rtsp://.../streamid=N (seen on the PC harness 2026-10-30). The nonce
     * is per connection, so replaying a response elsewhere doesn't work.
     *
     * The response is computed with the client's own nonce, so a client
     * that replays an old connection's Authorization with the right
     * password is told stale=TRUE (retry silently) rather than "wrong
     * password". */
    char ha2[33], expect[33];
    const char *a2[] = { m, d.uri };
    md5_parts(ha2, a2, 2);
    if (d.qop[0]) {
        if (strcasecmp(d.qop, "auth") != 0 || !d.nc[0] || !d.cnonce[0]) return RTSP_AUTH_BAD;
        const char *r[] = { g_ha1, d.nonce, d.nc, d.cnonce, d.qop, ha2 };
        md5_parts(expect, r, 6);
    } else {
        const char *r[] = { g_ha1, d.nonce, ha2 };
        md5_parts(expect, r, 3);
    }
    for (char *p = d.response; *p; p++)
        if (*p >= 'A' && *p <= 'F') *p += 'a' - 'A';

    /* & not &&: both compares always run */
    bool ok = (int)ct_eq(d.username, g_user) & (int)ct_eq(d.response, expect);
    if (!ok) return RTSP_AUTH_BAD;
    return strcmp(d.nonce, nonce) == 0 ? RTSP_AUTH_OK : RTSP_AUTH_STALE;
}
