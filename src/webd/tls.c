/*
 * tls.c — `webd tls`: HTTPS on :443 in front of webd on 127.0.0.1:80.
 *
 * Browsers give a page the microphone (the live view's Talk button) only over
 * a secure connection, so the web interface needs HTTPS. This is a TLS
 * terminator, nothing more: one forked child per connection does the TLS
 * (BearSSL, src/webd/build_bearssl.sh) and passes the bytes both ways to a
 * plain connection to webd on :80. Sessions, the API and the live view's
 * WebSocket all stay in the one webd process; :80 keeps working as it was.
 *
 * Certificate: self-signed, so the browser warns once. EC P-256 key and an
 * X.509 v3 certificate written here (BearSSL has no certificate writer):
 * CN = hostname, subjectAltName = hostname, hostname.local and the WiFi
 * address, extendedKeyUsage serverAuth (iOS/macOS need SAN + EKU even for
 * a certificate the user accepts by hand), valid 2019-01-01 .. 2049-12-31
 * (the camera has no clock; before 2019-07 Apple's 825-day rule doesn't apply).
 * Files in /etc/config: webd_tls.key (the 32-byte private scalar, 0600),
 * webd_tls.crt (DER), webd_tls.san ("hostname ip", what the certificate
 * names). A new certificate (same key) when the hostname or the address
 * changed; at boot it waits up to 60 s for the address first.
 *
 * Environment (tests): WEBD_TLS_PORT=443 WEBD_PORT=80 (upstream)
 *   WEBD_ETC=/etc/config WEBD_TLS_WAIT=60 (s to wait for the WiFi address)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#include "ak_time.h"   /* src/ak_rtsp */
#include "bearssl.h"
#include "tls.h"

#define TLS_MAX 12              /* connections at once (one child each) */
#define IDLE_MS 60000           /* no traffic either way: give up */

/* ------------------------------------------------------------- DER writer */

struct der { uint8_t p[2048]; size_t n; int err; };

static void put(struct der *d, const void *s, size_t n)
{
    if (d->n + n > sizeof d->p) { d->err = 1; return; }
    memcpy(d->p + d->n, s, n);
    d->n += n;
}

/* tag + length + contents */
static void tlv(struct der *d, uint8_t tag, const void *s, size_t n)
{
    uint8_t h[4];
    size_t hl = 0;
    h[hl++] = tag;
    if (n < 128) h[hl++] = (uint8_t)n;
    else if (n < 256) { h[hl++] = 0x81; h[hl++] = (uint8_t)n; }
    else { h[hl++] = 0x82; h[hl++] = (uint8_t)(n >> 8); h[hl++] = (uint8_t)n; }
    put(d, h, hl);
    put(d, s, n);
}

/* wraps everything in *in as one element of out */
static void wrap(struct der *out, uint8_t tag, const struct der *in)
{
    if (in->err) out->err = 1;
    tlv(out, tag, in->p, in->n);
}

static const uint8_t OID_ECDSA_SHA256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02 };
static const uint8_t OID_EC_PUBKEY[]    = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
static const uint8_t OID_P256[]         = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
static const uint8_t OID_CN[]           = { 0x55, 0x04, 0x03 };
static const uint8_t OID_SAN[]          = { 0x55, 0x1d, 0x11 };
static const uint8_t OID_EKU[]          = { 0x55, 0x1d, 0x25 };
static const uint8_t OID_KU[]           = { 0x55, 0x1d, 0x0f };
static const uint8_t OID_SERVER_AUTH[]  = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01 };

static void name(struct der *out, const char *cn)
{
    struct der atv = { .n = 0 }, set = { .n = 0 }, rdn = { .n = 0 };
    tlv(&atv, 0x06, OID_CN, sizeof OID_CN);
    tlv(&atv, 0x0c, cn, strlen(cn));                           /* UTF8String */
    wrap(&set, 0x30, &atv);
    wrap(&rdn, 0x31, &set);
    wrap(out, 0x30, &rdn);
}

static void extension(struct der *exts, const uint8_t *oid, size_t on, int critical, const struct der *val)
{
    struct der e = { .n = 0 }, os = { .n = 0 };
    tlv(&e, 0x06, oid, on);
    if (critical) tlv(&e, 0x01, "\xff", 1);
    wrap(&os, 0x04, val);
    put(&e, os.p, os.n);
    wrap(exts, 0x30, &e);
}

