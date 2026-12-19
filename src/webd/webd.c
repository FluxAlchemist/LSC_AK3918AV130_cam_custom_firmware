/*
 * webd — the camera's web interface (port 80), for the clean APP image.
 *
 * One static binary, single-threaded poll() loop, started by main.sh at nice 10
 * so it can never take CPU from ak_rtsp. Pages and the JSON API:
 *
 *   GET  /                  the page (page.html, built in)
 *   POST /api/login         password=...       root's password (shadow, or passwd
 *                                              when root's field there isn't "x",
 *                                              the way busybox login decides)
 *   POST /api/logout
 *   GET  /api/status        uptime, memory, load, WiFi, ak_rtsp, RTSP clients
 *   GET  /api/settings      hostname, telnet, ftp, rtsp_user, wifi ssid
 *   POST /api/settings      any of: hostname, telnet, ftp, ssid+psk, rtsp_user+rtsp_pw
 *                           (rtsp_user empty = stream without password)
 *   POST /api/password      old, new           root's password
 *   GET  /api/tune          ak_rtsp's LIST as {name: value}
 *   POST /api/tune          name, value        ak_rtsp SET (live, not kept)
 *   POST /api/tune_save                        ak_rtsp SAVE: keep the tuning across restarts
 *   POST /api/tune_reset                       ak_rtsp RESET: back to the defaults
 *   GET  /api/log?after=N   ak_rtsp's log lines numbered >= N
 *   GET  /api/live          WebSocket: live video as fragmented MP4 (live.c), one
 *                           forked process per viewer, at most LIVE_MAX
 *   POST /api/reboot
 *
 * `webd tls` is the HTTPS front on :443 (tls.c): TLS in, plain HTTP to this
 * process on 127.0.0.1:80. Connections are kept alive between requests.
 * Plain HTTP from anywhere but loopback is redirected (307) to the same URL on
 * https:// while the front is listening; when it isn't (no certificate, crashed),
 * :80 serves everything itself, so the camera can't lock you out. The session
 * cookie is Secure when the login came through the front.
 *
 * Everything but / and /api/login needs the session cookie; POSTs also need the
 * "X-Webd: 1" header (a page on another site can't send it without a CORS
 * preflight, which we never answer). Sessions live in RAM: a reboot logs out.
 *
 * Tuning and the log go through ak_rtsp's local control socket
 * (/tmp/ak_rtsp.sock, src/ak_rtsp/control.h), never :8091, so the PC tuning
 * app keeps its connection.
 *
 * Settings are the files main.sh, ak_rtsp and the setup mode already use, in
 * /etc/config: ak_setup.conf (unknown keys kept), wpa_supplicant.conf, shadow,
 * passwd. They take effect after a restart.
 *
 * Environment (tests): WEBD_PORT=80 WEBD_ETC=/etc/config WEBD_CTL=/tmp/ak_rtsp.sock
 *   WEBD_TLS_PORT=443 (where the redirect points; same variable as webd tls)
 *   WEBD_REBOOT=command (default: reboot -f, then stop the watchdog feeder)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>

#include "md5.h"    /* src/ak_rtsp/md5.c */
#include "live.h"
#include "tls.h"

#ifndef PAGE_HASH
#define PAGE_HASH "dev"   /* the Makefile passes page.html's MD5 */
#endif
#define RTSP_REALM "IPCamera"   /* = RTSP_AUTH_REALM in src/ak_rtsp/rtsp_auth.h */

/* page.html, built in at compile time */
__asm__(".section .rodata\n"
        ".global page_html\npage_html:\n.incbin \"page.html\"\n"
        ".global page_html_end\npage_html_end:\n.byte 0\n"
        ".previous\n");
extern const char page_html[], page_html_end[];

static const char *ETC, *CTL;
static int listen_fd = -1;

/* ------------------------------------------------------------------ helpers */

static double uptime(void)
{
    double up = 0;
    FILE *f = fopen("/proc/uptime", "r");
    if (f) { if (fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
    return up;
}

static const char *env(const char *k, const char *def)
{
    const char *v = getenv(k);
    return v && *v ? v : def;
}

static int write_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        c += w; n -= w;
    }
    return 0;
}

struct buf { char *p; size_t n, cap; };

static void buf_add(struct buf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n + 1) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) return;
        b->p = p; b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_printf(struct buf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) buf_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void buf_json_str(struct buf *b, const char *s)
{
    buf_add(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = *s;
        char e[8];
        if (c == '"' || c == '\\') { e[0] = '\\'; e[1] = c; buf_add(b, e, 2); }
        else if (c < 0x20) { snprintf(e, sizeof e, "\\u%04x", c); buf_add(b, e, 6); }
        else buf_add(b, (char *)&c, 1);
    }
    buf_add(b, "\"", 1);
}

static void wipe(struct buf *b) { if (b->p) memset(b->p, 0, b->cap); free(b->p); *b = (struct buf){ 0 }; }

static void random_hex(char *out, int bytes)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char r[32];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    ssize_t got = fd >= 0 ? read(fd, r, bytes) : -1;
    if (fd >= 0) close(fd);
    if (got != bytes) for (int i = 0; i < bytes; i++) r[i] = rand();   /* never seen */
    for (int i = 0; i < bytes; i++) { out[2 * i] = hex[r[i] >> 4]; out[2 * i + 1] = hex[r[i] & 15]; }
    out[2 * bytes] = 0;
}

/* Same as setupd: .new, fsync, rename, fsync the directory, read back and compare. */
static int write_atomic(const char *path, const char *data, size_t n, mode_t mode)
{
    char tmp[512], dir[512];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    if (write_all(fd, data, n) < 0 || fsync(fd) < 0) { close(fd); unlink(tmp); return -1; }
    close(fd);
    chmod(tmp, mode);
    if (rename(tmp, path) < 0) { unlink(tmp); return -1; }
    snprintf(dir, sizeof dir, "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; int d = open(*dir ? dir : "/", O_RDONLY | O_CLOEXEC); if (d >= 0) { fsync(d); close(d); } }
    char *rb = malloc(n + 1);
    int ok = 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && rb) {
        size_t got = 0;
        ssize_t r;
        while (got <= n && (r = read(fd, rb + got, n + 1 - got)) > 0) got += r;
        ok = got == n && !memcmp(rb, data, n);
    }
    if (fd >= 0) close(fd);
    free(rb);
    return ok ? 0 : -1;
}

