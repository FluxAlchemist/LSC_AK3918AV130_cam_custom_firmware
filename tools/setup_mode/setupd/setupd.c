/*
 * setupd — phone setup server for the SD-card setup mode (docs/sd_card_ap_setup.md §3).
 *
 * One static binary (zig cc, arm-linux-musleabi, arm926ej-s), started from /tmp by the
 * card's /hostapd entry script. Modes (argv[1], or the name it is run under):
 *
 *   setupd [serve]              HTTP on :80 (the setup page + JSON API) and a captive DNS
 *                               on :53 that answers every A query with our own address.
 *                               Runs the install steps one at a time as
 *                               "sh $AKS_DIR/setup.sh <step>" and shows their progress.
 *   setupd wdt [-p PIDFILE] [--takeover]
 *                               Hardware watchdog feeder. Never writes 'V'.
 *   setupd pad FILE SIZE        Append 0xFF bytes to FILE until it is SIZE bytes.
 *   setupd sound NAME           Play one of the setup sounds (trigger, ready, step, tick,
 *                               success, error) on the speaker; the entry script uses it.
 *   watchdog|cmdserver|msgserver|anyka_ipc
 *                               Stub: exit 0. The entry script bind-mounts this binary over
 *                               the vendor daemons in /usr/bin, so stock's start_service
 *                               starts nothing (no vendor watchdog holding /dev/watchdog,
 *                               no anyka_ipc taking wlan0 or RAM).
 *
 * /dev/watchdog (ak_top_wdt, disassembled 2026-10-30): single open (a second open gets
 * EBUSY), nowayout=1 (closing never stops it, 'V' doesn't either), every open, write and
 * WDIOC_KEEPALIVE feeds it, and the board resets ~7 s after the last feed.
 *
 * Settings (step "settings") are written here, not in the shell script, so passwords never
 * pass through a shell, a command line or the environment: wpa_supplicant.conf (SSID as hex),
 * shadow (MD5-crypt from busybox "mkpasswd -m md5 -P 0" over a pipe, checked with crypt()),
 * ak_setup.conf (telnet=, ftp=, hostname=, and rtsp_user= + rtsp_ha1= for ak_rtsp's Digest
 * login; HA1 is computed when the form arrives and the stream password is wiped at once).
 *
 * Environment (defaults are the real setup mode; the dev test overrides them):
 *   AKS_DIR=/tmp/ak_setup   tools + setup.sh      AKS_SD=/tmp/sd       card root
 *   AKS_ETC=/etc/config     settings target       AKS_LOG=$AKS_SD/ak_setup/setup.log
 *   AKS_IP=172.14.10.1      AKS_HTTP_PORT=80      AKS_DNS_PORT=53
 *   AKS_DRYRUN=1            no flash / flag rename / reboot (setup.sh), settings only
 *                           to a non-/etc/config AKS_ETC
 *   AKS_SWEEP=0             don't kill leftover processes running from /usr
 *   AKS_USR=/usr            where the APP partition is mounted (sweep; setup.sh)
 *   AKS_SH=/bin/sh          shell for setup.sh (tests: /bin/busybox = busybox ash)
 *   AKS_SOUND=0             no sounds (also a toggle on the page); AKS_PCM=FILE (tests):
 *                           write the samples to FILE instead of the speaker
 *   AKS_LED=/sys/class/leds/state_led
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <time.h>
#include <unistd.h>
#include <linux/watchdog.h>

#include "page.h"   /* generated from page.html: page_html[], page_html_len */
#include "md5.h"    /* src/ak_rtsp/md5.c, shared with ak_rtsp */

#define RTSP_REALM "IPCamera"   /* = RTSP_AUTH_REALM in src/ak_rtsp/rtsp_auth.h */

static const char *AKS_DIR, *AKS_SD, *AKS_ETC, *AKS_IP, *AKS_LED, *AKS_USR;
static char log_path[512];
static int dryrun, sweep_on;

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

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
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

/* ---------------------------------------------------------------- the log */
/* Every line goes to the card (fsync'd, so it survives a power cut) and to a
 * ring the page shows. Passwords are never logged. */

#define LOG_LINES 60
#define LOG_W 200
static char ring[LOG_LINES][LOG_W];
static int ring_n, ring_head;
static int log_fd = -1;

static void log_open(const char *path)
{
    if (log_fd >= 0) close(log_fd);
    log_fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (log_fd >= 0) snprintf(log_path, sizeof log_path, "%s", path);
}

static void logline(const char *fmt, ...)
{
    char msg[LOG_W - 16], line[LOG_W + 4];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    int n = snprintf(line, sizeof line, "[%.1f] %s\n", uptime(), msg);
    if (n >= (int)sizeof line) n = sizeof line - 1;
    fputs(line, stderr);
    if (log_fd >= 0) { write_all(log_fd, line, n); fsync(log_fd); }
    snprintf(ring[ring_head], LOG_W, "%s", msg);
    ring_head = (ring_head + 1) % LOG_LINES;
    if (ring_n < LOG_LINES) ring_n++;
}

/* -------------------------------------------------------------- the steps */

enum { ST_PENDING, ST_RUNNING, ST_OK, ST_FAIL, ST_SKIP };
static const char *st_name[] = { "pending", "running", "ok", "fail", "skip" };

struct step { const char *id, *title; int state, pct; char msg[160]; };
static struct step steps[] = {
    { "backup",   "Back up the flash to the card" },
    { "unit",     "Collect this camera's own drivers" },
    { "build",    "Build the new firmware" },
    { "verify",   "Check the new firmware" },
    { "flash",    "Write the firmware" },
    { "settings", "Save your settings" },
    { "finish",   "Finish and restart" },
};
#define NSTEPS (int)(sizeof steps / sizeof steps[0])
enum { STEP_BACKUP, STEP_UNIT, STEP_BUILD, STEP_VERIFY, STEP_FLASH, STEP_SETTINGS, STEP_FINISH };

enum { PH_DETECTING, PH_IDLE, PH_RUNNING, PH_FAILED, PH_DONE, PH_REBOOTING, PH_RESTORING, PH_RESTORED };
static const char *ph_name[] = { "detecting", "idle", "running", "failed", "done", "rebooting",
                                 "restoring", "restored" };
enum { MODE_INSTALL, MODE_BACKUP };

static int phase = PH_DETECTING, mode = MODE_INSTALL, cur_step;
static int app_dirty;               /* APP partition partly written: no reboot until fixed */
static char error_msg[300];

/* @info key=value from setup.sh (unit detection, backup state, ...) */
#define NINFO 40
static char info_k[NINFO][32], info_v[NINFO][160];
static int ninfo;

static void info_set(const char *k, const char *v)
{
    int i;
    for (i = 0; i < ninfo; i++) if (!strcmp(info_k[i], k)) break;
    if (i == ninfo) { if (ninfo == NINFO) return; ninfo++; }
    snprintf(info_k[i], sizeof info_k[i], "%s", k);
    snprintf(info_v[i], sizeof info_v[i], "%s", v);
}

static const char *info_get(const char *k)
{
    for (int i = 0; i < ninfo; i++) if (!strcmp(info_k[i], k)) return info_v[i];
    return "";
}

