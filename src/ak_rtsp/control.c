#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <netinet/in.h>

#include "ae.h"
#include "night.h"
#include "isp.h"
#include "control.h"
#include "audio.h"
#include "stream.h"
#include "rtsp.h"

#define CONTROL_PORT 8091

static volatile int    g_control_running;
static pthread_t       g_control_tid;
static pthread_t       g_log_tid;
static int             g_server_fd = -1;

/* Single-client model — this is a debug/tuning tool, not a multi-user
 * service. A new connection replaces any existing one. */
static pthread_mutex_t g_client_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_client_fd = -1;

static int             g_orig_stdout = -1; /* real stdout fd (serial console) */
static int             g_log_pipe_r  = -1;

/* The last LOG_RING_LINES log lines, for LOGTAIL on the local socket (the web
 * UI polls it). g_log_seq counts every line ever logged; line k lives in
 * slot k % LOG_RING_LINES while k > g_log_seq - LOG_RING_LINES. */
#define LOG_RING_LINES 200
#define LOG_RING_WIDTH 200
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_log_ring[LOG_RING_LINES][LOG_RING_WIDTH];
static unsigned        g_log_seq;

/* Commands from the TCP client and any number of local-socket clients run
 * one at a time. */
static pthread_mutex_t g_cmd_lock = PTHREAD_MUTEX_INITIALIZER;

/* isp.saturation/contrast/brightness/sharpness — the isp_set_*() functions
 * (isp.c) are one-way (GET-modify-SET against the hardware, no getter for
 * "what did we last ask for"), so the logical -50..50 value the user set is
 * tracked here, same ownership pattern as ae_tuning_t/night_tuning_t but
 * without a matching isp_tuning_t struct. 0 = neutral/unchanged from stock
 * default (matches isp_set_* treating the value as a delta off the
 * hardware/cached baseline captured at first call). */
static int g_isp_saturation = 0;
static int g_isp_contrast   = 0;
static int g_isp_brightness = 0;
static int g_isp_sharpness  = 0;

/* NR strength per profile: isp.c owns the values (it applies them on every
 * subfile load), these are just the names. */
typedef struct { const char *name; int night, kind; } nr_key_t;
static const nr_key_t k_nr_keys[] = {
    { "isp.nr3d_day",   0, ISP_NR_3D }, { "isp.nr1_day",   0, ISP_NR_1 },
    { "isp.nr3d_night", 1, ISP_NR_3D }, { "isp.nr1_night", 1, ISP_NR_1 },
    { "isp.nr3d_keep_day", 0, ISP_NR_KEEP }, { "isp.nr3d_keep_night", 1, ISP_NR_KEEP },
};
#define NR_KEYS (int)(sizeof(k_nr_keys) / sizeof(k_nr_keys[0]))

static const nr_key_t *nr_key(const char *name)
{
    for (int i = 0; i < NR_KEYS; i++)
        if (!strcmp(name, k_nr_keys[i].name)) return &k_nr_keys[i];
    return NULL;
}

/* Saved tuning (control_load_tuning): settings in the file, for LIST. */
static int g_tune_saved;

/* -------------------------------------------------------------------------
 * stdout tee — captures every printf in the whole binary (not just ae.c/
 * night.c) without touching a single existing call site. control_start()
 * redirects STDOUT_FILENO into a pipe; this thread reads it, writes the
 * exact same bytes back to the real stdout (serial console unaffected),
 * and additionally forwards complete lines to the connected control client
 * prefixed "LOG ".
 * ------------------------------------------------------------------------- */