static void etc_path(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", ETC, name); }

/* ---------------------------------------------------------- ak_setup.conf */
/* key=value, last one wins (like main.sh's setup_opt). */

static int conf_get(const char *key, char *out, size_t n)
{
    char path[512], line[256];
    size_t kl = strlen(key);
    int found = 0;
    etc_path(path, sizeof path, "ak_setup.conf");
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, key, kl) && line[kl] == '=') { snprintf(out, n, "%s", line + kl + 1); found = 1; }
    }
    fclose(f);
    return found;
}

/* Sets (val != NULL) or removes (val == NULL) each key, keeps every other line. */
static int conf_update(const char *const *keys, const char *const *vals, int count)
{
    char path[512], line[256];
    struct buf b = { 0 };
    etc_path(path, sizeof path, "ak_setup.conf");
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            int drop = 0;
            for (int i = 0; i < count; i++) {
                size_t kl = strlen(keys[i]);
                if (!strncmp(line, keys[i], kl) && line[kl] == '=') drop = 1;
            }
            if (!drop) {
                buf_add(&b, line, strlen(line));
                if (b.p[b.n - 1] != '\n') buf_add(&b, "\n", 1);
            }
        }
        fclose(f);
    } else
        buf_printf(&b, "# written by webd\n");
    for (int i = 0; i < count; i++)
        if (vals[i]) buf_printf(&b, "%s=%s\n", keys[i], vals[i]);
    int rc = write_atomic(path, b.p, b.n, 0644);
    free(b.p);
    return rc;
}

/* ------------------------------------------------------------------- form */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* urlencoded field -> out (NUL-terminated), returns decoded length or -1 if absent/too long */
static int form_get(const char *body, const char *key, char *out, int outsz)
{
    size_t kl = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            int n = 0;
            while (*p && *p != '&') {
                int c = *p++;
                if (c == '+') c = ' ';
                else if (c == '%' && hexval(p[0]) >= 0 && hexval(p[1]) >= 0) { c = hexval(p[0]) * 16 + hexval(p[1]); p += 2; }
                if (n >= outsz - 1) return -1;
                out[n++] = (char)c;
            }
            out[n] = 0;
            return n;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return -1;
}

static int has_field(const char *body, const char *key)
{
    size_t kl = strlen(key);
    for (const char *p = body; p && *p; ) {
        if (!strncmp(p, key, kl) && p[kl] == '=') return 1;
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static int has_ctrl(const char *s, int n)
{
    for (int i = 0; i < n; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 1;
    return 0;
}

/* --------------------------------------------------------------- accounts */
/* root's hash the way busybox login picks it: passwd's field unless it's "x". */

static int root_hash(char *out, size_t n)
{
    char path[512], line[512];
    out[0] = 0;
    etc_path(path, sizeof path, "passwd");
    FILE *f = fopen(path, "r");
    int use_shadow = 1;
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "root:", 5)) continue;
            char *e = strchr(line + 5, ':');
            if (e && strncmp(line + 5, "x:", 2)) { *e = 0; snprintf(out, n, "%s", line + 5); use_shadow = 0; }
            break;
        }
        fclose(f);
    }
    if (!use_shadow) return out[0] ? 0 : -1;
    etc_path(path, sizeof path, "shadow");
    f = fopen(path, "r");
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "root:", 5)) continue;
        char *e = strchr(line + 5, ':');
        if (e) *e = 0;
        line[strcspn(line, "\r\n")] = 0;
        snprintf(out, n, "%s", line + 5);
        break;
    }
    fclose(f);
    return out[0] ? 0 : -1;
}

static int check_root_password(const char *pw)
{
    char hash[256];
    if (root_hash(hash, sizeof hash) || hash[0] == '!' || hash[0] == '*') return 0;
    const char *c = crypt(pw, hash);
    return c && !strcmp(c, hash);
}

/* MD5-crypt, as busybox mkpasswd -m md5 makes it; the camera's login reads it. */
static int set_root_password(const char *pw, char *err, size_t errsz)
{
    static const char a64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    char salt[16] = "$1$", rnd[17], hash[128], path[512], line[512];
    random_hex(rnd, 8);
    for (int i = 0; i < 8; i++) salt[3 + i] = a64[(unsigned char)rnd[i] * 7 % 64];
    salt[11] = '$'; salt[12] = 0;
    const char *h = crypt(pw, salt);
    if (!h || strncmp(h, "$1$", 3) || strchr(h, ':')) { snprintf(err, errsz, "crypt failed"); return -1; }
    snprintf(hash, sizeof hash, "%s", h);
    const char *chk = crypt(pw, hash);
    if (!chk || strcmp(chk, hash)) { snprintf(err, errsz, "crypt check failed"); return -1; }

    /* shadow: replace root's hash, keep every other line and field */
    struct buf b = { 0 };
    int have_root = 0;
    etc_path(path, sizeof path, "shadow");
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "root:", 5)) {
                char *rest = strchr(line + 5, ':');
                buf_printf(&b, "root:%s", hash);
                if (rest) buf_add(&b, rest, strlen(rest)); else buf_add(&b, ":0:0:99999:7:::\n", 16);
                if (b.p[b.n - 1] != '\n') buf_add(&b, "\n", 1);
                have_root = 1;
            } else
                buf_add(&b, line, strlen(line));
        }
        fclose(f);
    }
    if (!have_root) buf_printf(&b, "root:%s:0:0:99999:7:::\n", hash);
    int rc = write_atomic(path, b.p, b.n, 0600);
    free(b.p); b = (struct buf){ 0 };
    if (rc) { snprintf(err, errsz, "could not write %s", path); return -1; }

    /* passwd: root's field must be "x" or login ignores shadow (setupd's fix) */
    etc_path(path, sizeof path, "passwd");
    f = fopen(path, "r");
    if (f) {
        int changed = 0;
        while (fgets(line, sizeof line, f)) {
            char *rest;
            if (!strncmp(line, "root:", 5) && (rest = strchr(line + 5, ':')) && strncmp(line + 5, "x:", 2)) {
                buf_printf(&b, "root:x");
                buf_add(&b, rest, strlen(rest));
                changed = 1;
            } else
                buf_add(&b, line, strlen(line));
        }
        fclose(f);
        if (changed) {
            struct stat st;
            mode_t m = stat(path, &st) == 0 ? (st.st_mode & 07777) : 0644;
            rc = write_atomic(path, b.p, b.n, m);
        }
        free(b.p);
        if (rc) { snprintf(err, errsz, "could not write %s", path); return -1; }
    }
    sync();
    return 0;
}