/* settings from the form, kept in RAM only */
static struct { int set; char ssid[33]; int ssid_len; char psk[64]; char rootpw[65];
                char hostname[64]; int telnet, ftp;
                char rtsp_user[33], rtsp_ha1[33]; } cfg;       /* hostname "" = main.sh default,
                                                                   rtsp_user "" = open stream */

/* --------------------------------------------------------------------- LED */

static void led_write(const char *f, const char *v)
{
    char p[256];
    snprintf(p, sizeof p, "%s/%s", AKS_LED, f);
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) { write_all(fd, v, strlen(v)); close(fd); }
}

static void led(int off_ms, int on_ms)      /* off_ms 0 = solid on */
{
    static int last_off = -1, last_on = -1;
    char v[16];
    if (off_ms == last_off && on_ms == last_on) return;
    last_off = off_ms; last_on = on_ms;
    led_write("brightness", "1");
    if (!off_ms) { led_write("trigger", "none"); led_write("brightness", "1"); return; }
    led_write("trigger", "timer");
    snprintf(v, sizeof v, "%d", off_ms); led_write("delay_off", v);
    snprintf(v, sizeof v, "%d", on_ms); led_write("delay_on", v);
}

static double last_http;            /* uptime of the last page/API request */

static int flash_writing(void)
{
    return phase == PH_RESTORING || (phase == PH_RUNNING && cur_step == STEP_FLASH &&
                                     steps[STEP_FLASH].state == ST_RUNNING);
}

/* One LED (state_led), kernel timer trigger: it keeps its pattern even while
 * nothing runs (e.g. while /usr is being overwritten). */
static void led_update(void)
{
    switch (phase) {
    case PH_RUNNING: case PH_RESTORING:
        if (flash_writing()) led(60, 60);       /* writing flash: don't unplug */
        else led(200, 200);                     /* working */
        break;
    case PH_FAILED: led(1000, 150); break;      /* same error pattern as sd_update.sh */
    case PH_DONE: case PH_REBOOTING: case PH_RESTORED: led(0, 0); break;
    default:
        if (last_http > 0 && uptime() - last_http < 10) led(2000, 100);  /* page open */
        else led(1000, 1000);                   /* waiting for the phone */
    }
}

/* ------------------------------------------------------------------- sound */
/* Soft tones on the camera speaker. Playback replays stock's sequence exactly as
 * ak_rtsp's talkback does (src/ak_rtsp/audio.c, ioctl numbers from ak_ioctls.h):
 * SET_SOURCES 4 (DAC), SET_SPEAKER 1 (amp), PREPARE 8 kHz mono 16-bit, 16 periods
 * of 512 frames, RESUME, SET_GAIN 3 (stock), 200 ms of silence first (start
 * crackle), SET_SOURCES 0 (mute) at the end. Quiet on purpose: sine tones with
 * fades, peak amplitude 0.2 of full scale (ticks 0.06-0.07). Each sound plays in a
 * forked child, so setupd never blocks on the speaker; a missing or busy
 * device just means no sound. AKS_SOUND=0 or the page's toggle mutes it. */

#define PCM_SET_SOURCES 0x40045010
#define PCM_GET_SOURCES 0x80045010
#define PCM_SET_GAIN    0x40045030
#define PCM_GET_GAIN    0x80045030
#define PCM_SET_SPEAKER 0x40045081
#define PCM_GET_RATE    0x800450ea
#define PCM_PREPARE     0x401c50e0
#define PCM_RESUME      0x000050e1
struct pcm_pars { uint32_t format, rate, channels, bits, period_size, period_count, reserved; };
#define SND_RATE 8000

struct note { short hz, ms, amp; };          /* amp in 1/1000 of full scale; hz 0 = rest */
#define SND_END { 0, 0, 0 }
static const struct note snd_trigger[] = { { 392, 300, 160 }, SND_END };                     /* G4 */
static const struct note snd_ready[]   = { { 523, 160, 170 }, { 659, 160, 170 }, { 784, 380, 180 }, SND_END };
static const struct note snd_step[]    = { { 659, 90, 140 }, { 784, 160, 140 }, SND_END };   /* E5 G5 */
static const struct note snd_tick[]    = { { 1047, 35, 60 }, SND_END };
static const struct note snd_flashtick[] = { { 784, 40, 70 }, SND_END };                    /* while writing flash */
static const struct note snd_success[] = { { 523, 150, 180 }, { 659, 150, 180 }, { 784, 150, 190 },
                                           { 1047, 600, 200 }, SND_END };                    /* C E G C */
static const struct note snd_error[]   = { { 440, 260, 180 }, { 330, 420, 180 }, { 0, 220, 0 },
                                           { 440, 260, 180 }, { 330, 420, 180 }, SND_END };  /* A4 E4, twice */

static const struct { const char *name; const struct note *seq; } sounds[] = {
    { "trigger", snd_trigger }, { "ready", snd_ready }, { "step", snd_step }, { "tick", snd_tick }, { "flashtick", snd_flashtick },
    { "success", snd_success }, { "error", snd_error },
};

static int sound_on = 1;
static pid_t snd_pid = -1;

static int pcm_write_all(int fd, const int16_t *s, size_t n)
{
    return write_all(fd, s, n * sizeof *s);
}

/* Runs in the child. AKS_PCM=FILE (tests): raw samples appended to FILE, no ioctls. */
static int snd_play_seq(const struct note *seq)
{
    const char *test = getenv("AKS_PCM");
    int fd = test && *test ? open(test, O_WRONLY | O_CREAT | O_APPEND, 0644) : open("/dev/pcmC0D0p", O_WRONLY);
    int16_t buf[256];
    int32_t v;
    if (fd < 0) return 1;
    if (!(test && *test)) {
        struct pcm_pars p = { 0, SND_RATE, 1, 16, 512 * 2, 16, 0 };
        ioctl(fd, PCM_GET_SOURCES, &v);
        v = 4; ioctl(fd, PCM_SET_SOURCES, &v);
        v = 1; ioctl(fd, PCM_SET_SPEAKER, &v);
        if (ioctl(fd, PCM_PREPARE, &p) < 0 || ioctl(fd, PCM_RESUME, 0) < 0) { close(fd); return 1; }
        ioctl(fd, PCM_GET_RATE, &v); ioctl(fd, PCM_GET_GAIN, &v); ioctl(fd, PCM_GET_SOURCES, &v);
        v = 3; ioctl(fd, PCM_SET_GAIN, &v);
        memset(buf, 0, sizeof buf);
        for (int i = 0; i < SND_RATE / 5; i += 256) pcm_write_all(fd, buf, 256);   /* 200 ms lead */
    }
    double ph = 0;
    for (const struct note *n = seq; n->ms; n++) {
        int len = n->ms * SND_RATE / 1000, att = SND_RATE / 125;   /* 8 ms attack */
        for (int i = 0; i < len; i += 256) {
            int k = len - i < 256 ? len - i : 256;
            for (int j = 0; j < k; j++) {
                int t = i + j;
                double env = t < att ? (double)t / att : exp(-3.0 * (t - att) / len);   /* chime decay */
                if (len - t < att) env *= (double)(len - t) / att;                     /* no click */
                ph += 2 * M_PI * n->hz / SND_RATE;
                buf[j] = n->hz ? (int16_t)(32767.0 * n->amp / 1000 * env * sin(ph)) : 0;
            }
            pcm_write_all(fd, buf, k);
        }
    }
    if (!(test && *test)) {
        /* 1 s of silence: the driver buffers up to 16 x 64 ms, so the tones have
         * played out before the route is muted */
        memset(buf, 0, sizeof buf);
        for (int i = 0; i < SND_RATE; i += 256) pcm_write_all(fd, buf, 256);
        v = 0; ioctl(fd, PCM_SET_SOURCES, &v);
    }
    close(fd);
    return 0;
}