static void *log_pump(void *arg)
{
    (void)arg;
    char   raw[512];
    char   line[1024];
    size_t line_len = 0;

    for (;;) {
        ssize_t n = read(g_log_pipe_r, raw, sizeof(raw));
        if (n <= 0) break;  /* pipe write end closed = process exiting */

        write(g_orig_stdout, raw, n);  /* unchanged passthrough to serial console */

        for (ssize_t i = 0; i < n; i++) {
            char c = raw[i];
            if (c == '\n') {
                line[line_len] = '\0';
                pthread_mutex_lock(&g_client_lock);
                if (g_client_fd >= 0)
                    dprintf(g_client_fd, "LOG %s\n", line);
                pthread_mutex_unlock(&g_client_lock);
                pthread_mutex_lock(&g_log_lock);
                snprintf(g_log_ring[g_log_seq % LOG_RING_LINES], LOG_RING_WIDTH, "%s", line);
                g_log_seq++;
                pthread_mutex_unlock(&g_log_lock);
                line_len = 0;
            } else if (line_len < sizeof(line) - 1) {
                line[line_len++] = c;
            }
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Command protocol
 * ------------------------------------------------------------------------- */
/* Locked against g_client_lock — log_pump() also writes to this fd from a
 * different thread (async LOG lines); without a shared lock the two could
 * interleave mid-line on the socket. */
/* fd REPLY_CAPTURE: the line goes to g_capture instead (saved tuning runs
 * do_get/do_set that way, under g_cmd_lock). */
#define REPLY_CAPTURE (-2)
static char g_capture[256];

static void reply(int fd, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fd == REPLY_CAPTURE) { memcpy(g_capture, buf, sizeof(buf)); return; }
    size_t len = strlen(buf);
    if (len < sizeof(buf) - 1) { buf[len] = '\n'; len++; }
    pthread_mutex_lock(&g_client_lock);
    write(fd, buf, len);
    pthread_mutex_unlock(&g_client_lock);
}

static const char *night_mode_name(night_override_t m)
{
    switch (m) {
    case NIGHT_MODE_FORCE_DAY:   return "day";
    case NIGHT_MODE_FORCE_NIGHT: return "night";
    default:                     return "auto";
    }
}

static int night_mode_parse(const char *s, night_override_t *out)
{
    if (!strcmp(s, "auto"))  { *out = NIGHT_MODE_AUTO;        return 0; }
    if (!strcmp(s, "day"))   { *out = NIGHT_MODE_FORCE_DAY;   return 0; }
    if (!strcmp(s, "night")) { *out = NIGHT_MODE_FORCE_NIGHT; return 0; }
    return -1;
}

static void do_list(int fd)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    reply(fd, "ae.stable_range=%d",       a.stable_range);
    reply(fd, "ae.hold_range=%d",         a.hold_range);
    reply(fd, "ae.speed=%d",              a.speed);
    reply(fd, "ae.exp_max=%d",            a.exp_max);
    reply(fd, "ae.enabled=%d",            a.enabled);
    reply(fd, "night.mode=%s",            night_mode_name(n.override));
    reply(fd, "night.state=%s",           night_is_night() ? "night" : "day");
    reply(fd, "night.trigger_hw_exp=%u",  n.trigger_hw_exp);
    reply(fd, "night.day_hw_exp=%u",      n.day_hw_exp);
    reply(fd, "night.confirm_samples=%d", n.confirm_samples);
    reply(fd, "night.lock_ms=%d",         n.lock_ms);
    reply(fd, "isp.saturation=%d",        g_isp_saturation);
    reply(fd, "isp.contrast=%d",          g_isp_contrast);
    reply(fd, "isp.brightness=%d",        g_isp_brightness);
    reply(fd, "isp.sharpness=%d",         g_isp_sharpness);
    for (int i = 0; i < NR_KEYS; i++)
        reply(fd, "%s=%d", k_nr_keys[i].name, isp_get_nr(k_nr_keys[i].night, k_nr_keys[i].kind));
    reply(fd, "audio.mic_gain=%d",        audio_get_mic_gain());
    {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        reply(fd, "talk.gain=%d",         tc.gain);
        reply(fd, "talk.src=%d",          tc.src);
        reply(fd, "talk.channels=%d",     tc.channels);
        reply(fd, "talk.periods=%d",      tc.periods);
        reply(fd, "talk.duplex=%d",       tc.duplex);
        reply(fd, "talk.active=%d (read-only)", audio_talk_active());
    }
    /* VENC QP is stock-matched ground truth but
     * not live-settable yet — no confirmed ioctl to update rc params on an
     * already-created encoder channel without a DEACTIVATE/CREATE_ENC
     * cycle. Reported for visibility only. */
    reply(fd, "venc.minqp=28 (read-only)");
    reply(fd, "venc.maxqp=43 (read-only)");
    reply(fd, "tune.saved=%d (read-only)", g_tune_saved);
    reply(fd, ".");
}

static void do_get(int fd, const char *param)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    if      (!strcmp(param, "ae.stable_range"))       reply(fd, "ae.stable_range=%d", a.stable_range);
    else if (!strcmp(param, "ae.hold_range"))         reply(fd, "ae.hold_range=%d", a.hold_range);
    else if (!strcmp(param, "ae.speed"))              reply(fd, "ae.speed=%d", a.speed);
    else if (!strcmp(param, "ae.exp_max"))            reply(fd, "ae.exp_max=%d", a.exp_max);
    else if (!strcmp(param, "ae.enabled"))            reply(fd, "ae.enabled=%d", a.enabled);
    else if (!strcmp(param, "night.mode"))            reply(fd, "night.mode=%s", night_mode_name(n.override));
    else if (!strcmp(param, "night.state"))           reply(fd, "night.state=%s", night_is_night() ? "night" : "day");
    else if (!strcmp(param, "night.trigger_hw_exp"))  reply(fd, "night.trigger_hw_exp=%u", n.trigger_hw_exp);
    else if (!strcmp(param, "night.day_hw_exp"))      reply(fd, "night.day_hw_exp=%u", n.day_hw_exp);
    else if (!strcmp(param, "night.confirm_samples")) reply(fd, "night.confirm_samples=%d", n.confirm_samples);
    else if (!strcmp(param, "night.lock_ms"))         reply(fd, "night.lock_ms=%d", n.lock_ms);
    else if (!strcmp(param, "isp.saturation"))        reply(fd, "isp.saturation=%d", g_isp_saturation);
    else if (!strcmp(param, "isp.contrast"))          reply(fd, "isp.contrast=%d", g_isp_contrast);
    else if (!strcmp(param, "isp.brightness"))        reply(fd, "isp.brightness=%d", g_isp_brightness);
    else if (!strcmp(param, "isp.sharpness"))         reply(fd, "isp.sharpness=%d", g_isp_sharpness);
    else if (nr_key(param))                           reply(fd, "%s=%d", param,
                                                            isp_get_nr(nr_key(param)->night, nr_key(param)->kind));
    else if (!strcmp(param, "audio.mic_gain"))        reply(fd, "audio.mic_gain=%d", audio_get_mic_gain());
    else if (!strncmp(param, "talk.", 5)) {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        if      (!strcmp(param, "talk.gain"))         reply(fd, "talk.gain=%d", tc.gain);
        else if (!strcmp(param, "talk.src"))          reply(fd, "talk.src=%d", tc.src);
        else if (!strcmp(param, "talk.channels"))     reply(fd, "talk.channels=%d", tc.channels);
        else if (!strcmp(param, "talk.periods"))      reply(fd, "talk.periods=%d", tc.periods);
        else if (!strcmp(param, "talk.duplex"))       reply(fd, "talk.duplex=%d", tc.duplex);
        else if (!strcmp(param, "talk.active"))       reply(fd, "talk.active=%d", audio_talk_active());
        else                                          reply(fd, "ERR unknown param %s", param);
    }
    else if (!strcmp(param, "venc.minqp"))            reply(fd, "venc.minqp=28 (read-only)");
    else if (!strcmp(param, "venc.maxqp"))            reply(fd, "venc.maxqp=43 (read-only)");
    else if (!strcmp(param, "tune.saved"))            reply(fd, "tune.saved=%d (read-only)", g_tune_saved);
    else                                              reply(fd, "ERR unknown param %s", param);
}