/* --------------------------------------------------------------- sessions */

#define NSESS 8
#define SESS_IDLE 3600          /* s without a request */
#define SESS_MAX  (12 * 3600)   /* s since login */
static struct { char id[33]; double born, seen; } sess[NSESS];

static int session_ok(const char *req)
{
    const char *c = strcasestr(req, "\r\nCookie:");
    if (!c) return 0;
    const char *s = strstr(c, "webd=");
    if (!s) return 0;
    s += 5;
    double now = uptime();
    for (int i = 0; i < NSESS; i++) {
        if (!sess[i].id[0]) continue;
        if (now - sess[i].seen > SESS_IDLE || now - sess[i].born > SESS_MAX) { sess[i].id[0] = 0; continue; }
        if (!strncmp(s, sess[i].id, 32) && !isalnum((unsigned char)s[32])) { sess[i].seen = now; return 1; }
    }
    return 0;
}

static const char *session_new(void)
{
    int k = 0;
    for (int i = 0; i < NSESS; i++) {
        if (!sess[i].id[0]) { k = i; break; }
        if (sess[i].seen < sess[k].seen) k = i;       /* full: drop the least recently used */
    }
    random_hex(sess[k].id, 16);
    sess[k].born = sess[k].seen = uptime();
    return sess[k].id;
}

static void session_end(const char *req)
{
    const char *c = strcasestr(req, "\r\nCookie:");
    const char *s = c ? strstr(c, "webd=") : NULL;
    if (!s) return;
    for (int i = 0; i < NSESS; i++)
        if (sess[i].id[0] && !strncmp(s + 5, sess[i].id, 32)) sess[i].id[0] = 0;
}

/* Wrong passwords: the next attempt is refused for 1 s, after 5 in a row for 30 s.
 * Global, not per client: there is one account, and this keeps no table. */
static int fail_streak;
static double login_locked_until;

/* -------------------------------------------------- ak_rtsp control socket */

/* Sends one command, collects reply lines until "." (multi = 1) or one line. */
static int ctl_cmd(const char *cmd, int multi, struct buf *out)
{
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", CTL);
    struct timeval tv = { 2, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { close(s); return -1; }
    char line[300];
    snprintf(line, sizeof line, "%s\n", cmd);
    if (write_all(s, line, strlen(line)) < 0) { close(s); return -1; }
    char tmp[2048];
    int rc = -1;
    for (;;) {
        ssize_t r = read(s, tmp, sizeof tmp);
        if (r <= 0) break;
        buf_add(out, tmp, r);
        if (!multi && memchr(tmp, '\n', r)) { rc = 0; break; }
        if (multi && out->n >= 2 && (!strcmp(out->p, ".\n") ||
                                     (out->n >= 3 && !strcmp(out->p + out->n - 3, "\n.\n")))) { rc = 0; break; }
    }
    close(s);
    return rc;
}

/* ----------------------------------------------------------------- status */

static void meminfo(long *total, long *avail)
{
    char line[128];
    *total = *avail = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        sscanf(line, "MemTotal: %ld", total);
        sscanf(line, "MemAvailable: %ld", avail);
    }
    fclose(f);
}

void wlan_ip(char *out, size_t n)
{
    snprintf(out, n, "-");
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return;
    struct ifreq r;
    memset(&r, 0, sizeof r);
    snprintf(r.ifr_name, sizeof r.ifr_name, "wlan0");
    if (ioctl(s, SIOCGIFADDR, &r) == 0)
        inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, out, n);
    close(s);
}

static int wifi_level(void)
{
    char line[256];
    int level = 0;
    FILE *f = fopen("/proc/net/wireless", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        float lq, lv;
        char *p = strstr(line, "wlan0:");
        if (p && sscanf(p + 6, "%*x %f %f", &lq, &lv) == 2) level = (int)lv;
    }
    fclose(f);
    return level;
}

/* SSID from wpa_supplicant.conf: hex (setupd/webd) or quoted. */
static void wifi_ssid(char *out, size_t n)
{
    char path[512], line[256];
    out[0] = 0;
    etc_path(path, sizeof path, "wpa_supplicant.conf");
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "ssid=");
        if (!p || (p > line && p[-1] != ' ' && p[-1] != '\t')) continue;   /* not scan_ssid= */
        p += 5;
        p[strcspn(p, "\r\n")] = 0;
        if (*p == '"') { char *e = strrchr(p + 1, '"'); if (e) *e = 0; snprintf(out, n, "%s", p + 1); }
        else {
            size_t k = 0;
            for (; p[0] && p[1] && hexval(p[0]) >= 0 && hexval(p[1]) >= 0 && k < n - 1; p += 2)
                out[k++] = (char)(hexval(p[0]) * 16 + hexval(p[1]));
            out[k] = 0;
        }
        break;
    }
    fclose(f);
}