static const struct note *snd_find(const char *name)
{
    for (unsigned i = 0; i < sizeof sounds / sizeof sounds[0]; i++)
        if (!strcmp(sounds[i].name, name)) return sounds[i].seq;
    return NULL;
}

static void snd_reap(void)
{
    if (snd_pid > 0 && waitpid(snd_pid, NULL, WNOHANG) == snd_pid) snd_pid = -1;
}

/* wait_ms > 0: block until it has played (the success jingle before the reboot). */
static void sound(const char *name, int wait_ms)
{
    const struct note *seq = snd_find(name);
    snd_reap();
    if (!sound_on || !seq) return;
    if (snd_pid > 0) {
        if (strstr(name, "tick")) return;         /* never queue ticks */
        for (int i = 0; i < 40 && snd_pid > 0; i++) { sleep_ms(50); snd_reap(); }   /* let it finish */
        if (snd_pid > 0) { kill(snd_pid, SIGKILL); waitpid(snd_pid, NULL, 0); snd_pid = -1; }
    }
    pid_t pid = fork();
    if (pid == 0) _exit(snd_play_seq(seq));
    if (pid < 0) return;
    snd_pid = pid;
    if (wait_ms > 0) {
        for (int i = 0; i < wait_ms / 50 && snd_pid > 0; i++) { sleep_ms(50); snd_reap(); }
    }
}

static int sound_main(int argc, char **argv)   /* setupd sound NAME (the entry script) */
{
    const struct note *seq = argc == 3 ? snd_find(argv[2]) : NULL;
    if (!seq) { fprintf(stderr, "usage: setupd sound trigger|ready|step|tick|flashtick|success|error\n"); return 2; }
    if (!strcmp(env("AKS_SOUND", "1"), "0")) return 0;
    return snd_play_seq(seq);
}

/* ------------------------------------------------------------ the step job */
/* One child at a time: sh setup.sh <arg>, stdout+stderr into a pipe. Lines
 * starting with '@' are commands for us; everything else is logged. Progress
 * output (\r-separated) is parsed for percentages and not logged. */

enum { PROG_NONE, PROG_MKSQ, PROG_FLASH };
enum { JOB_STEP, JOB_DETECT, JOB_RESTORE, JOB_REBOOT };
static struct { pid_t pid; int fd; int kind; int status_done, status;
                char line[1024]; int len; int prog; } job = { .pid = -1, .fd = -1 };

static void job_handle_done(int rc);

static int job_start(int kind, const char *arg)
{
    int p[2];
    char script[512];
    snprintf(script, sizeof script, "%s/setup.sh", AKS_DIR);
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        dup2(p[1], 1);
        dup2(p[1], 2);
        signal(SIGPIPE, SIG_DFL);
        execl(env("AKS_SH", "/bin/sh"), "sh", script, arg, (char *)NULL);   /* AKS_SH=/bin/busybox works too */
        _exit(127);
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    job.pid = pid; job.fd = p[0]; job.kind = kind; job.len = 0; job.prog = PROG_NONE;
    job.status_done = 0;
    return 0;
}

static struct step *job_step(void)
{
    return job.kind == JOB_STEP && cur_step < NSTEPS ? &steps[cur_step] : NULL;
}

static void set_pct(int pct)
{
    struct step *s = job_step();
    if (s && pct >= 0 && pct <= 100) s->pct = pct;
}

static void job_segment(char *seg, int newline)
{
    struct step *s = job_step();
    while (*seg == ' ') seg++;
    if (!*seg) return;
    if (newline && seg[0] == '@') {
        char *arg = strchr(seg, ' ');
        if (arg) *arg++ = 0; else arg = "";
        if (!strcmp(seg, "@pct")) set_pct(atoi(arg));
        else if (!strcmp(seg, "@msg")) { if (s) snprintf(s->msg, sizeof s->msg, "%s", arg); logline("%s", arg); }
        else if (!strcmp(seg, "@error")) { snprintf(error_msg, sizeof error_msg, "%s", arg); logline("ERROR: %s", arg); }
        else if (!strcmp(seg, "@dirty")) app_dirty = atoi(arg);
        else if (!strcmp(seg, "@progress"))
            job.prog = !strcmp(arg, "mksquashfs") ? PROG_MKSQ : !strcmp(arg, "flash") ? PROG_FLASH : PROG_NONE;
        else if (!strcmp(seg, "@info")) {
            char *eq = strchr(arg, '=');
            if (eq) { *eq = 0; info_set(arg, eq + 1); }
        }
        return;
    }
    if (job.prog == PROG_MKSQ) {                    /* mksquashfs -percentage: bare numbers */
        char *e;
        long v = strtol(seg, &e, 10);
        if (e != seg && *e == 0) { set_pct((int)v); return; }
    } else if (job.prog == PROG_FLASH) {            /* flash_tool: "Erasing: [==>  ]  42% (..)" */
        char *pc = strchr(seg, '%');
        int erasing = !strncmp(seg, "Erasing:", 8), writing = !strncmp(seg, "Writing:", 8);
        if (pc && (erasing || writing)) {
            char *d = pc;
            while (d > seg && isdigit((unsigned char)d[-1])) d--;
            int v = atoi(d);
            set_pct(erasing ? v / 10 : 10 + v * 90 / 100);   /* erase ~10% of the time */
            if (s) snprintf(s->msg, sizeof s->msg, "%s %d%%", erasing ? "Erasing" : "Writing", v);
            if (!newline) return;
        }
    }
    if (newline) logline("%s", seg);
}