static void do_set(int fd, const char *param, const char *value)
{
    ae_tuning_t    a; ae_get_tuning(&a);
    night_tuning_t n; night_get_tuning(&n);

    if (!strcmp(param, "ae.stable_range")) {
        a.stable_range = atoi(value);
        ae_set_tuning(&a);
        reply(fd, "OK ae.stable_range=%d", a.stable_range);
    } else if (!strcmp(param, "ae.hold_range")) {
        a.hold_range = atoi(value);
        ae_set_tuning(&a);
        reply(fd, "OK ae.hold_range=%d", a.hold_range);
    } else if (!strcmp(param, "ae.speed")) {
        a.speed = atoi(value);
        ae_set_tuning(&a);
        reply(fd, "OK ae.speed=%d", a.speed);
    } else if (!strcmp(param, "ae.exp_max")) {
        a.exp_max = atoi(value);
        ae_set_tuning(&a);
        reply(fd, "OK ae.exp_max=%d", a.exp_max);
    } else if (!strcmp(param, "ae.enabled")) {
        a.enabled = atoi(value) ? 1 : 0;
        ae_set_tuning(&a);
        reply(fd, "OK ae.enabled=%d", a.enabled);
    } else if (!strcmp(param, "night.mode")) {
        night_override_t m;
        if (night_mode_parse(value, &m) != 0) {
            reply(fd, "ERR invalid night.mode value %s (want auto|day|night)", value);
            return;
        }
        n.override = m;
        night_set_tuning(&n);
        reply(fd, "OK night.mode=%s", night_mode_name(m));
    } else if (!strcmp(param, "night.trigger_hw_exp")) {
        n.trigger_hw_exp = (uint32_t)strtoul(value, NULL, 10);
        night_set_tuning(&n);
        reply(fd, "OK night.trigger_hw_exp=%u", n.trigger_hw_exp);
    } else if (!strcmp(param, "night.day_hw_exp")) {
        n.day_hw_exp = (uint32_t)strtoul(value, NULL, 10);
        night_set_tuning(&n);
        reply(fd, "OK night.day_hw_exp=%u", n.day_hw_exp);
    } else if (!strcmp(param, "night.confirm_samples")) {
        n.confirm_samples = atoi(value);
        night_set_tuning(&n);
        reply(fd, "OK night.confirm_samples=%d", n.confirm_samples);
    } else if (!strcmp(param, "night.lock_ms")) {
        n.lock_ms = atoi(value);
        night_set_tuning(&n);
        reply(fd, "OK night.lock_ms=%d", n.lock_ms);
    } else if (!strcmp(param, "isp.saturation")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.saturation range [-50,50]"); return; }
        if (isp_set_saturation(v) != 0) { reply(fd, "ERR isp_set_saturation failed"); return; }
        g_isp_saturation = v;
        reply(fd, "OK isp.saturation=%d", v);
    } else if (!strcmp(param, "isp.contrast")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.contrast range [-50,50]"); return; }
        if (isp_set_contrast(v) != 0) { reply(fd, "ERR isp_set_contrast failed"); return; }
        g_isp_contrast = v;
        reply(fd, "OK isp.contrast=%d", v);
    } else if (!strcmp(param, "isp.brightness")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.brightness range [-50,50]"); return; }
        if (isp_set_brightness(v) != 0) { reply(fd, "ERR isp_set_brightness failed"); return; }
        g_isp_brightness = v;
        reply(fd, "OK isp.brightness=%d", v);
    } else if (!strcmp(param, "isp.sharpness")) {
        int v = atoi(value);
        if (v < -50 || v > 50) { reply(fd, "ERR isp.sharpness range [-50,50]"); return; }
        if (isp_set_sharpness(v) != 0) { reply(fd, "ERR isp_set_sharpness failed"); return; }
        g_isp_sharpness = v;
        reply(fd, "OK isp.sharpness=%d", v);
    } else if (nr_key(param)) {
        const nr_key_t *k = nr_key(param);
        int v = atoi(value), lo, hi;
        isp_nr_range(k->kind, &lo, &hi);
        if (v < lo || v > hi) { reply(fd, "ERR %s range [%d,%d]", param, lo, hi); return; }
        if (isp_set_nr(k->night, k->kind, v) != 0) { reply(fd, "ERR %s: NR re-send failed", param); return; }
        reply(fd, "OK %s=%d%s", param, v, night_is_night() != k->night
              ? (k->night ? " (applies at next night switch)" : " (applies at next day switch)") : "");
    } else if (!strcmp(param, "audio.mic_gain")) {
        int v = atoi(value);
        if (v < 0 || v > 7) { reply(fd, "ERR audio.mic_gain range [0,7]"); return; }
        if (audio_set_mic_gain(v) != 0) { reply(fd, "ERR set mic gain failed"); return; }
        reply(fd, "OK audio.mic_gain=%d", v);
    } else if (!strcmp(param, "talk.gain") || !strcmp(param, "talk.src") ||
               !strcmp(param, "talk.channels") || !strcmp(param, "talk.periods") ||
               !strcmp(param, "talk.duplex")) {
        talk_cfg_t tc; audio_talk_get_cfg(&tc);
        int v = atoi(value);
        if (!strcmp(param, "talk.gain")) {
            if (v < 0 || v > 7) { reply(fd, "ERR talk.gain range [0,7]"); return; }
            tc.gain = v;
        } else if (!strcmp(param, "talk.src")) {
            if (v < 0 || v > 7) { reply(fd, "ERR talk.src range [0,7] (4=DAC)"); return; }
            tc.src = v;
        } else if (!strcmp(param, "talk.channels")) {
            if (v != 1 && v != 2) { reply(fd, "ERR talk.channels must be 1 or 2"); return; }
            tc.channels = v;
        } else if (!strcmp(param, "talk.periods")) {
            if (v < 1 || v > 80) { reply(fd, "ERR talk.periods range [1,80]"); return; }
            tc.periods = v;
        } else {
            tc.duplex = v ? 1 : 0;
        }
        audio_talk_set_cfg(&tc);
        reply(fd, "OK %s=%d (%s)", param, v, !strcmp(param, "talk.gain")
              ? "applied now if talking" : "applied at next talk activation");
    } else if (!strcmp(param, "venc.minqp") || !strcmp(param, "venc.maxqp")) {
        reply(fd, "ERR %s is read-only in this version "
                  "(requires an encoder restart, not yet implemented)", param);
    } else {
        reply(fd, "ERR unknown param %s", param);
    }
}