/* pid and CPU ticks of the first process named NAME */
static int proc_find(const char *name, unsigned long *ticks)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int pid = 0;
    if (!d) return 0;
    while (!pid && (e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char path[64], st[512];
        snprintf(path, sizeof path, "/proc/%s/stat", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t r = read(fd, st, sizeof st - 1);
        close(fd);
        if (r <= 0) continue;
        st[r] = 0;
        char *l = strchr(st, '('), *rp = strrchr(st, ')');
        if (!l || !rp || (size_t)(rp - l - 1) != strlen(name) || strncmp(l + 1, name, rp - l - 1)) continue;
        unsigned long ut = 0, stt = 0;
        /* fields after ")": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime */
        if (sscanf(rp + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &stt) == 2) {
            pid = atoi(e->d_name);
            if (ticks) *ticks = ut + stt;
        }
    }
    closedir(d);
    return pid;
}

static int rtsp_clients(void)
{
    char line[256];
    int n = 0;
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        unsigned lport, st;
        if (sscanf(line, " %*d: %*x:%x %*x:%*x %x", &lport, &st) == 2 && lport == 554 && st == 1) n++;
    }
    fclose(f);
    return n;
}

static int sd_mounted(void)
{
    char line[256];
    int m = 0;
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, " /mnt ") && strstr(line, "vfat")) m = 1;
    fclose(f);
    return m;
}

static void status_json(struct buf *b)
{
    static double t_prev;
    static unsigned long ticks_prev;
    static int pid_prev;
    char host[64] = "", ip[32], ssid[64];
    long mt, ma;
    double la[3] = { 0, 0, 0 };
    gethostname(host, sizeof host - 1);
    wlan_ip(ip, sizeof ip);
    wifi_ssid(ssid, sizeof ssid);
    meminfo(&mt, &ma);
    FILE *f = fopen("/proc/loadavg", "r");
    if (f) { if (fscanf(f, "%lf %lf %lf", &la[0], &la[1], &la[2]) != 3) {} fclose(f); }
    unsigned long ticks = 0;
    int pid = proc_find("ak_rtsp", &ticks);
    double now = uptime(), cpu = -1;
    if (pid && pid == pid_prev && now - t_prev > 0.5)
        cpu = (double)(ticks - ticks_prev) / sysconf(_SC_CLK_TCK) / (now - t_prev) * 100;
    if (pid != pid_prev || now - t_prev > 0.5) { t_prev = now; ticks_prev = ticks; pid_prev = pid; }

    buf_printf(b, "{\"hostname\":");
    buf_json_str(b, host);
    buf_printf(b, ",\"uptime\":%.0f,\"load\":[%.2f,%.2f,%.2f],\"mem_total_kb\":%ld,\"mem_avail_kb\":%ld,",
               now, la[0], la[1], la[2], mt, ma);
    buf_printf(b, "\"ip\":");
    buf_json_str(b, ip);
    buf_printf(b, ",\"ssid\":");
    buf_json_str(b, ssid);
    buf_printf(b, ",\"wifi_dbm\":%d,\"ak_rtsp_pid\":%d,\"ak_rtsp_cpu\":%.1f,\"rtsp_clients\":%d,\"sd\":%d}",
               wifi_level(), pid, cpu, rtsp_clients(), sd_mounted());
}

/* --------------------------------------------------------------- settings */

static void settings_json(struct buf *b)
{
    char v[128], host[64] = "", ssid[64];
    buf_printf(b, "{\"hostname\":");
    if (!conf_get("hostname", host, sizeof host)) gethostname(host, sizeof host - 1);
    buf_json_str(b, host);
    buf_printf(b, ",\"telnet\":%d", conf_get("telnet", v, sizeof v) ? v[0] == '1' : 1);
    buf_printf(b, ",\"ftp\":%d", conf_get("ftp", v, sizeof v) ? v[0] == '1' : 1);
    buf_printf(b, ",\"rtsp_user\":");
    if (!conf_get("rtsp_user", v, sizeof v)) v[0] = 0;
    buf_json_str(b, v);
    wifi_ssid(ssid, sizeof ssid);
    buf_printf(b, ",\"ssid\":");
    buf_json_str(b, ssid);
    buf_add(b, "}", 1);
}

/* setupd's rules, so the page and the setup page accept the same things. */
static const char *check_rtsp_login(const char *user, int un, const char *pw, int pn)
{
    if (un > 32) return "Stream user name: at most 32 characters";
    for (int i = 0; i < un; i++)
        if (!isalnum((unsigned char)user[i]) && !strchr("-_.", user[i]))
            return "Stream user name: only letters, digits and - _ .";
    if (pn < 6 || pn > 64) return "Stream password: 6 to 64 characters";
    for (int i = 0; i < pn; i++)
        if ((unsigned char)pw[i] < 0x21 || (unsigned char)pw[i] > 0x7e || strchr(":@/?#%", pw[i]))
            return "Stream password: printable characters, no spaces or : @ / ? # %";
    return NULL;
}

static const char *write_wifi(const char *ssid, int sn, const char *psk, int pn)
{
    static char err[160];
    if (sn < 1 || sn > 32 || has_ctrl(ssid, sn)) return "WiFi name: 1 to 32 characters";
    if (pn && (pn < 8 || pn > 63)) return "WiFi password: 8 to 63 characters (or empty for an open network)";
    for (int i = 0; i < pn; i++)
        if ((unsigned char)psk[i] < 0x20 || (unsigned char)psk[i] > 0x7e) return "WiFi password: only printable ASCII";
    struct buf b = { 0 };
    buf_printf(&b, "ctrl_interface=/var/run/wpa_supplicant\n# written by webd\nnetwork={\n    ssid=");
    for (int i = 0; i < sn; i++) buf_printf(&b, "%02x", (unsigned char)ssid[i]);
    buf_printf(&b, "\n    scan_ssid=1\n");
    if (pn) { buf_printf(&b, "    key_mgmt=WPA-PSK\n    psk=\""); buf_add(&b, psk, pn); buf_printf(&b, "\"\n"); }
    else buf_printf(&b, "    key_mgmt=NONE\n");
    buf_printf(&b, "}\n");
    char path[512];
    etc_path(path, sizeof path, "wpa_supplicant.conf");
    int rc = write_atomic(path, b.p, b.n, 0600);
    wipe(&b);
    if (rc) { snprintf(err, sizeof err, "could not write %s", path); return err; }
    return NULL;
}