static void job_read(void)
{
    char tmp[512];
    for (;;) {
        ssize_t n = read(job.fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return;                          /* EAGAIN */
        if (n == 0) {
            if (job.len) { job.line[job.len] = 0; job_segment(job.line, 1); job.len = 0; }
            close(job.fd); job.fd = -1;
            return;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = tmp[i];
            if (c == '\n' || c == '\r' || job.len == (int)sizeof job.line - 1) {
                job.line[job.len] = 0;
                job_segment(job.line, c != '\r');
                job.len = 0;
                if (c == '\n' || c == '\r') continue;
            }
            job.line[job.len++] = c;
        }
    }
}

static void job_poll_exit(void)
{
    if (job.pid < 0) return;
    if (!job.status_done) {
        int st;
        pid_t r = waitpid(job.pid, &st, WNOHANG);
        if (r == job.pid) { job.status_done = 1; job.status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }
    }
    if (job.status_done && job.fd < 0) {           /* exited and all output read */
        job.pid = -1;
        job_handle_done(job.status);
    }
}

/* ------------------------------------------------------- settings (in C) */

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
    /* read back */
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

/* MD5-crypt with busybox mkpasswd, password over a pipe (never argv/env). */
static int make_hash(const char *pw, char *out, size_t outsz)
{
    int in[2], o[2];
    if (pipe2(in, O_CLOEXEC) < 0) return -1;
    if (pipe2(o, O_CLOEXEC) < 0) { close(in[0]); close(in[1]); return -1; }
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(in[0], 0); dup2(o[1], 1);
        execl("/bin/busybox", "mkpasswd", "-m", "md5", "-P", "0", (char *)NULL);
        _exit(127);
    }
    close(in[0]); close(o[1]);
    write_all(in[1], pw, strlen(pw));
    write_all(in[1], "\n", 1);
    close(in[1]);
    size_t got = 0;
    ssize_t r;
    while (got < outsz - 1 && (r = read(o[0], out + got, outsz - 1 - got)) != 0) {
        if (r < 0) { if (errno == EINTR) continue; break; }
        got += r;
    }
    close(o[0]);
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    out[got] = 0;
    out[strcspn(out, "\r\n")] = 0;
    if (!WIFEXITED(st) || WEXITSTATUS(st) || strncmp(out, "$1$", 3) || strchr(out, ':')) return -1;
    const char *chk = crypt(pw, out);              /* independent check of the hash */
    return chk && !strcmp(chk, out) ? 0 : -1;
}

static int do_settings(char *err, size_t errsz)
{
    char path[512];
    struct buf b = { 0 };

    if (dryrun && !strcmp(AKS_ETC, "/etc/config")) {
        logline("dry run: would write wpa_supplicant.conf, shadow, ak_setup.conf to /etc/config");
        return 0;
    }
    /* 1. wpa_supplicant.conf. SSID as hex: any bytes work, nothing to escape. The
     * passphrase is quoted; wpa_supplicant takes everything up to the LAST '"' on
     * the line, so '"', '\' and '#' inside it are fine (control chars are rejected
     * by the form check). */
    buf_printf(&b, "ctrl_interface=/var/run/wpa_supplicant\n# written by setupd\nnetwork={\n    ssid=");
    for (int i = 0; i < cfg.ssid_len; i++) buf_printf(&b, "%02x", (unsigned char)cfg.ssid[i]);
    buf_printf(&b, "\n    scan_ssid=1\n");
    if (cfg.psk[0]) {
        buf_printf(&b, "    key_mgmt=WPA-PSK\n    psk=\"");
        buf_add(&b, cfg.psk, strlen(cfg.psk));
        buf_printf(&b, "\"\n");
    } else
        buf_printf(&b, "    key_mgmt=NONE\n");
    buf_printf(&b, "}\n");
    snprintf(path, sizeof path, "%s/wpa_supplicant.conf", AKS_ETC);
    int rc = write_atomic(path, b.p, b.n, 0600);
    memset(b.p, 0, b.cap); free(b.p); b = (struct buf){ 0 };
    if (rc) { snprintf(err, errsz, "could not write %s: %s", path, strerror(errno)); return -1; }
    logline("wrote %s (ssid %d bytes, %s)", path, cfg.ssid_len, cfg.psk[0] ? "WPA-PSK" : "open");

    /* 2. shadow: replace root's hash, keep every other line and field */
    char hash[128];
    if (make_hash(cfg.rootpw, hash, sizeof hash)) { snprintf(err, errsz, "mkpasswd failed"); return -1; }
    snprintf(path, sizeof path, "%s/shadow", AKS_ETC);
    FILE *f = fopen(path, "r");
    int have_root = 0;
    if (f) {
        char line[512];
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
    rc = write_atomic(path, b.p, b.n, 0600);
    free(b.p); b = (struct buf){ 0 };
    if (rc) { snprintf(err, errsz, "could not write %s: %s", path, strerror(errno)); return -1; }
    logline("wrote %s (root password changed)", path);

    /* 2b. passwd: busybox login only reads shadow when root's passwd field is "x".
     * Some units have an inline hash there (this one had root:$1$...: = admin while
     * the factory CONFIG has root:x:), which would keep the old password working
     * and the new one ignored. Point root at shadow; keep everything else. */
    snprintf(path, sizeof path, "%s/passwd", AKS_ETC);
    f = fopen(path, "r");
    if (f) {
        char line[512];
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
            if (rc) { free(b.p); snprintf(err, errsz, "could not write %s: %s", path, strerror(errno)); return -1; }
            logline("wrote %s (root had an inline hash there; now uses shadow)", path);
        }
        free(b.p); b = (struct buf){ 0 };
    }

    /* 3. ak_setup.conf (read by our main.sh) */
    buf_printf(&b, "# written by setupd\ntelnet=%d\nftp=%d\n", cfg.telnet, cfg.ftp);
    if (cfg.hostname[0]) buf_printf(&b, "hostname=%s\n", cfg.hostname);   /* DHCP name, routers show it */
    if (cfg.rtsp_user[0]) buf_printf(&b, "rtsp_user=%s\nrtsp_ha1=%s\n", cfg.rtsp_user, cfg.rtsp_ha1);
    snprintf(path, sizeof path, "%s/ak_setup.conf", AKS_ETC);
    rc = write_atomic(path, b.p, b.n, 0644);
    free(b.p);
    if (rc) { snprintf(err, errsz, "could not write %s: %s", path, strerror(errno)); return -1; }
    logline("wrote %s (telnet=%d ftp=%d hostname=%s rtsp login=%s)", path, cfg.telnet, cfg.ftp,
            cfg.hostname[0] ? cfg.hostname : "default", cfg.rtsp_user[0] ? cfg.rtsp_user : "off");
    sync();
    return 0;
}

/* -------------------------------------------------------- the sequencer */

static void run_next(void);

static void fail_step(int i, const char *why)
{
    steps[i].state = ST_FAIL;
    if (why && !error_msg[0]) snprintf(error_msg, sizeof error_msg, "%s", why);
    if (!error_msg[0]) snprintf(error_msg, sizeof error_msg, "step \"%s\" failed", steps[i].id);
    phase = PH_FAILED;
    logline("step %s FAILED: %s", steps[i].id, error_msg);
    sound("error", 0);
}

static void run_next(void)
{
    while (cur_step < NSTEPS) {
        struct step *s = &steps[cur_step];
        if (s->state == ST_OK || s->state == ST_SKIP) { cur_step++; continue; }
        if (mode == MODE_BACKUP && cur_step > STEP_BACKUP) {
            for (int i = cur_step; i < NSTEPS; i++) steps[i].state = ST_SKIP;
            phase = PH_DONE;
            logline("backup finished; nothing else to do. Remove the card, or restart with the button.");
            sound("success", 0);
            return;
        }
        s->state = ST_RUNNING; s->pct = 0; s->msg[0] = 0;
        error_msg[0] = 0;
        logline("step %s: %s", s->id, s->title);
        if (cur_step == STEP_SETTINGS) {
            char err[300] = "";
            if (do_settings(err, sizeof err)) { fail_step(cur_step, err); return; }
            s->state = ST_OK; s->pct = 100;
            sound("step", 0);
            cur_step++;
            continue;
        }
        if (cur_step == STEP_FINISH) {
            phase = PH_REBOOTING;
            logline("all steps done; renaming the flag file and restarting");
            led_update();
            sound("success", 4000);         /* plays out before the reboot cuts it */
            if (!dryrun) {
                /* the card gets unmounted: continue the log in /tmp */
                char p[512];
                snprintf(p, sizeof p, "%s/setup.log", AKS_DIR);
                log_open(p);
            }
        }
        if (job_start(JOB_STEP, s->id)) { fail_step(cur_step, "cannot start setup.sh"); return; }
        return;
    }
    phase = PH_DONE;
}