/* -------------------------------------------------------------------------
 * Saved tuning: the defaults are what ak_rtsp starts with (compiled in, plus
 * the APP partition's ISP conf); the file (TUNE_CONF, in the config
 * partition) holds only the settings that differ from them, as name=value
 * lines. Applied at start through do_set(), so a bad or stale line gets the
 * usual range check and is skipped with a log line. Written only by SAVE,
 * never by SET: sliders don't wear the flash.
 * ------------------------------------------------------------------------- */
static const char *const k_tune_keys[] = {
    "ae.stable_range", "ae.hold_range", "ae.speed", "ae.exp_max", "ae.enabled",
    "night.mode", "night.trigger_hw_exp", "night.day_hw_exp", "night.confirm_samples",
    "night.lock_ms", "isp.saturation", "isp.contrast", "isp.brightness", "isp.sharpness",
    "isp.nr3d_day", "isp.nr1_day", "isp.nr3d_night", "isp.nr1_night",
    "isp.nr3d_keep_day", "isp.nr3d_keep_night", "audio.mic_gain", "talk.gain", "talk.src", "talk.channels", "talk.periods", "talk.duplex",
};
#define TUNE_N (sizeof(k_tune_keys) / sizeof(k_tune_keys[0]))
static char        g_tune_default[TUNE_N][32];
static const char *g_tune_path = TUNE_CONF;