/* Validates everything first, then writes: a bad field changes nothing. */
static const char *save_settings(const char *body)
{
    char host[80], v[8], user[64], pw[128], pw2[128], ssid[64], psk[128];
    const char *keys[6], *vals[6];
    int nk = 0, hn = -1, un = -1, pn = 0, sn = -1, kn = 0;
    const char *e;

    if (has_field(body, "hostname")) {
        hn = form_get(body, "hostname", host, sizeof host);
        if (hn < 1 || hn > 63) return "Device name: 1 to 63 characters";
        for (int i = 0; i < hn; i++)
            if (!isalnum((unsigned char)host[i]) && host[i] != '-') return "Device name: only letters, digits and -";
        if (host[0] == '-' || host[hn - 1] == '-') return "Device name must not start or end with -";
        keys[nk] = "hostname"; vals[nk++] = host;
    }
    static char tv[2], fv[2];
    if (has_field(body, "telnet")) { form_get(body, "telnet", v, sizeof v); tv[0] = v[0] == '1' ? '1' : '0'; keys[nk] = "telnet"; vals[nk++] = tv; }
    if (has_field(body, "ftp")) { form_get(body, "ftp", v, sizeof v); fv[0] = v[0] == '1' ? '1' : '0'; keys[nk] = "ftp"; vals[nk++] = fv; }

    char ha1[33];
    if (has_field(body, "rtsp_user")) {
        un = form_get(body, "rtsp_user", user, sizeof user);
        if (un < 0) return "Stream user name: at most 32 characters";
        if (un > 0) {
            pn = form_get(body, "rtsp_pw", pw, sizeof pw);
            int pn2 = form_get(body, "rtsp_pw2", pw2, sizeof pw2);
            if (pn < 0) pn = 0;
            if ((e = check_rtsp_login(user, un, pw, pn))) { memset(pw, 0, sizeof pw); return e; }
            if (pn2 != pn || strcmp(pw, pw2)) { memset(pw, 0, sizeof pw); memset(pw2, 0, sizeof pw2); return "The two stream passwords differ"; }
            md5_ctx c;
            uint8_t d[16];
            md5_init(&c);
            md5_update(&c, user, un);
            md5_update(&c, ":" RTSP_REALM ":", sizeof(":" RTSP_REALM ":") - 1);
            md5_update(&c, pw, pn);
            md5_final(&c, d);
            md5_to_hex(d, ha1);
            memset(&c, 0, sizeof c); memset(pw, 0, sizeof pw); memset(pw2, 0, sizeof pw2);
        }
        keys[nk] = "rtsp_user"; vals[nk++] = un > 0 ? user : NULL;
        keys[nk] = "rtsp_ha1"; vals[nk++] = un > 0 ? ha1 : NULL;
    }
    if (has_field(body, "ssid")) {
        sn = form_get(body, "ssid", ssid, sizeof ssid);
        kn = form_get(body, "psk", psk, sizeof psk);
        if (kn < 0) kn = 0, psk[0] = 0;
        if (sn < 1 || sn > 32) { memset(psk, 0, sizeof psk); return "WiFi name: 1 to 32 characters"; }
    }

    if (sn > 0) {
        e = write_wifi(ssid, sn, psk, kn);
        memset(psk, 0, sizeof psk);
        if (e) return e;
    }
    if (nk && conf_update(keys, vals, nk)) return "could not write ak_setup.conf";
    sync();
    return NULL;
}

/* ------------------------------------------------------------------ reboot */

/* reboot -f is unreliable on this board: like sd_update.sh, stop the watchdog
 * feeder if we're still alive 10 s later, and the hardware watchdog resets us. */
