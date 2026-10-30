#pragma once
#include <stdbool.h>
#include <stddef.h>

/* RTSP Digest authentication (RFC 2617, MD5; the scheme go2rtc, ffmpeg,
 * VLC/live555, Synology and Home Assistant all implement). No Basic: it
 * would put the password on the wire in clear with every request.
 *
 * Credentials come from /etc/config/ak_setup.conf (written by the setup
 * page / an SD update):
 *   rtsp_user=<name>
 *   rtsp_ha1=<md5("<name>:" RTSP_AUTH_REALM ":<password>"), 32 hex>
 * so the password itself is never stored. No rtsp_user = no auth. */

#define RTSP_AUTH_CONF  "/etc/config/ak_setup.conf"
/* Part of every stored HA1: changing it invalidates all of them. */
#define RTSP_AUTH_REALM "IPCamera"

/* Reads the credentials from path. A rtsp_user without a valid rtsp_ha1
 * leaves auth ENABLED with nothing able to match (fails closed). */
void rtsp_auth_load(const char *path);
bool rtsp_auth_enabled(void);

/* Fresh per-connection nonce (32 hex chars), from /dev/urandom. */
void rtsp_auth_new_nonce(char out[33]);

typedef enum {
    RTSP_AUTH_OK,
    RTSP_AUTH_MISSING,   /* no (Digest) Authorization header: plain challenge */
    RTSP_AUTH_STALE,     /* right credentials, nonce from another connection */
    RTSP_AUTH_BAD,       /* wrong user/password, or malformed */
} rtsp_auth_result;

/* Checks one Authorization header value (hdr may be NULL = header absent)
 * against the loaded credentials and this connection's nonce. */
rtsp_auth_result rtsp_auth_check(const char *hdr, size_t hdr_len,
                                 const char *method, size_t method_len,
                                 const char *nonce);