static int tune_index(const char *name)
{
    for (size_t i = 0; i < TUNE_N; i++)
        if (!strcmp(name, k_tune_keys[i])) return (int)i;
    return -1;
}

/* Current value of a setting as do_get prints it. Caller holds g_cmd_lock. */
static void tune_value(int i, char *out, size_t n)
{
    g_capture[0] = 0;
    do_get(REPLY_CAPTURE, k_tune_keys[i]);
    const char *eq = strchr(g_capture, '=');
    snprintf(out, n, "%s", eq ? eq + 1 : "");
}

/* Sets one through do_set. 0 = OK, else the error is in g_capture. */
static int tune_apply(const char *name, const char *value)
{
    g_capture[0] = 0;
    do_set(REPLY_CAPTURE, name, value);
    return strncmp(g_capture, "OK", 2) ? -1 : 0;
}

static int write_file_atomic(const char *path, const char *data, size_t n)
{
    char tmp[256], dir[256];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int ok = write(fd, data, n) == (ssize_t)n && fsync(fd) == 0;
    close(fd);
    if (!ok || rename(tmp, path) < 0) { unlink(tmp); return -1; }
    snprintf(dir, sizeof(dir), "%s", path);
    char *sl = strrchr(dir, '/');
    if (sl) { *sl = 0; int d = open(*dir ? dir : "/", O_RDONLY); if (d >= 0) { fsync(d); close(d); } }
    return 0;
}

/* SAVE: every setting that differs from its default into the file (none:
 * the file goes). Caller holds g_cmd_lock. */
static void tune_save(int fd)
{
    char data[2048], v[32];
    int len = snprintf(data, sizeof(data), "# ak_rtsp tuning: settings that differ from the defaults (SAVE)\n");
    int n = 0;
    for (size_t i = 0; i < TUNE_N; i++) {
        tune_value((int)i, v, sizeof(v));
        if (!v[0] || !strcmp(v, g_tune_default[i])) continue;
        len += snprintf(data + len, sizeof(data) - len, "%s=%s\n", k_tune_keys[i], v);
        n++;
    }
    if (n == 0) {
        if (unlink(g_tune_path) < 0 && errno != ENOENT) { reply(fd, "ERR cannot remove %s: %s", g_tune_path, strerror(errno)); return; }
    } else if (write_file_atomic(g_tune_path, data, (size_t)len) < 0) {
        reply(fd, "ERR cannot write %s: %s", g_tune_path, strerror(errno));
        return;
    }
    sync();
    g_tune_saved = n;
    printf("[tune] saved %d setting(s) to %s\n", n, g_tune_path);
    reply(fd, "OK saved %d", n);
}

/* RESET: the file goes, every setting back to its default. Caller holds g_cmd_lock. */
static void tune_reset(int fd)
{
    if (unlink(g_tune_path) < 0 && errno != ENOENT) { reply(fd, "ERR cannot remove %s: %s", g_tune_path, strerror(errno)); return; }
    sync();
    g_tune_saved = 0;
    char v[32];
    int n = 0;
    for (size_t i = 0; i < TUNE_N; i++) {
        tune_value((int)i, v, sizeof(v));
        if (!strcmp(v, g_tune_default[i])) continue;
        if (tune_apply(k_tune_keys[i], g_tune_default[i]) == 0) n++;
        else printf("[tune] reset %s=%s failed: %s\n", k_tune_keys[i], g_tune_default[i], g_capture);
    }
    printf("[tune] reset: %d setting(s) back to default, %s removed\n", n, g_tune_path);
    reply(fd, "OK reset %d", n);
}