static void do_reboot(void)
{
    const char *cmd = env("WEBD_REBOOT",
        "sync; sleep 1; reboot -f; sleep 10; [ -f /tmp/wdt_feeder.pid ] && kill $(cat /tmp/wdt_feeder.pid)");
    pid_t p = fork();
    if (p == 0) {
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

/* ------------------------------------------------------------------- HTTP */

/* Keep-alive: a connection serves requests one after the other (the page
 * polls every few seconds, and through webd tls each new connection costs a
 * TLS handshake). A request has REQ_SECS to arrive and be answered; between
 * requests a connection may sit IDLE_SECS. When all MAXC are taken, a new
 * connection pushes out the longest idle one. */
#define MAXC 16
#define MAXBODY 4096
#define REQ_SECS 15
#define IDLE_SECS 10
struct conn { int fd; char in[8192]; int inlen; struct buf out; size_t off; double t0; int idle, close, lo; };
static struct conn conns[MAXC];

static void respond(struct conn *c, const char *status, const char *ctype, const char *extra,
                    const char *body, size_t blen)
{
    buf_printf(&c->out, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
               "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
               "Connection: %s\r\n%s\r\n", status, ctype, blen, c->close ? "close" : "keep-alive",
               extra ? extra : "");
    buf_add(&c->out, body, blen);
}

static void respond_json(struct conn *c, struct buf *b)
{
    respond(c, "200 OK", "application/json", NULL, b->p ? b->p : "{}", b->p ? b->n : 2);
    free(b->p);
}

static void respond_result(struct conn *c, const char *err, const char *status_on_err)
{
    struct buf b = { 0 };
    if (err) { buf_add(&b, "{\"ok\":0,\"error\":", 16); buf_json_str(&b, err); buf_add(&b, "}", 1); }
    else buf_add(&b, "{\"ok\":1}", 8);
    respond(c, err ? status_on_err : "200 OK", "application/json", NULL, b.p, b.n);
    free(b.p);
}

static void api_tune_get(struct conn *c)
{
    struct buf r = { 0 }, b = { 0 };
    if (ctl_cmd("LIST", 1, &r)) { free(r.p); respond_result(c, "ak_rtsp is not answering", "503 Service Unavailable"); return; }
    buf_add(&b, "{", 1);
    int first = 1;
    for (char *l = strtok(r.p, "\n"); l; l = strtok(NULL, "\n")) {
        char *eq = strchr(l, '=');
        if (!eq || l[0] == '.') continue;
        *eq = 0;
        if (!first) buf_add(&b, ",", 1);
        first = 0;
        buf_json_str(&b, l);
        buf_add(&b, ":", 1);
        buf_json_str(&b, eq + 1);
    }
    buf_add(&b, "}", 1);
    free(r.p);
    respond_json(c, &b);
}

static void api_tune_set(struct conn *c, const char *body)
{
    char name[64], value[64], cmd[160];
    if (form_get(body, "name", name, sizeof name) < 1 || form_get(body, "value", value, sizeof value) < 1) {
        respond_result(c, "name and value needed", "400 Bad Request"); return;
    }
    for (char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '.' && *p != '_') { respond_result(c, "bad name", "400 Bad Request"); return; }
    for (char *p = value; *p; p++) if (!isalnum((unsigned char)*p) && !strchr(".-_", *p)) { respond_result(c, "bad value", "400 Bad Request"); return; }
    snprintf(cmd, sizeof cmd, "SET %s %s", name, value);
    struct buf r = { 0 };
    if (ctl_cmd(cmd, 0, &r)) { free(r.p); respond_result(c, "ak_rtsp is not answering", "503 Service Unavailable"); return; }
    r.p[strcspn(r.p, "\r\n")] = 0;
    if (!strncmp(r.p, "OK", 2)) respond_result(c, NULL, NULL);
    else respond_result(c, r.p, "409 Conflict");
    free(r.p);
}

/* SAVE / RESET: ak_rtsp keeps the tuning in /etc/config (control.h) */
static void api_tune_cmd(struct conn *c, const char *cmd)
{
    struct buf r = { 0 };
    if (ctl_cmd(cmd, 0, &r)) { free(r.p); respond_result(c, "ak_rtsp is not answering", "503 Service Unavailable"); return; }
    r.p[strcspn(r.p, "\r\n")] = 0;
    if (!strncmp(r.p, "OK", 2)) respond_result(c, NULL, NULL);
    else respond_result(c, r.p, "500 Internal Server Error");
    free(r.p);
}

static void api_log(struct conn *c, const char *query)
{
    unsigned after = 0;
    const char *a = query ? strstr(query, "after=") : NULL;
    if (a) after = (unsigned)strtoul(a + 6, NULL, 10);
    char cmd[40];
    snprintf(cmd, sizeof cmd, "LOGTAIL %u", after);
    struct buf r = { 0 }, b = { 0 };
    if (ctl_cmd(cmd, 1, &r)) { free(r.p); respond_result(c, "ak_rtsp is not answering", "503 Service Unavailable"); return; }
    unsigned next = after;
    buf_add(&b, "{\"lines\":[", 10);
    int first = 1;
    for (char *l = strtok(r.p, "\n"); l; l = strtok(NULL, "\n")) {
        unsigned n;
        int off = 0;
        if (sscanf(l, "L %u %n", &n, &off) < 1 || !off) continue;
        if (!first) buf_add(&b, ",", 1);
        first = 0;
        buf_json_str(&b, l + off);
        next = n + 1;
    }
    buf_printf(&b, "],\"next\":%u}", next);
    free(r.p);
    respond_json(c, &b);
}

/* Live view: the WebSocket handshake, then a child process streams (live.c).
 * Same-origin only (Origin's host must be the Host header): browsers send
 * cookies on cross-site WebSockets otherwise. */
#define LIVE_MAX 2
static pid_t live_pids[LIVE_MAX];

static int header(const char *req, const char *name, char *out, size_t n)
{
    char pat[64];
    snprintf(pat, sizeof pat, "\r\n%s:", name);
    const char *h = strcasestr(req, pat);
    if (!h) return 0;
    h += strlen(pat);
    while (*h == ' ') h++;
    size_t k = 0;
    while (h[k] && h[k] != '\r' && k < n - 1) { out[k] = h[k]; k++; }
    out[k] = 0;
    return 1;
}

static void api_live(struct conn *c, const char *req)
{
    char key[64], host[128], origin[160], up[32];
    if (!header(req, "Upgrade", up, sizeof up) || strcasecmp(up, "websocket") ||
        !header(req, "Sec-WebSocket-Key", key, sizeof key) || strlen(key) > 40) {
        respond_result(c, "WebSocket upgrade expected", "400 Bad Request"); return;
    }
    if (!header(req, "Host", host, sizeof host) || !header(req, "Origin", origin, sizeof origin)) {
        respond_result(c, "Host and Origin needed", "403 Forbidden"); return;
    }
    const char *o = strstr(origin, "://");
    if (!o || strcmp(o + 3, host)) { respond_result(c, "cross-origin live view refused", "403 Forbidden"); return; }
    int slot = -1;
    for (int i = 0; i < LIVE_MAX; i++)
        if (!live_pids[i] || kill(live_pids[i], 0) < 0) { live_pids[i] = 0; if (slot < 0) slot = i; }
    if (slot < 0) { respond_result(c, "Too many live viewers", "503 Service Unavailable"); return; }

    char accept[29], resp[256];
    ws_accept_key(key, accept);
    int n = snprintf(resp, sizeof resp, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
    pid_t pid = fork();
    if (pid < 0) { respond_result(c, "fork failed", "500 Internal Server Error"); return; }
    if (pid == 0) {
        close(listen_fd);
        int fl = fcntl(c->fd, F_GETFL);
        fcntl(c->fd, F_SETFL, fl & ~O_NONBLOCK);
        if (write_all(c->fd, resp, n) == 0) live_serve(c->fd, CTL);
        _exit(0);
    }
    live_pids[slot] = pid;
    close(c->fd);                    /* the child has it now */
    c->fd = -1;
}

/* ---------------------------------------------------------- HTTP -> HTTPS */

static int tls_port;

/* Is the HTTPS front (webd tls, IPv4) listening? */
static int tls_listening(void)
{
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return 0;
    char line[256];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned lport, st;
        if (sscanf(line, " %*d: %*x:%x %*x:%*x %x", &lport, &st) == 2 && (int)lport == tls_port && st == 0x0A) found = 1;
    }
    fclose(f);
    return found;
}

/* A plain-HTTP request from the network: answer with a redirect to the same
 * URL on https (returns 1), or 0 to serve it here (front not running). */
static int redirect_https(struct conn *c, const char *req)
{
    if (c->lo || !tls_listening()) return 0;
    char target[1024] = "", host[256] = "";
    if (sscanf(req, "%*7s %1023s", target) != 1 || target[0] != '/') strcpy(target, "/");
    if (header(req, "Host", host, sizeof host)) {
        char *e = host[0] == '[' ? strchr(host, ']') : NULL;   /* [v6]:port */
        e = e ? strchr(e, ':') : strchr(host, ':');
        if (e) *e = 0;
        for (char *h = host; *h; h++)
            if (!isalnum((unsigned char)*h) && !strchr(".-[]:", *h)) { host[0] = 0; break; }
    }
    if (!host[0]) {                      /* no usable Host: the address it reached us on */
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        if (getsockname(c->fd, (struct sockaddr *)&a, &al) < 0 || !inet_ntop(AF_INET, &a.sin_addr, host, sizeof host))
            return 0;
    }
    char port[8] = "";
    if (tls_port != 443) snprintf(port, sizeof port, ":%d", tls_port);
    struct buf b = { 0 };
    buf_printf(&b, "Location: https://%s%s", host, port);
    buf_add(&b, target, strlen(target));
    buf_add(&b, "\r\n", 2);
    respond(c, "307 Temporary Redirect", "text/plain", b.p, "use https\n", 10);
    free(b.p);
    return 1;
}

static void http_handle(struct conn *c, char *req, char *body)
{
    if (redirect_https(c, req)) return;
    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);
    char *q = strchr(path, '?');
    if (q) *q++ = 0;
    int get = !strcmp(method, "GET"), post = !strcmp(method, "POST");

    if (get && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        respond(c, "200 OK", "text/html; charset=utf-8", "ETag: \"" PAGE_HASH "\"\r\n",
                page_html, page_html_end - page_html);
        return;
    }
    if (strncmp(path, "/api/", 5)) { respond(c, "404 Not Found", "text/plain", NULL, "not found\n", 10); return; }
    const char *a = path + 5;
    if (post && !strcasestr(req, "\r\nX-Webd: 1")) { respond_result(c, "missing X-Webd header", "403 Forbidden"); return; }

    if (post && !strcmp(a, "login")) {
        double now = uptime();
        if (now < login_locked_until) { respond_result(c, "Too many wrong passwords, wait a moment", "429 Too Many Requests"); return; }
        char pw[129];
        int n = form_get(body, "password", pw, sizeof pw);
        int ok = n > 0 && check_root_password(pw);
        memset(pw, 0, sizeof pw);
        if (!ok) {
            fail_streak++;
            login_locked_until = now + (fail_streak >= 5 ? 30 : 1);
            fprintf(stderr, "webd: wrong password (%d in a row)\n", fail_streak);
            respond_result(c, "Wrong password", "401 Unauthorized");
            return;
        }
        fail_streak = 0;
        char cookie[128];
        snprintf(cookie, sizeof cookie, "Set-Cookie: webd=%s; Path=/; HttpOnly; SameSite=Strict%s\r\n",
                 session_new(), c->lo ? "; Secure" : "");
        respond(c, "200 OK", "application/json", cookie, "{\"ok\":1}", 8);
        return;
    }
    if (!session_ok(req)) { respond_result(c, "login required", "401 Unauthorized"); return; }

    struct buf b = { 0 };
    if (post && !strcmp(a, "logout")) {
        session_end(req);
        respond(c, "200 OK", "application/json", "Set-Cookie: webd=; Path=/; Max-Age=0\r\n", "{\"ok\":1}", 8);
    } else if (get && !strcmp(a, "status")) {
        status_json(&b); respond_json(c, &b);
    } else if (get && !strcmp(a, "settings")) {
        settings_json(&b); respond_json(c, &b);
    } else if (post && !strcmp(a, "settings")) {
        respond_result(c, save_settings(body), "400 Bad Request");
    } else if (post && !strcmp(a, "password")) {
        char old[129], nw[129], nw2[129], err[160] = "";
        int on = form_get(body, "old", old, sizeof old), nn = form_get(body, "new", nw, sizeof nw);
        int nn2 = form_get(body, "new2", nw2, sizeof nw2);
        const char *e = NULL;
        if (on < 1 || !check_root_password(old)) e = "The current password is wrong";
        else if (nn < 6 || nn > 64 || has_ctrl(nw, nn)) e = "New password: 6 to 64 characters";
        else if (nn2 != nn || strcmp(nw, nw2)) e = "The two new passwords differ";
        else if (set_root_password(nw, err, sizeof err)) e = err;
        memset(old, 0, sizeof old); memset(nw, 0, sizeof nw); memset(nw2, 0, sizeof nw2);
        respond_result(c, e, "400 Bad Request");
    } else if (get && !strcmp(a, "tune")) {
        api_tune_get(c);
    } else if (post && !strcmp(a, "tune")) {
        api_tune_set(c, body);
    } else if (post && !strcmp(a, "tune_save")) {
        api_tune_cmd(c, "SAVE");
    } else if (post && !strcmp(a, "tune_reset")) {
        api_tune_cmd(c, "RESET");
    } else if (get && !strcmp(a, "log")) {
        api_log(c, q);
    } else if (get && !strcmp(a, "live")) {
        api_live(c, req);
    } else if (post && !strcmp(a, "reboot")) {
        respond_result(c, NULL, NULL);
        do_reboot();
    } else
        respond(c, "404 Not Found", "text/plain", NULL, "not found\n", 10);
}

static void conn_close(struct conn *c)
{
    if (c->fd >= 0) close(c->fd);
    free(c->out.p);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

/* Handles the request in c->in once it is complete. */
static void conn_parse(struct conn *c)
{
    char *end = strstr(c->in, "\r\n\r\n");
    if (!end) { if (c->inlen >= (int)sizeof c->in - 1) conn_close(c); return; }
    *end = 0;
    char *body = end + 4;
    long clen = 0;
    char *cl = strcasestr(c->in, "\r\nContent-Length:");
    if (cl) clen = strtol(cl + 17, NULL, 10);
    if (clen < 0 || clen > MAXBODY) { conn_close(c); return; }
    if (c->in + c->inlen - body < clen) { *end = '\r'; return; }   /* wait for the rest */
    char keep = body[clen];
    body[clen] = 0;
    /* HTTP/1.1 keeps the connection unless it says close; 1.0 only if it asks */
    char conn_hdr[32] = "";
    header(c->in, "Connection", conn_hdr, sizeof conn_hdr);
    char *eol = strstr(c->in, "\r\n");
    size_t ll = eol ? (size_t)(eol - c->in) : strlen(c->in);
    c->close = ll >= 8 && !strncmp(c->in + ll - 8, "HTTP/1.0", 8) ? !strcasestr(conn_hdr, "keep-alive")
                                                                  : !!strcasestr(conn_hdr, "close");
    http_handle(c, c->in, body);
    if (c->fd < 0) { conn_close(c); return; }     /* handed to a live-view child */
    body[clen] = keep;
    int used = (int)(body + clen - c->in), rest = c->inlen - used;   /* a pipelined next request */
    memmove(c->in, c->in + used, rest);
    memset(c->in + rest, 0, sizeof c->in - rest); /* forms carry passwords */
    c->inlen = -1 - rest;                         /* request done, now writing; -1-inlen kept */
}

static void conn_read(struct conn *c)
{
    ssize_t n = read(c->fd, c->in + c->inlen, sizeof c->in - 1 - c->inlen);
    if (n <= 0) { if (n < 0 && (errno == EAGAIN || errno == EINTR)) return; conn_close(c); return; }
    if (c->idle) { c->idle = 0; c->t0 = uptime(); }
    c->inlen += n;
    c->in[c->inlen] = 0;
    conn_parse(c);
}

static void conn_write(struct conn *c)
{
    ssize_t n = write(c->fd, c->out.p + c->off, c->out.n - c->off);
    if (n < 0) { if (errno != EAGAIN && errno != EINTR) conn_close(c); return; }
    c->off += n;
    if (c->off < c->out.n) return;
    if (c->close) { conn_close(c); return; }
    free(c->out.p);                               /* response sent: wait for the next request */
    c->out = (struct buf){ 0 };
    c->off = 0;
    c->inlen = -1 - c->inlen;
    c->t0 = uptime();
    c->idle = c->inlen == 0;
    if (!c->idle) conn_parse(c);
}

int main(int argc, char **argv)
{
    ETC = env("WEBD_ETC", "/etc/config");
    if (argc > 1 && !strcmp(argv[1], "tls")) return tls_main(ETC);   /* HTTPS front, tls.c */
    CTL = env("WEBD_CTL", "/tmp/ak_rtsp.sock");
    int port = atoi(env("WEBD_PORT", "80"));
    tls_port = atoi(env("WEBD_TLS_PORT", "443"));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);           /* reboot and live-view children reap themselves */
    if (chdir("/") < 0) {}

    int hs = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1;
    listen_fd = hs;
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY };
    setsockopt(hs, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (hs < 0 || bind(hs, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(hs, 8) < 0) {
        fprintf(stderr, "webd: cannot listen on :%d: %s\n", port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "webd: listening on :%d (etc %s, control %s)\n", port, ETC, CTL);
    for (int i = 0; i < MAXC; i++) conns[i].fd = -1;

    for (;;) {
        struct pollfd pf[MAXC + 1];
        int np = 0, ci[MAXC];
        pf[np++] = (struct pollfd){ hs, POLLIN, 0 };
        for (int i = 0; i < MAXC; i++) {
            if (conns[i].fd < 0) continue;
            ci[np - 1] = i;
            pf[np++] = (struct pollfd){ conns[i].fd, conns[i].inlen >= 0 ? POLLIN : POLLOUT, 0 };
        }
        int r = poll(pf, np, 1000);
        double now = uptime();
        if (r > 0) {
            if (pf[0].revents & POLLIN) {
                struct sockaddr_in pa;
                socklen_t pl = sizeof pa;
                int fd = accept4(hs, (struct sockaddr *)&pa, &pl, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd >= 0) {
                    int k, old = -1;
                    for (k = 0; k < MAXC && conns[k].fd >= 0; k++)
                        if (conns[k].idle && (old < 0 || conns[k].t0 < conns[old].t0)) old = k;
                    if (k == MAXC && old >= 0) { conn_close(&conns[old]); k = old; }
                    if (k == MAXC) close(fd);
                    else {
                        memset(&conns[k], 0, sizeof conns[k]);
                        conns[k].fd = fd; conns[k].t0 = now;
                        conns[k].lo = (ntohl(pa.sin_addr.s_addr) >> 24) == 127;   /* the HTTPS front (or a local tool) */
                    }
                }
            }
            for (int j = 1; j < np; j++) {
                struct conn *c = &conns[ci[j - 1]];
                if (c->fd < 0 || !pf[j].revents) continue;
                if (c->inlen >= 0) conn_read(c); else conn_write(c);
            }
        }
        for (int i = 0; i < MAXC; i++)       /* slow, stuck or long idle clients */
            if (conns[i].fd >= 0 && now - conns[i].t0 > (conns[i].idle ? IDLE_SECS : REQ_SECS))
                conn_close(&conns[i]);
    }
}