static void job_handle_done(int rc)
{
    if (job.kind == JOB_DETECT) {
        phase = PH_IDLE;
        if (rc) { info_set("supported", "0"); if (!info_get("reason")[0]) info_set("reason", "detection failed"); }
        logline("unit check: supported=%s %s", info_get("supported"), info_get("reason"));
        return;
    }
    if (job.kind == JOB_RESTORE) {
        if (rc == 0) { phase = PH_RESTORED; app_dirty = 0; logline("stock APP restored and verified"); sound("success", 0); }
        else { phase = PH_FAILED; if (!error_msg[0]) snprintf(error_msg, sizeof error_msg, "restore failed (%d)", rc); logline("restore FAILED"); sound("error", 0); }
        return;
    }
    if (job.kind == JOB_REBOOT) {                  /* only returns in a dry run or on error */
        phase = rc ? PH_FAILED : PH_DONE;
        if (rc && !error_msg[0]) snprintf(error_msg, sizeof error_msg, "reboot failed");
        if (rc) sound("error", 0);
        return;
    }
    struct step *s = &steps[cur_step];
    if (rc) { char why[64]; snprintf(why, sizeof why, "step \"%s\" failed (exit %d)", s->id, rc); fail_step(cur_step, why); return; }
    s->state = ST_OK; s->pct = 100;
    logline("step %s ok", s->id);
    if (cur_step == STEP_FINISH) { phase = PH_DONE; return; }   /* dry run: finish returns */
    sound("step", 0);
    cur_step++;
    run_next();
}

/* ------------------------------------------------- /usr process sweep */
/* With the vendor daemons stubbed nothing should run from /usr, which is the
 * partition being overwritten. Anything that does is killed (and logged).
 * The vendor watchdog is left to the feeder's --takeover, which must kill it
 * itself to reopen /dev/watchdog in time. */

static void sweep(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    char p[64], exe[256];
    if (!d) return;
    while ((e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 1 || pid == getpid() || pid == getppid()) continue;
        snprintf(p, sizeof p, "/proc/%d/exe", pid);
        ssize_t n = readlink(p, exe, sizeof exe - 1);
        if (n <= 0) continue;
        exe[n] = 0;
        size_t ul = strlen(AKS_USR);
        if (strncmp(exe, AKS_USR, ul) || exe[ul] != '/' || !strcmp(exe + ul, "/bin/watchdog")) continue;
        if (kill(pid, SIGKILL) == 0) logline("stopped %s (pid %d): setup mode runs nothing from /usr", exe, pid);
    }
    closedir(d);
}

/* --------------------------------------------------------------- form */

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