/* The whole certificate into *crt. ip may be NULL. 0 on success. */
static int make_cert(const br_ec_private_key *sk, const br_ec_public_key *pk, const char *host,
                     const char *ip, const br_prng_class **rng, struct der *crt)
{
    struct der tbs = { .n = 0 }, t = { .n = 0 }, alg = { .n = 0 };

    t.n = 0; tlv(&t, 0x02, "\x02", 1); wrap(&tbs, 0xa0, &t);   /* [0] version v3 */
    uint8_t serial[16];
    (*rng)->generate(rng, serial, sizeof serial);
    serial[0] = (serial[0] & 0x7f) | 0x40;                      /* positive, no leading zero */
    tlv(&tbs, 0x02, serial, sizeof serial);
    tlv(&alg, 0x06, OID_ECDSA_SHA256, sizeof OID_ECDSA_SHA256);
    wrap(&tbs, 0x30, &alg);
    name(&tbs, host);
    t.n = 0;
    tlv(&t, 0x17, "190101000000Z", 13);                         /* UTCTime */
    tlv(&t, 0x17, "491231235959Z", 13);
    wrap(&tbs, 0x30, &t);
    name(&tbs, host);

    struct der spki = { .n = 0 }, a = { .n = 0 };
    uint8_t bits[1 + 65];
    if (pk->qlen != 65) return -1;
    tlv(&a, 0x06, OID_EC_PUBKEY, sizeof OID_EC_PUBKEY);
    tlv(&a, 0x06, OID_P256, sizeof OID_P256);
    wrap(&spki, 0x30, &a);
    bits[0] = 0;
    memcpy(bits + 1, pk->q, 65);
    tlv(&spki, 0x03, bits, sizeof bits);
    wrap(&tbs, 0x30, &spki);

    struct der exts = { .n = 0 }, v = { .n = 0 }, gn = { .n = 0 }, seq = { .n = 0 };
    char local[80];
    snprintf(local, sizeof local, "%s.local", host);
    tlv(&gn, 0x82, host, strlen(host));                         /* dNSName */
    tlv(&gn, 0x82, local, strlen(local));
    struct in_addr in;
    if (ip && inet_pton(AF_INET, ip, &in) == 1) tlv(&gn, 0x87, &in, 4);   /* iPAddress */
    wrap(&v, 0x30, &gn);
    extension(&exts, OID_SAN, sizeof OID_SAN, 0, &v);
    v.n = 0; gn.n = 0;
    tlv(&gn, 0x06, OID_SERVER_AUTH, sizeof OID_SERVER_AUTH);
    wrap(&v, 0x30, &gn);
    extension(&exts, OID_EKU, sizeof OID_EKU, 0, &v);
    v.n = 0;
    tlv(&v, 0x03, "\x07\x80", 2);                               /* digitalSignature */
    extension(&exts, OID_KU, sizeof OID_KU, 1, &v);
    wrap(&seq, 0x30, &exts);
    wrap(&tbs, 0xa3, &seq);

    struct der tbs_seq = { .n = 0 };
    wrap(&tbs_seq, 0x30, &tbs);
    if (tbs_seq.err) return -1;

    br_sha256_context h;
    uint8_t hash[32], sig[BR_EC_KBUF_PUB_MAX_SIZE * 2 + 16];
    br_sha256_init(&h);
    br_sha256_update(&h, tbs_seq.p, tbs_seq.n);
    br_sha256_out(&h, hash);
    size_t sl = br_ecdsa_sign_asn1_get_default()(br_ec_get_default(), &br_sha256_vtable, hash, sk, sig + 1);
    if (!sl) return -1;
    sig[0] = 0;                                                  /* BIT STRING: no unused bits */

    struct der body = { .n = 0 };
    put(&body, tbs_seq.p, tbs_seq.n);
    wrap(&body, 0x30, &alg);
    tlv(&body, 0x03, sig, sl + 1);
    crt->n = 0;
    wrap(crt, 0x30, &body);
    return crt->err ? -1 : 0;
}

/* ------------------------------------------------------------ key + cert */

static uint8_t g_skey_x[32], g_cert[2048];
static size_t g_cert_len;
static br_ec_private_key g_sk;
static br_x509_certificate g_chain;

static int read_file(const char *path, void *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap);
    close(fd);
    return (int)n;
}

static int write_file(const char *path, const void *buf, size_t n, mode_t mode)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    int ok = write(fd, buf, n) == (ssize_t)n && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, path) < 0) { unlink(tmp); return -1; }
    return 0;
}

