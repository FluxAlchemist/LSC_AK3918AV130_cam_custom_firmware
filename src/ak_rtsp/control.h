#pragma once

/* TCP tuning/debug control server (port 8091).
 *
 * Text protocol (newline-delimited), one client at a time:
 *   LIST                  -> one "name=value" line per known param, then "."
 *   GET <param>           -> "<param>=<value>" or "ERR ..."
 *   SET <param> <value>   -> "OK <param>=<value>" or "ERR ..."
 * Async log lines (tee'd from stdout) are pushed on the same connection
 * prefixed "LOG " whenever they occur, interleaved with command responses —
 * a client tells them apart by the "LOG " prefix, not by strict
 * request/response framing.
 *
 * See docs/serial_console_and_camera_tuning.md for the full
 * parameter list and the PC-side WinUI3 tuning tab that talks this protocol.
 *
 * The same commands (plus LOGTAIL <seq>: the last 200 log lines numbered
 * >= seq as "L <n> <text>", then ".") are served on the local Unix socket
 * CONTROL_LOCAL_SOCK to any number of clients, without pushed LOG lines.
 * VIDEO there turns the connection into a frame stream: from the newest
 * I-frame on, "F <seq> <len> <ts_ms> <idr>\n" + the Annex-B frame, for
 * each frame (at most 2 such readers; the web interface's live view). AV
 * adds the mic: "A <sample_pos> <bytes>\n" + 16-bit LE PCM, 8 kHz mono, per
 * period. TALK takes the speaker ("OK", or "ERR busy" while an RTSP
 * backchannel or another TALK has it), then plays "T <len>\n" + G.711
 * u-law chunks until the connection closes.
 * That is what the web UI (src/webd) uses, so it never takes :8091 from
 * the tuning app.
 *
 * Call control_start() as the very first thing in main() (before any other
 * printf-producing init) so the stdout tee captures the full boot log, not
 * just ae/night's own logging. control_stop() on shutdown. */

#define CONTROL_LOCAL_SOCK "/tmp/ak_rtsp.sock"

/* Saved tuning, on both sockets:
 *   SAVE   -> "OK saved <n>": every writable setting that differs from its
 *             default goes to TUNE_CONF (name=value lines); none = file removed
 *   RESET  -> "OK reset <n>": file removed, every setting back to default
 * LIST/GET also show tune.saved=<n> (read-only). SET alone never writes it. */
#define TUNE_CONF "/etc/config/ak_rtsp_tune.conf"

int  control_start(void);
void control_stop(void);

/* Records the current values as the defaults, then applies the file (path,
 * or TUNE_CONF if NULL). Call once everything SET can touch is running. */
void control_load_tuning(const char *path);