void control_load_tuning(const char *path)
{
    if (path) g_tune_path = path;
    pthread_mutex_lock(&g_cmd_lock);
    for (size_t i = 0; i < TUNE_N; i++) tune_value((int)i, g_tune_default[i], sizeof(g_tune_default[i]));
    FILE *f = fopen(g_tune_path, "r");
    if (f) {
        char line[128];
        int n = 0;
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            char *eq = strchr(line, '=');
            if (line[0] == '#' || !eq) continue;
            *eq = 0;
            if (tune_index(line) < 0) { printf("[tune] %s: unknown setting %s, skipped\n", g_tune_path, line); continue; }
            if (tune_apply(line, eq + 1) == 0) n++;
            else printf("[tune] %s: %s=%s skipped: %s\n", g_tune_path, line, eq + 1, g_capture);
        }
        fclose(f);
        g_tune_saved = n;
        printf("[tune] applied %d saved setting(s) from %s\n", n, g_tune_path);
    }
    pthread_mutex_unlock(&g_cmd_lock);
}

/* Blocking byte-at-a-time line reader — traffic on this protocol is tiny
 * (a human moving sliders), so simplicity wins over buffered-recv efficiency. */
static int read_line(int fd, char *buf, size_t cap)
{
    size_t i = 0;
    for (;;) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return -1;  /* EOF or error */
        if (c == '\r') continue;
        if (c == '\n') { buf[i] = '\0'; return (int)i; }
        if (i < cap - 1) buf[i++] = c;
    }
}

/* LOGTAIL <seq>: every ring line numbered >= seq (as many as are still in
 * the ring) as "L <n> <text>", then "." */
static void do_logtail(int fd, const char *arg)
{
    unsigned from = arg ? (unsigned)strtoul(arg, NULL, 10) : 0;
    char text[LOG_RING_WIDTH];
    for (;;) {
        pthread_mutex_lock(&g_log_lock);
        unsigned seq = g_log_seq, oldest = seq > LOG_RING_LINES ? seq - LOG_RING_LINES : 0;
        if (from < oldest) from = oldest;
        int have = from < seq;
        if (have) memcpy(text, g_log_ring[from % LOG_RING_LINES], sizeof(text));
        pthread_mutex_unlock(&g_log_lock);
        if (!have) break;
        reply(fd, "L %u %s", from, text);
        from++;
    }
    reply(fd, ".");
}

/* One command line. LOGTAIL only on the local socket: TCP clients already get
 * every line pushed as "LOG ...". */
static void run_command(int fd, char *line, int local)
{
    char *cmd = strtok(line, " ");
    if (!cmd) return;

    pthread_mutex_lock(&g_cmd_lock);
    if (!strcasecmp(cmd, "LIST")) {
        do_list(fd);
    } else if (!strcasecmp(cmd, "GET")) {
        char *param = strtok(NULL, " ");
        if (!param) reply(fd, "ERR GET requires a param name");
        else do_get(fd, param);
    } else if (!strcasecmp(cmd, "SET")) {
        char *param = strtok(NULL, " ");
        char *value = strtok(NULL, " ");
        if (!param || !value) reply(fd, "ERR SET requires param and value");
        else do_set(fd, param, value);
    } else if (!strcasecmp(cmd, "SAVE")) {
        tune_save(fd);
    } else if (!strcasecmp(cmd, "RESET")) {
        tune_reset(fd);
    } else if (local && !strcasecmp(cmd, "LOGTAIL")) {
        do_logtail(fd, strtok(NULL, " "));
    } else {
        reply(fd, "ERR unknown command %s", cmd);
    }
    pthread_mutex_unlock(&g_cmd_lock);
}

static void handle_control_client(int fd)
{
    char line[256];
    for (;;) {
        int n = read_line(fd, line, sizeof(line));
        if (n < 0) return;
        if (n == 0) continue;
        run_command(fd, line, 0);
    }
}

/* -------------------------------------------------------------------------
 * Local control socket (CONTROL_LOCAL_SOCK): same commands plus LOGTAIL, no
 * pushed LOG lines, any number of clients (one thread each). Only processes
 * on the camera can reach it, so it needs no login: the web UI (webd) is
 * the one that authenticates people.
 * ------------------------------------------------------------------------- */