static int load_or_make(const char *etc)
{
    char kp[512], cp[512], sp[512], host[64] = "", ip[32], want[128], have[128] = "";
    snprintf(kp, sizeof kp, "%s/webd_tls.key", etc);
    snprintf(cp, sizeof cp, "%s/webd_tls.crt", etc);
    snprintf(sp, sizeof sp, "%s/webd_tls.san", etc);
    gethostname(host, sizeof host - 1);
    if (!host[0]) snprintf(host, sizeof host, "IPCamera");

    int key_ok = read_file(kp, g_skey_x, sizeof g_skey_x) == 32;
    int crt_n = read_file(cp, g_cert, sizeof g_cert);
    int n = read_file(sp, have, sizeof have - 1);
    have[n > 0 ? n : 0] = 0;
    have[strcspn(have, "\n")] = 0;

    /* at boot WiFi may not be up yet: wait for the address, but not forever */
    int wait = atoi(getenv("WEBD_TLS_WAIT") ? getenv("WEBD_TLS_WAIT") : "60");
    for (;;) {
        wlan_ip(ip, sizeof ip);
        if (strcmp(ip, "-") || wait-- <= 0) break;
        if (key_ok && crt_n > 0 && !strncmp(have, host, strlen(host)) && have[strlen(host)] == ' ') break;
        sleep(1);
    }
    snprintf(want, sizeof want, "%s %s", host, ip);
    int same = !strcmp(have, want) ||
               (!strcmp(ip, "-") && !strncmp(have, host, strlen(host)) && have[strlen(host)] == ' ');

    br_hmac_drbg_context rng;
    uint8_t seed[48];
    if (read_file("/dev/urandom", seed, sizeof seed) != (int)sizeof seed) { fprintf(stderr, "webd tls: no /dev/urandom\n"); return -1; }
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof seed);
    memset(seed, 0, sizeof seed);

    g_sk.curve = BR_EC_secp256r1;
    if (!key_ok) {
        uint8_t kbuf[BR_EC_KBUF_PRIV_MAX_SIZE];
        if (br_ec_keygen(&rng.vtable, br_ec_get_default(), &g_sk, kbuf, BR_EC_secp256r1) != 32) return -1;
        memcpy(g_skey_x, kbuf, 32);
        memset(kbuf, 0, sizeof kbuf);
        if (write_file(kp, g_skey_x, 32, 0600)) { fprintf(stderr, "webd tls: cannot write %s\n", kp); return -1; }
        same = 0;
    }
    g_sk.x = g_skey_x;
    g_sk.xlen = 32;
    if (key_ok && crt_n > 0 && same) {
        g_cert_len = (size_t)crt_n;
    } else {
        uint8_t pbuf[BR_EC_KBUF_PUB_MAX_SIZE];
        br_ec_public_key pk;
        struct der crt = { .n = 0 };
        if (!br_ec_compute_pub(br_ec_get_default(), &pk, pbuf, &g_sk) ||
            make_cert(&g_sk, &pk, host, strcmp(ip, "-") ? ip : NULL, &rng.vtable, &crt)) {
            fprintf(stderr, "webd tls: making the certificate failed\n");
            return -1;
        }
        memcpy(g_cert, crt.p, crt.n);
        g_cert_len = crt.n;
        char line[140];
        int ln = snprintf(line, sizeof line, "%s\n", want);
        if (write_file(cp, g_cert, g_cert_len, 0644) || write_file(sp, line, (size_t)ln, 0644))
            fprintf(stderr, "webd tls: cannot save the certificate (using it anyway)\n");
        sync();
        fprintf(stderr, "webd tls: new certificate for %s\n", want);
    }
    g_chain.data = g_cert;
    g_chain.data_len = g_cert_len;
    return 0;
}

/* ------------------------------------------------------------ connection */

/* not libc's clock_gettime: it returns garbage on this kernel (ak_time.h) */
static long long now_ms(void) { return ak_mono_ms(); }

static int upstream(int port)
{
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) < 0) { if (s >= 0) close(s); return -1; }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    fcntl(s, F_SETFL, O_NONBLOCK);
    return s;
}

/* Runs one TLS connection to its end (in a child). The plain side connects
 * once the handshake is done; when webd closes it (Connection: close, idle
 * keep-alive), the TLS side is closed too and the browser reconnects. */