static int has_ctrl(const char *s, int n)
{
    for (int i = 0; i < n; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 1;
    return 0;
}

/* Stream login (optional; user and password both empty = open stream). Clients take it
 * in the URL, rtsp://user:password@ip/, so characters that break a URL there are refused
 * rather than relying on every client's percent-decoding. Only HA1 is kept. */
static const char *parse_rtsp_login(const char *body)
{
    char user[64], pw[128], pw2[128];       /* larger than allowed: too long -> message */
    const char *err = NULL;
    int un = form_get(body, "rtsp_user", user, sizeof user);
    int pn = form_get(body, "rtsp_pw", pw, sizeof pw);
    int pn2 = form_get(body, "rtsp_pw2", pw2, sizeof pw2);
    if (un < 0) un = 0, user[0] = 0;
    if (pn < 0) pn = 0, pw[0] = 0;
    if (pn2 < 0) pn2 = 0, pw2[0] = 0;
    if (un == 0 && pn == 0) err = NULL;                            /* no login: open stream */
    else if (un == 0) err = "Stream password given without a stream user name";
    else if (un > 32) err = "Stream user name: at most 32 characters";
    else if (pn < 6 || pn > 64) err = "Stream password: 6 to 64 characters";
    else if (pn2 != pn || strcmp(pw, pw2)) err = "The two stream passwords differ";
    else {
        for (int i = 0; i < un && !err; i++)
            if (!isalnum((unsigned char)user[i]) && !strchr("-_.", user[i]))
                err = "Stream user name: only letters, digits and - _ .";
        for (int i = 0; i < pn && !err; i++)
            if ((unsigned char)pw[i] < 0x21 || (unsigned char)pw[i] > 0x7e || strchr(":@/?#%", pw[i]))
                err = "Stream password: printable characters, no spaces or : @ / ? # %";
    }
    if (!err && un > 0) {
        md5_ctx c;
        uint8_t d[16];
        md5_init(&c);
        md5_update(&c, user, un);
        md5_update(&c, ":" RTSP_REALM ":", sizeof(":" RTSP_REALM ":") - 1);
        md5_update(&c, pw, pn);
        md5_final(&c, d);
        md5_to_hex(d, cfg.rtsp_ha1);
        memset(&c, 0, sizeof c);
        snprintf(cfg.rtsp_user, sizeof cfg.rtsp_user, "%s", user);
    }
    memset(pw, 0, sizeof pw);
    memset(pw2, 0, sizeof pw2);
    return err;
}

static const char *parse_settings(const char *body)
{
    char pw2[65];
    int n;
    memset(&cfg, 0, sizeof cfg);
    n = form_get(body, "ssid", cfg.ssid, sizeof cfg.ssid);
    if (n < 1) return "WiFi name: 1 to 32 bytes";
    if (memchr(cfg.ssid, 0, n) || has_ctrl(cfg.ssid, n)) return "WiFi name contains control characters";
    cfg.ssid_len = n;
    n = form_get(body, "psk", cfg.psk, sizeof cfg.psk);
    if (n < 0) n = 0, cfg.psk[0] = 0;
    if (n && (n < 8 || n > 63)) return "WiFi password: 8 to 63 characters (or empty for an open network)";
    for (int i = 0; i < n; i++)
        if ((unsigned char)cfg.psk[i] < 0x20 || (unsigned char)cfg.psk[i] > 0x7e)
            return "WiFi password: only printable ASCII characters";
    n = form_get(body, "rootpw", cfg.rootpw, sizeof cfg.rootpw);
    if (n < 6) return "Camera password: 6 to 64 characters";
    if (has_ctrl(cfg.rootpw, n)) return "Camera password contains control characters";
    if (form_get(body, "rootpw2", pw2, sizeof pw2) != n || strcmp(pw2, cfg.rootpw)) return "The two camera passwords differ";
    memset(pw2, 0, sizeof pw2);
    char v[8];
    /* Device name: "IPC-" + the user's part. Letters, digits and '-' only (RFC 1123:
     * '_' is not allowed, and dnsmasq-type routers drop names with it), no '-' at
     * either end, 63 chars in all. Empty: main.sh's default (IPCamera). */
    char name[64];
    n = form_get(body, "hostname", name, sizeof name);
    if (n > 0) {
        if (n > 59) return "Device name: at most 59 characters after IPC-";
        for (int i = 0; i < n; i++)
            if (!isalnum((unsigned char)name[i]) && name[i] != '-')
                return "Device name: only letters, digits and - (no spaces or _)";
        if (name[0] == '-' || name[n - 1] == '-') return "Device name must not start or end with -";
        snprintf(cfg.hostname, sizeof cfg.hostname, "IPC-%s", name);
    }
    cfg.telnet = form_get(body, "telnet", v, sizeof v) > 0 && v[0] == '1';
    cfg.ftp = form_get(body, "ftp", v, sizeof v) > 0 && v[0] == '1';
    const char *e = parse_rtsp_login(body);
    if (e) return e;
    cfg.set = 1;
    return NULL;
}

/* --------------------------------------------------------------- status */

static int busy(void) { return job.pid >= 0 || phase == PH_RUNNING || phase == PH_RESTORING || phase == PH_REBOOTING || phase == PH_DETECTING; }

static void status_json(struct buf *b)
{
    int supported = !strcmp(info_get("supported"), "1");
    int idle_like = !busy() && (phase == PH_IDLE || phase == PH_FAILED || phase == PH_RESTORED);
    buf_printf(b, "{\"phase\":\"%s\",\"mode\":\"%s\",\"dryrun\":%d,\"busy\":%d,\"app_dirty\":%d,\"uptime\":%.0f,\"sound\":%d,\"error\":",
               ph_name[phase], mode == MODE_BACKUP ? "backup" : "install", dryrun, busy(), app_dirty, uptime(), sound_on);
    buf_json_str(b, error_msg);
    buf_printf(b, ",\"cur\":%d,\"steps\":[", cur_step);
    for (int i = 0; i < NSTEPS; i++) {
        buf_printf(b, "%s{\"id\":\"%s\",\"title\":", i ? "," : "", steps[i].id);
        buf_json_str(b, steps[i].title);
        buf_printf(b, ",\"state\":\"%s\",\"pct\":%d,\"msg\":", st_name[steps[i].state], steps[i].pct);
        buf_json_str(b, steps[i].msg);
        buf_add(b, "}", 1);
    }
    buf_add(b, "],\"info\":{", 10);
    for (int i = 0; i < ninfo; i++) {
        if (i) buf_add(b, ",", 1);
        buf_json_str(b, info_k[i]); buf_add(b, ":", 1); buf_json_str(b, info_v[i]);
    }
    buf_printf(b, "},\"settings\":{\"set\":%d,\"ssid\":", cfg.set);
    char ssid[33];
    snprintf(ssid, sizeof ssid, "%.*s", cfg.ssid_len, cfg.ssid);
    buf_json_str(b, ssid);
    buf_printf(b, ",\"hostname\":");
    buf_json_str(b, cfg.hostname);
    buf_printf(b, ",\"rtsp_user\":");
    buf_json_str(b, cfg.rtsp_user);
    buf_printf(b, ",\"telnet\":%d,\"ftp\":%d},", cfg.telnet, cfg.ftp);
    buf_printf(b, "\"can\":{\"install\":%d,\"backup\":%d,\"retry\":%d,\"restore\":%d,\"reboot\":%d},\"log\":[",
               idle_like && supported, idle_like, !busy() && phase == PH_FAILED && cfg.set && cur_step < NSTEPS,
               !busy() && !strcmp(info_get("backup_ok"), "1") && phase != PH_DONE,
               !busy() && !app_dirty && phase != PH_DONE);
    for (int i = 0; i < ring_n; i++) {
        int k = (ring_head - ring_n + i + LOG_LINES) % LOG_LINES;
        if (i) buf_add(b, ",", 1);
        buf_json_str(b, ring[k]);
    }
    buf_add(b, "]}", 2);
}

/* ---------------------------------------------------------------- actions */

static const char *act_install(const char *body, int backup_only)
{
    if (busy()) return "busy";
    if (!(phase == PH_IDLE || phase == PH_FAILED || phase == PH_RESTORED)) return "not now";
    if (!backup_only) {
        if (strcmp(info_get("supported"), "1")) return "this camera is not supported for installing (backup only)";
        const char *e = parse_settings(body);
        if (e) return e;
    }
    for (int i = 0; i < NSTEPS; i++) { steps[i].state = ST_PENDING; steps[i].pct = 0; steps[i].msg[0] = 0; }
    mode = backup_only ? MODE_BACKUP : MODE_INSTALL;
    cur_step = 0;
    error_msg[0] = 0;
    phase = PH_RUNNING;
    if (backup_only) logline("backup only requested");
    else logline("install requested: ssid %d bytes, telnet=%d ftp=%d rtsp login=%s%s", cfg.ssid_len,
                 cfg.telnet, cfg.ftp, cfg.rtsp_user[0] ? cfg.rtsp_user : "off", dryrun ? " (DRY RUN)" : "");
    run_next();
    return NULL;
}

static const char *act_retry(void)
{
    if (busy() || phase != PH_FAILED || !cfg.set || cur_step >= NSTEPS) return "nothing to retry";
    steps[cur_step].state = ST_PENDING;
    phase = PH_RUNNING;
    logline("retry from step %s", steps[cur_step].id);
    run_next();
    return NULL;
}

static const char *act_restore(void)
{
    if (busy()) return "busy";
    if (strcmp(info_get("backup_ok"), "1")) return "no verified backup on the card";
    error_msg[0] = 0;
    phase = PH_RESTORING;
    logline("restore of the stock APP requested");
    if (job_start(JOB_RESTORE, "restore")) { phase = PH_FAILED; return "cannot start setup.sh"; }
    return NULL;
}

static const char *act_reboot(void)
{
    if (busy()) return "busy";
    if (app_dirty) return "the APP partition is partly written: retry the flash or restore stock first";
    phase = PH_REBOOTING;
    logline("restart requested");
    if (!dryrun) { char p[512]; snprintf(p, sizeof p, "%s/setup.log", AKS_DIR); log_open(p); }
    if (job_start(JOB_REBOOT, "reboot")) { phase = PH_FAILED; return "cannot start setup.sh"; }
    return NULL;
}

/* ------------------------------------------------------------------ HTTP */

#define MAXC 8
struct conn { int fd; char in[8192]; int inlen; struct buf out; size_t off; double t0; };
static struct conn conns[MAXC];

static void respond(struct conn *c, const char *status, const char *ctype, const char *extra,
                    const char *body, size_t blen)
{
    buf_printf(&c->out, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
               "Cache-Control: no-store\r\nConnection: close\r\n%s\r\n",
               status, ctype, blen, extra ? extra : "");
    buf_add(&c->out, body, blen);
}

static void redirect(struct conn *c)
{
    char loc[128];
    snprintf(loc, sizeof loc, "Location: http://%s/\r\n", AKS_IP);
    respond(c, "302 Found", "text/html", loc, "", 0);
}

static void respond_result(struct conn *c, const char *err)
{
    struct buf b = { 0 };
    if (err) { buf_add(&b, "{\"ok\":0,\"error\":", 16); buf_json_str(&b, err); buf_add(&b, "}", 1); }
    else buf_add(&b, "{\"ok\":1}", 8);
    respond(c, err ? "409 Conflict" : "200 OK", "application/json", NULL, b.p, b.n);
    free(b.p);
}

static void http_handle(struct conn *c, char *req, char *body)
{
    char method[8] = "", path[256] = "", host[128] = "";
    sscanf(req, "%7s %255s", method, path);
    char *h = strcasestr(req, "\r\nHost:");
    if (h) { h += 7; while (*h == ' ') h++; sscanf(h, "%127[^\r\n: ]", host); }
    char *q = strchr(path, '?');
    if (q) *q = 0;
    int ours = !host[0] || !strcmp(host, AKS_IP);
    if (ours) last_http = uptime();

    if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        if (!ours) { redirect(c); return; }       /* captive portal: someone else's site */
        respond(c, "200 OK", "text/html; charset=utf-8", NULL, (const char *)page_html, page_html_len);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
        struct buf b = { 0 };
        status_json(&b);
        respond(c, "200 OK", "application/json", NULL, b.p, b.n);
        free(b.p);
    } else if (!strcmp(method, "POST") && !strncmp(path, "/api/", 5)) {
        const char *a = path + 5, *err;
        if (!strcmp(a, "install")) err = act_install(body, 0);
        else if (!strcmp(a, "backup")) err = act_install(body, 1);
        else if (!strcmp(a, "retry")) err = act_retry();
        else if (!strcmp(a, "restore")) err = act_restore();
        else if (!strcmp(a, "reboot")) err = act_reboot();
        else if (!strcmp(a, "sound")) {
            char v[4];
            sound_on = !(form_get(body, "on", v, sizeof v) > 0 && v[0] == '0');
            logline("sounds %s", sound_on ? "on" : "off");
            if (sound_on) sound("step", 0);
            err = NULL;
        }
        else err = "unknown action";
        respond_result(c, err);
    } else
        redirect(c);    /* /generate_204, /hotspot-detect.html, /ncsi.txt, ...: open the portal */
}