/* VIDEO: from the newest I-frame in stream.c's ring on, every frame as
 * "F <seq> <len> <ts_ms> <idr>\n" + <len> bytes of Annex-B H.264, until the
 * reader goes away. A reader that falls behind skips to the newest I-frame
 * (the seq jumps). AV: the same, plus every mic period from now on as
 * "A <sample_pos> <bytes>\n" + 16-bit little-endian PCM (8 kHz mono);
 * sample_pos counts mic samples, so a jump means periods were skipped. At
 * most LOCAL_VIDEO_MAX readers of either kind at once; the web interface's
 * live view is the user. Runs outside g_cmd_lock: it never ends on its own. */
#define LOCAL_VIDEO_MAX 2
static pthread_mutex_t g_video_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_video_readers;

static int write_full(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = write(fd, c, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        c += w; n -= w;
    }
    return 0;
}

static void do_video(int fd, int with_audio)
{
    pthread_mutex_lock(&g_video_lock);
    int ok = g_video_readers < LOCAL_VIDEO_MAX;
    if (ok) g_video_readers++;
    pthread_mutex_unlock(&g_video_lock);
    if (!ok) { reply(fd, "ERR %d video readers already", LOCAL_VIDEO_MAX); return; }

    struct timeval tv = { 5, 0 };      /* a reader stuck for 5 s is gone */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    printf("[control] video reader started%s\n", with_audio ? " (with audio)" : "");
    uint32_t seq = stream_video_last_idr(STREAM_MAIN), aseq = stream_audio_next();
    uint8_t *buf = NULL;
    size_t cap = 0;
    stream_frame_t f;
    int16_t pcm[AUDIO_PERIOD_SAMPLES];
    for (;;) {
        int sent = 0;
        size_t n;
        uint64_t pos;
        int r;
        while (with_audio && (r = stream_audio_get(&aseq, pcm, AUDIO_PERIOD_SAMPLES, &n, &pos)) != 0) {
            if (r == 2) continue;
            char hdr[48];
            int hl = snprintf(hdr, sizeof(hdr), "A %llu %u\n", (unsigned long long)pos,
                              (unsigned)(n * sizeof(int16_t)));
            if (write_full(fd, hdr, hl) < 0 || write_full(fd, pcm, n * sizeof(int16_t)) < 0) goto out;
            sent = 1;
        }
        r = stream_video_get(STREAM_MAIN, &seq, &buf, &cap, &f);
        if (r == 2) continue;
        if (r == 1) {
            char hdr[80];
            int hl = snprintf(hdr, sizeof(hdr), "F %u %u %llu %d\n", f.seq, f.len,
                              (unsigned long long)f.ts_ms, f.idr);
            if (write_full(fd, hdr, hl) < 0 || write_full(fd, buf, f.len) < 0) break;
            sent = 1;
        }
        if (!sent) usleep(10000);
    }
out:
    free(buf);
    pthread_mutex_lock(&g_video_lock);
    g_video_readers--;
    pthread_mutex_unlock(&g_video_lock);
    printf("[control] video reader stopped\n");
}

/* TALK: the speaker for the web interface's Talk button. Answers "OK" (the
 * speaker is this connection's until it closes) or "ERR busy" (an RTSP
 * backchannel or another TALK has it: rtsp_talk_acquire, one talker at a
 * time). Then reads "T <len>\n" + <len> bytes of G.711 u-law, 8 kHz mono,
 * until the connection closes; audio.c stops the speaker after a second
 * without audio. */
#define TALK_MAX_CHUNK 8000
static void do_talk(int fd)
{
    char me = 0;                       /* its address: this connection as talker */
    if (rtsp_talk_acquire(&me) != 0) {
        printf("[talk] web talk refused: another client is talking\n");
        reply(fd, "ERR busy");
        return;
    }
    reply(fd, "OK");
    printf("[talk] web talk started\n");
    uint8_t *data = malloc(TALK_MAX_CHUNK);
    char line[64];
    size_t total = 0;
    const char *why = "closed";
    errno = 0;
    while (data && read_line(fd, line, sizeof(line)) >= 0) {
        unsigned len;
        if (sscanf(line, "T %u", &len) != 1 || len > TALK_MAX_CHUNK) { why = "bad chunk header"; break; }
        size_t got = 0;
        while (got < len) {
            ssize_t r = recv(fd, data + got, len - got, 0);
            if (r <= 0) { why = r ? strerror(errno) : "closed mid-chunk"; goto out; }
            got += (size_t)r;
        }
        audio_talk_push_g711(data, len, 0);
        total += len;
    }
    if (!strcmp(why, "closed") && errno) why = strerror(errno);
out:
    free(data);
    rtsp_talk_release(&me);
    printf("[talk] web talk stopped (%.1f s of audio, %s)\n", total / 8000.0, why);
}