static void serve(int cfd, int up_port)
{
    static br_ssl_server_context sc;
    static uint8_t iobuf[BR_SSL_BUFSIZE_BIDI];
    br_ssl_server_init_full_ec(&sc, &g_chain, 1, BR_KEYTYPE_EC, &g_sk);
    br_ssl_engine_add_flags(&sc.eng, BR_OPT_ENFORCE_SERVER_PREFERENCES);   /* ChaCha20 first: no AES hardware */
    br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof iobuf, 1);
    br_ssl_server_reset(&sc);
    br_ssl_engine_context *e = &sc.eng;

    fcntl(cfd, F_SETFL, O_NONBLOCK);
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int ufd = -1, closing = 0;
    long long last = now_ms();
    for (;;) {
        unsigned st = br_ssl_engine_current_state(e);
        if (st & BR_SSL_CLOSED) break;
        if (closing && !(st & BR_SSL_SENDREC)) break;   /* close_notify sent; don't wait for the browser's */
        if (ufd < 0 && !closing && (st & (BR_SSL_SENDAPP | BR_SSL_RECVAPP))) {
            if ((ufd = upstream(up_port)) < 0) { br_ssl_engine_close(e); closing = 1; continue; }
        }
        struct pollfd pf[2] = { { cfd, 0, 0 }, { ufd, 0, 0 } };
        if (st & BR_SSL_SENDREC) pf[0].events |= POLLOUT;
        if (st & BR_SSL_RECVREC) pf[0].events |= POLLIN;
        if (ufd >= 0 && (st & BR_SSL_RECVAPP)) pf[1].events |= POLLOUT;
        if (ufd >= 0 && (st & BR_SSL_SENDAPP)) pf[1].events |= POLLIN;
        int r = poll(pf, 2, 1000);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) { if (now_ms() - last > IDLE_MS) break; continue; }
        last = now_ms();

        size_t len;
        uint8_t *b;
        if ((pf[0].revents & POLLOUT) && (b = br_ssl_engine_sendrec_buf(e, &len))) {
            ssize_t w = write(cfd, b, len);
            if (w < 0 && errno != EAGAIN && errno != EINTR) break;
            if (w > 0) br_ssl_engine_sendrec_ack(e, (size_t)w);
        }
        if ((pf[0].revents & (POLLIN | POLLHUP | POLLERR)) && (b = br_ssl_engine_recvrec_buf(e, &len))) {
            ssize_t n = read(cfd, b, len);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) break;   /* browser gone */
            if (n > 0) br_ssl_engine_recvrec_ack(e, (size_t)n);
        }
        if ((pf[1].revents & (POLLOUT | POLLERR | POLLHUP)) && (b = br_ssl_engine_recvapp_buf(e, &len))) {
            ssize_t w = write(ufd, b, len);
            if (w < 0 && errno != EAGAIN && errno != EINTR) { close(ufd); ufd = -1; br_ssl_engine_close(e); closing = 1; continue; }
            if (w > 0) br_ssl_engine_recvapp_ack(e, (size_t)w);
        }
        if ((pf[1].revents & (POLLIN | POLLHUP | POLLERR)) && (b = br_ssl_engine_sendapp_buf(e, &len))) {
            ssize_t n = read(ufd, b, len);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {          /* webd closed it */
                close(ufd); ufd = -1; br_ssl_engine_close(e); closing = 1; continue;
            }
            if (n > 0) { br_ssl_engine_sendapp_ack(e, (size_t)n); br_ssl_engine_flush(e, 0); }
        }
    }
    int err = br_ssl_engine_last_error(e);
    if (err && err != BR_ERR_IO && getenv("WEBD_TLS_DEBUG")) fprintf(stderr, "webd tls: connection error %d\n", err);
    if (ufd >= 0) close(ufd);
    close(cfd);
}

int tls_main(const char *etc)
{
    int port = atoi(getenv("WEBD_TLS_PORT") ? getenv("WEBD_TLS_PORT") : "443");
    int up_port = atoi(getenv("WEBD_PORT") ? getenv("WEBD_PORT") : "80");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);           /* children reap themselves */
    if (chdir("/") < 0) {}

    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY };
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ls < 0 || bind(ls, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(ls, 8) < 0) {
        fprintf(stderr, "webd tls: cannot listen on :%d: %s\n", port, strerror(errno));
        return 1;
    }
    if (load_or_make(etc)) return 1;
    fprintf(stderr, "webd tls: listening on :%d -> 127.0.0.1:%d\n", port, up_port);

    pid_t kids[TLS_MAX] = { 0 };
    for (;;) {
        int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR) continue; sleep(1); continue; }
        int slot = -1;
        for (int i = 0; i < TLS_MAX; i++)
            if (!kids[i] || kill(kids[i], 0) < 0) { kids[i] = 0; if (slot < 0) slot = i; }
        if (slot < 0) { close(fd); continue; }
        pid_t pid = fork();
        if (pid == 0) {
            close(ls);
            serve(fd, up_port);
            _exit(0);
        }
        if (pid > 0) kids[slot] = pid;
        close(fd);
    }
}