static void conn_close(struct conn *c)
{
    if (c->fd >= 0) close(c->fd);
    free(c->out.p);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

static void conn_read(struct conn *c)
{
    ssize_t n = read(c->fd, c->in + c->inlen, sizeof c->in - 1 - c->inlen);
    if (n <= 0) { if (n < 0 && (errno == EAGAIN || errno == EINTR)) return; conn_close(c); return; }
    c->inlen += n;
    c->in[c->inlen] = 0;
    char *end = strstr(c->in, "\r\n\r\n");
    if (!end) { if (c->inlen >= (int)sizeof c->in - 1) conn_close(c); return; }
    *end = 0;
    char *body = end + 4;
    long clen = 0;
    char *cl = strcasestr(c->in, "\r\nContent-Length:");
    if (cl) clen = strtol(cl + 17, NULL, 10);
    if (clen < 0 || clen > 4096) { conn_close(c); return; }
    if (c->in + c->inlen - body < clen) { *end = '\r'; return; }   /* wait for the rest */
    body[clen] = 0;
    http_handle(c, c->in, body);
    memset(c->in, 0, sizeof c->in);               /* the form had passwords in it */
    c->inlen = -1;                                /* request done, now writing */
}

static void conn_write(struct conn *c)
{
    ssize_t n = write(c->fd, c->out.p + c->off, c->out.n - c->off);
    if (n < 0) { if (errno != EAGAIN && errno != EINTR) conn_close(c); return; }
    c->off += n;
    if (c->off >= c->out.n) conn_close(c);
}

/* ------------------------------------------------------------------- DNS */
/* Every A query gets our address (TTL 10 s); other types get an empty NOERROR. */

static void dns_handle(int s, struct in_addr ip)
{
    unsigned char q[512], r[512];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(s, q, sizeof q, 0, (struct sockaddr *)&from, &fl);
    if (n < 12 || (q[2] & 0x80) || ((q[2] >> 3) & 0x0f) || q[4] || q[5] != 1) return;
    int i = 12;
    while (i < n && q[i]) { if (q[i] & 0xc0) return; i += q[i] + 1; }
    if (i + 5 > n) return;
    int qtype = q[i + 1] << 8 | q[i + 2];
    int qend = i + 5;
    memcpy(r, q, qend);
    r[2] = 0x84 | (q[2] & 0x01);    /* response, authoritative, RD copied */
    r[3] = 0x80;                    /* RA, NOERROR */
    int an = qtype == 1 || qtype == 255;
    r[6] = 0; r[7] = an; r[8] = r[9] = r[10] = r[11] = 0;
    int len = qend;
    if (an) {
        static const unsigned char rr[] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 10, 0, 4 };
        memcpy(r + len, rr, sizeof rr); len += sizeof rr;
        memcpy(r + len, &ip.s_addr, 4); len += 4;
    }
    sendto(s, r, len, 0, (struct sockaddr *)&from, fl);
}

/* ---------------------------------------------------------------- server */

static int listen_on(int type, int port)
{
    int s = socket(AF_INET, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = INADDR_ANY };
    if (s < 0) return -1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || (type == SOCK_STREAM && listen(s, 8) < 0)) {
        close(s); return -1;
    }
    return s;
}