static void *local_client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char line[256];
    while (read_line(fd, line, sizeof(line)) >= 0) {
        if (!strcasecmp(line, "VIDEO")) { do_video(fd, 0); break; }
        if (!strcasecmp(line, "AV"))    { do_video(fd, 1); break; }
        if (!strcasecmp(line, "TALK"))  { do_talk(fd); break; }
        if (line[0]) run_command(fd, line, 1);
    }
    close(fd);
    return NULL;
}

static void *local_accept_loop(void *arg)
{
    (void)arg;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) { perror("[control] local socket"); return NULL; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", CONTROL_LOCAL_SOCK);
    unlink(CONTROL_LOCAL_SOCK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 4) < 0) {
        perror("[control] local bind/listen"); close(s); return NULL;
    }
    chmod(CONTROL_LOCAL_SOCK, 0600);
    printf("[control] local control socket %s\n", CONTROL_LOCAL_SOCK);

    while (g_control_running) {
        int fd = accept(s, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        /* a stuck client must not pin a thread forever */
        struct timeval tv = { 30, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 64 * 1024);
        if (pthread_create(&t, &at, local_client_thread, (void *)(intptr_t)fd) != 0) close(fd);
        pthread_attr_destroy(&at);
    }
    close(s);
    return NULL;
}

static void *control_accept_loop(void *arg)
{
    (void)arg;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("[control] socket"); return NULL; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(CONTROL_PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[control] bind"); close(server_fd); return NULL;
    }
    if (listen(server_fd, 1) < 0) {
        perror("[control] listen"); close(server_fd); return NULL;
    }

    g_server_fd = server_fd;
    printf("[control] tuning server listening on port %d\n", CONTROL_PORT);

    while (g_control_running) {
        struct sockaddr_in client_addr;
        socklen_t alen = sizeof(client_addr);
        int fd = accept(server_fd, (struct sockaddr *)&client_addr, &alen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break;  /* server_fd closed by control_stop() */
        }

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd >= 0) close(g_client_fd);  /* single-client: replace previous */
        g_client_fd = fd;
        pthread_mutex_unlock(&g_client_lock);

        printf("[control] tuning client connected\n");
        handle_control_client(fd);

        pthread_mutex_lock(&g_client_lock);
        if (g_client_fd == fd) { close(fd); g_client_fd = -1; }
        pthread_mutex_unlock(&g_client_lock);
        printf("[control] tuning client disconnected\n");
    }

    return NULL;
}

int control_start(void)
{
    /* Tee stdout BEFORE any other init runs, so the full boot log (ISP,
     * VI, VENC) reaches the tuning tab's debug view, not just ae/night's
     * own logging. */
    g_orig_stdout = dup(STDOUT_FILENO);
    int pipefd[2];
    if (pipe(pipefd) != 0) { perror("[control] pipe"); return -1; }
    if (dup2(pipefd[1], STDOUT_FILENO) < 0) { perror("[control] dup2"); return -1; }
    close(pipefd[1]);
    g_log_pipe_r = pipefd[0];
    setvbuf(stdout, NULL, _IOLBF, 0);  /* line-buffered so printf flushes promptly through the pipe */

    if (pthread_create(&g_log_tid, NULL, log_pump, NULL) != 0) {
        perror("[control] log_pump pthread_create");
        return -1;
    }

    g_control_running = 1;
    if (pthread_create(&g_control_tid, NULL, control_accept_loop, NULL) != 0) {
        perror("[control] pthread_create");
        g_control_running = 0;
        return -1;
    }
    pthread_t local_tid;
    if (pthread_create(&local_tid, NULL, local_accept_loop, NULL) == 0)
        pthread_detach(local_tid);
    else
        perror("[control] local pthread_create");   /* non-fatal: :8091 still works */
    return 0;
}

void control_stop(void)
{
    g_control_running = 0;
    if (g_server_fd >= 0) {
        shutdown(g_server_fd, SHUT_RDWR);
        close(g_server_fd);
        g_server_fd = -1;
    }
    pthread_mutex_lock(&g_client_lock);
    if (g_client_fd >= 0) {
        /* shutdown() before close() — the accept thread may be blocked in
         * recv() inside handle_control_client(); shutdown() forces that
         * call to return cleanly instead of racing a bare close(). */
        shutdown(g_client_fd, SHUT_RDWR);
        close(g_client_fd);
        g_client_fd = -1;
    }
    pthread_mutex_unlock(&g_client_lock);
    pthread_join(g_control_tid, NULL);
    /* log_pump isn't joined — it blocks on read() of the tee'd stdout pipe
     * and only returns when that pipe closes at process exit, which is
     * always imminent by the time control_stop() runs. Acceptable for a
     * debug tool's shutdown path. */
}