static int serve_main(void)
{
    int http_port = atoi(env("AKS_HTTP_PORT", "80")), dns_port = atoi(env("AKS_DNS_PORT", "53"));
    struct in_addr ip;
    char p[512];
    if (inet_pton(AF_INET, AKS_IP, &ip) != 1) { fprintf(stderr, "bad AKS_IP\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    if (chdir("/") < 0) {}
    log_open(env("AKS_LOG", (snprintf(p, sizeof p, "%s/ak_setup/setup.log", AKS_SD), p)));
    if (log_fd < 0) { snprintf(p, sizeof p, "%s/setup.log", AKS_DIR); log_open(p); }
    int hs = listen_on(SOCK_STREAM, http_port);
    int ds = listen_on(SOCK_DGRAM, dns_port);
    logline("setupd started: http :%d %s, dns :%d %s, log %s%s", http_port, hs >= 0 ? "ok" : "FAILED",
            dns_port, ds >= 0 ? "ok" : "FAILED", log_path, dryrun ? ", DRY RUN" : "");
    if (hs < 0) { sound("error", 3000); return 1; }
    sound("ready", 0);                 /* AP (started just before us) + page are up */
    for (int i = 0; i < MAXC; i++) conns[i].fd = -1;
    if (job_start(JOB_DETECT, "detect")) { phase = PH_IDLE; info_set("supported", "0"); info_set("reason", "cannot run setup.sh"); }
    double t_start = uptime(), t_sweep = 0, t_tick = 0;

    for (;;) {
        struct pollfd pf[MAXC + 3];
        int np = 0, ci[MAXC];
        pf[np++] = (struct pollfd){ hs, POLLIN, 0 };
        if (ds >= 0) pf[np++] = (struct pollfd){ ds, POLLIN, 0 };
        int jfd = -1;
        if (job.fd >= 0) { jfd = np; pf[np++] = (struct pollfd){ job.fd, POLLIN, 0 }; }
        int cbase = np;
        for (int i = 0; i < MAXC; i++) {
            if (conns[i].fd < 0) continue;
            ci[np - cbase] = i;
            pf[np++] = (struct pollfd){ conns[i].fd, conns[i].inlen >= 0 ? POLLIN : POLLOUT, 0 };
        }
        int r = poll(pf, np, 500);
        if (r < 0 && errno != EINTR) { logline("poll: %s", strerror(errno)); sleep_ms(200); }
        if (r > 0) {
            if (pf[0].revents & POLLIN) {
                int fd = accept4(hs, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd >= 0) {
                    int k;
                    for (k = 0; k < MAXC && conns[k].fd >= 0; k++) {}
                    if (k == MAXC) close(fd);
                    else { memset(&conns[k], 0, sizeof conns[k]); conns[k].fd = fd; conns[k].t0 = uptime(); }
                }
            }
            if (ds >= 0 && (pf[1].revents & POLLIN)) dns_handle(ds, ip);
            if (jfd >= 0 && pf[jfd].revents) job_read();
            for (int k = cbase; k < np; k++) {
                struct conn *c = &conns[ci[k - cbase]];
                if (c->fd < 0 || !pf[k].revents) continue;
                if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) { conn_close(c); continue; }
                if (c->inlen >= 0) conn_read(c); else conn_write(c);
            }
        }
        job_poll_exit();
        double now = uptime();
        for (int i = 0; i < MAXC; i++)
            if (conns[i].fd >= 0 && now - conns[i].t0 > 15) conn_close(&conns[i]);
        if (sweep_on && now - t_sweep >= (now - t_start < 120 ? 2 : 30)) { sweep(); t_sweep = now; }
        snd_reap();
        /* busy ticks: every 5 s, faster (2 s, lower note) while APP is being written.
         * flash_tool verifies every 4 KB chunk and setup.sh the whole partition, so
         * speaker DMA during the write would show up as retries, not a bad flash. */
        if ((phase == PH_RUNNING || phase == PH_RESTORING) && now - t_tick >= (flash_writing() ? 2 : 5)) {
            sound(flash_writing() ? "flashtick" : "tick", 0);
            t_tick = now;
        }
        led_update();
    }
}

/* -------------------------------------------------------------- watchdog */

static int find_vendor_watchdog(int do_kill)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int found = 0;
    if (!d) return 0;
    while ((e = readdir(d))) {
        int pid = atoi(e->d_name);
        char p[64], a[64] = "";
        if (pid <= 1 || pid == getpid()) continue;
        snprintf(p, sizeof p, "/proc/%d/cmdline", pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, a, sizeof a - 1);
        close(fd);
        if (n <= 0) continue;
        a[n] = 0;
        if (strcmp(a, "/usr/bin/watchdog")) continue;
        found++;
        if (do_kill) kill(pid, SIGKILL);
    }
    closedir(d);
    return found;
}

static int wdt_main(int argc, char **argv)
{
    const char *pidfile = NULL;
    int takeover = 0, fd = -1;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--takeover")) takeover = 1;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) pidfile = argv[++i];
    }
    /* Only SIGKILL stops us: setup scripts and stray killalls must not. */
    int sigs[] = { SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2, SIGPIPE, SIGALRM };
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) signal(sigs[i], SIG_IGN);
    setpriority(PRIO_PROCESS, 0, -10);
    if (pidfile) { FILE *f = fopen(pidfile, "w"); if (f) { fprintf(f, "%d\n", getpid()); fclose(f); } }

    if (takeover) {
        /* The vendor daemon will open /dev/watchdog (single open). Opening it
         * first would make its open fail, with unknown results, so wait for it,
         * kill it, and reopen within milliseconds (open itself feeds). */
        int i;
        for (i = 0; i < 120 * 20 && !find_vendor_watchdog(0); i++) sleep_ms(50);
        if (i < 120 * 20) { sleep_ms(1000); find_vendor_watchdog(1); fprintf(stderr, "wdt: killed vendor watchdog\n"); }
        else fprintf(stderr, "wdt: no vendor watchdog after 120 s\n");
    }
    for (int i = 0; i < 250 && fd < 0; i++) {     /* up to 5 s */
        fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
        if (fd >= 0) break;
        if (errno == EBUSY && takeover) find_vendor_watchdog(1);
        if (errno != EBUSY && errno != EINTR) break;
        sleep_ms(20);
    }
    if (fd < 0) { fprintf(stderr, "wdt: cannot open /dev/watchdog: %s\n", strerror(errno)); return 1; }
    fprintf(stderr, "wdt: feeding /dev/watchdog every 1 s\n");
    for (;;) {
        if (ioctl(fd, WDIOC_KEEPALIVE, 0) < 0) write_all(fd, "1", 1);
        sleep_ms(1000);
    }
}

/* ------------------------------------------------------------------- pad */

static int pad_main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: setupd pad FILE SIZE\n"); return 2; }
    long long want = atoll(argv[3]);
    int fd = open(argv[2], O_WRONLY | O_APPEND | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { perror(argv[2]); return 1; }
    if (st.st_size > want) { fprintf(stderr, "%s is %lld bytes, more than %lld\n", argv[2], (long long)st.st_size, want); return 1; }
    char ff[65536];
    memset(ff, 0xff, sizeof ff);
    for (long long left = want - st.st_size; left > 0;) {
        size_t n = left < (long long)sizeof ff ? (size_t)left : sizeof ff;
        if (write_all(fd, ff, n) < 0) { perror("write"); return 1; }
        left -= n;
    }
    if (fsync(fd) < 0 || close(fd) < 0) { perror("close"); return 1; }
    return 0;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    const char *me = strrchr(argv[0], '/');
    me = me ? me + 1 : argv[0];
    if (!strcmp(me, "watchdog") || !strcmp(me, "cmdserver") || !strcmp(me, "msgserver") || !strcmp(me, "anyka_ipc"))
        return 0;                                  /* stub over a vendor daemon */
    if (argc > 1 && !strcmp(argv[1], "wdt")) return wdt_main(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "pad")) return pad_main(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "sound")) return sound_main(argc, argv);
    if (argc > 1 && strcmp(argv[1], "serve")) {
        fprintf(stderr, "usage: setupd [serve] | wdt [-p PIDFILE] [--takeover] | pad FILE SIZE | sound NAME\n");
        return 2;
    }
    AKS_DIR = env("AKS_DIR", "/tmp/ak_setup");
    AKS_SD = env("AKS_SD", "/tmp/sd");
    AKS_ETC = env("AKS_ETC", "/etc/config");
    AKS_IP = env("AKS_IP", "172.14.10.1");
    AKS_LED = env("AKS_LED", "/sys/class/leds/state_led");
    AKS_USR = env("AKS_USR", "/usr");
    dryrun = !strcmp(env("AKS_DRYRUN", "0"), "1");
    sound_on = strcmp(env("AKS_SOUND", "1"), "0") != 0;
    sweep_on = strcmp(env("AKS_SWEEP", "1"), "0") != 0;
    return serve_main();
}
