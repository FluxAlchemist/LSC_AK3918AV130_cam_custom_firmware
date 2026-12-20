#define _GNU_SOURCE   /* strcasestr */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stdbool.h>
#include <pthread.h>
#include <smolrtsp.h>
#include <smolrtsp/types/rtcp.h>
#include <interface99.h>
#include <datatype99.h>

#include "ak_rtsp.h"
#include "ak_ioctls.h"
#include "audio.h"
#include "rtsp.h"
#include "rtsp_auth.h"
#include "stream.h"
#include "ak_time.h"

/* -------------------------------------------------------------------------
 * Client connection context conforming to SmolRTSP_Controller interface
 * ------------------------------------------------------------------------- */
typedef struct {
    int socket_fd;
    struct sockaddr_storage addr;
    socklen_t addr_len;

    uint64_t session_id;
    bool is_playing;

    bool is_tcp;
    uint8_t rtp_channel;
    uint8_t rtcp_channel;

    int rtp_udp_fd;
    int rtcp_udp_fd;
    uint16_t client_rtp_port;
    uint16_t client_rtcp_port;

    SmolRTSP_RtpTransport *rtp_transport;
    SmolRTSP_NalTransport *nal_transport;

    /* Audio track (streamid=1). Plain RTP, no NAL wrapping — payload is raw
     * L16 samples. NULL until SETUP is called for the audio URI; audio
     * frames are only sent once this is non-NULL. Separate UDP fds from the
     * video track since each track gets its own client_port pair. */
    SmolRTSP_RtpTransport *audio_rtp_transport;
    int audio_rtp_udp_fd;
    int audio_rtcp_udp_fd;

    /* time(NULL) value of the next scheduled RTCP Sender Report — see
     * send_rtcp_reports() below. 0 means "not yet scheduled". */
    time_t next_rtcp_sr_sec;

    /* ONVIF audio backchannel (streamid=2, client -> camera speaker). Only
     * offered when the client sends "Require: www.onvif.org/ver20/backchannel"
     * with DESCRIBE (go2rtc does), so plain players (VLC, ffplay) see exactly
     * the same SDP as before. */
    bool backchannel_offered;
    int  bc_channel;   /* TCP interleaved RTP channel, -1 if none */
    int  bc_udp_fd;    /* UDP receive socket, -1 if none */

    /* Digest auth (rtsp_auth.c). The nonce lives as long as this TCP
     * connection (no nonce table needed); once a request has passed, the
     * connection is authorized for the rest of its life. */
    char nonce[33];
    bool authorized;
    int  auth_failures;

    /* This client's place in stream.c's rings (set at PLAY), its copy of the
     * current frame, and its own audio RTP timestamp origin. */
    uint32_t vseq, aseq;
    int      stream;       /* STREAM_MAIN, or STREAM_SUB for .../sub (see stream_for_uri) */
    uint8_t *vbuf;
    size_t   vcap;
    uint32_t audio_ts_base;
    bool     has_talk;     /* holds the speaker (see talk_owner) */
} Client;

/* One talkback session at a time: there is one speaker. Shared with the
 * local socket's TALK (control.c, the web interface). */
static pthread_mutex_t g_talk_lock = PTHREAD_MUTEX_INITIALIZER;
static const void *g_talk_owner;

int rtsp_talk_acquire(const void *who)
{
    pthread_mutex_lock(&g_talk_lock);
    int ok = !g_talk_owner || g_talk_owner == who;
    if (ok) g_talk_owner = who;
    pthread_mutex_unlock(&g_talk_lock);
    return ok ? 0 : -1;
}

void rtsp_talk_release(const void *who)
{
    pthread_mutex_lock(&g_talk_lock);
    if (g_talk_owner == who) g_talk_owner = NULL;
    pthread_mutex_unlock(&g_talk_lock);
}

declImpl(SmolRTSP_Controller, Client);

static void Client_drop(VSelf) {
    VSELF(Client);
    if (self->nal_transport) {
        VTABLE(SmolRTSP_NalTransport, SmolRTSP_Droppable).drop(self->nal_transport);
    } else if (self->rtp_transport) {
        VTABLE(SmolRTSP_RtpTransport, SmolRTSP_Droppable).drop(self->rtp_transport);
    }
    if (self->rtp_udp_fd >= 0) close(self->rtp_udp_fd);
    if (self->rtcp_udp_fd >= 0) close(self->rtcp_udp_fd);

    if (self->audio_rtp_transport)
        VTABLE(SmolRTSP_RtpTransport, SmolRTSP_Droppable).drop(self->audio_rtp_transport);
    if (self->audio_rtp_udp_fd >= 0) close(self->audio_rtp_udp_fd);
    if (self->audio_rtcp_udp_fd >= 0) close(self->audio_rtcp_udp_fd);
    if (self->bc_udp_fd >= 0) close(self->bc_udp_fd);
    free(self->vbuf);
    if (self->has_talk) rtsp_talk_release(self);
}

impl(SmolRTSP_Droppable, Client);

/* Generic per-track transport setup (used for both the video and audio
 * tracks — see setup_video_transport()/setup_audio_transport() below).
 * Creates the RtpTransport and its UDP fds (for UDP) but does NOT wrap it
 * in a NalTransport — that's video-specific and done by the caller. */
static int setup_rtp_transport(Client *self, SmolRTSP_Context *ctx, const SmolRTSP_Request *req,
                                uint8_t payload_ty, uint32_t clock_rate,
                                SmolRTSP_RtpTransport **out_transport,
                                int *out_rtp_fd, int *out_rtcp_fd) {
    CharSlice99 transport_val;
    if (!SmolRTSP_HeaderMap_find(&req->header_map, SMOLRTSP_HEADER_TRANSPORT, &transport_val)) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Transport not present");
        return -1;
    }

    SmolRTSP_TransportConfig config;
    if (smolrtsp_parse_transport(&config, transport_val) == -1) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Malformed Transport");
        return -1;
    }

    if (config.lower == SmolRTSP_LowerTransport_TCP) {
        ifLet(config.interleaved, SmolRTSP_ChannelPair_Some, interleaved) {
            self->is_tcp = true;
            self->rtp_channel = interleaved->rtp_channel;
            self->rtcp_channel = interleaved->rtcp_channel;

            printf("[ak_rtsp] Transport: TCP interleaved (RTP ch %d, RTCP ch %d)\n",
                   (int)interleaved->rtp_channel, (int)interleaved->rtcp_channel);

            SmolRTSP_Transport t = smolrtsp_transport_tcp(
                SmolRTSP_Context_get_writer(ctx), interleaved->rtp_channel, 0);

            *out_transport = SmolRTSP_RtpTransport_new(t, payload_ty, clock_rate);

            smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
                "RTP/AVP/TCP;unicast;interleaved=%d-%d",
                (int)interleaved->rtp_channel, (int)interleaved->rtcp_channel);
            return 0;
        }
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "interleaved not found");
        return -1;
    } else {
        ifLet(config.client_port, SmolRTSP_PortPair_Some, client_port) {
            self->is_tcp = false;
            self->client_rtp_port = client_port->rtp_port;
            self->client_rtcp_port = client_port->rtcp_port;

            char ip_str[64] = "unknown";
            if (self->addr.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&self->addr)->sin_addr,
                          ip_str, sizeof(ip_str));
            }
            printf("[ak_rtsp] Transport: UDP client %s RTP:%u RTCP:%u\n",
                   ip_str, client_port->rtp_port, client_port->rtcp_port);

            void *ip = smolrtsp_sockaddr_ip((struct sockaddr *)&self->addr);
            *out_rtp_fd = smolrtsp_dgram_socket(self->addr.ss_family, ip,
                                                 client_port->rtp_port);
            if (*out_rtp_fd < 0) {
                printf("[ak_rtsp] Failed to create UDP RTP socket\n");
                smolrtsp_respond_internal_error(ctx);
                return -1;
            }

            *out_rtcp_fd = smolrtsp_dgram_socket(self->addr.ss_family, ip,
                                                  client_port->rtcp_port);

            struct sockaddr_storage local_addr;
            socklen_t local_len = sizeof(local_addr);
            uint16_t local_rtp_port = 0, local_rtcp_port = 0;

            if (getsockname(*out_rtp_fd, (struct sockaddr *)&local_addr, &local_len) == 0)
                local_rtp_port = ntohs(((struct sockaddr_in *)&local_addr)->sin_port);
            if (*out_rtcp_fd >= 0 &&
                getsockname(*out_rtcp_fd, (struct sockaddr *)&local_addr, &local_len) == 0)
                local_rtcp_port = ntohs(((struct sockaddr_in *)&local_addr)->sin_port);

            printf("[ak_rtsp] Local UDP: RTP:%u RTCP:%u\n", local_rtp_port, local_rtcp_port);

            SmolRTSP_Transport t = smolrtsp_transport_udp(*out_rtp_fd);
            *out_transport = SmolRTSP_RtpTransport_new(t, payload_ty, clock_rate);

            smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
                "RTP/AVP/UDP;unicast;client_port=%u-%u;server_port=%u-%u",
                client_port->rtp_port, client_port->rtcp_port,
                local_rtp_port, local_rtcp_port);
            return 0;
        }
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "client_port not found");
        return -1;
    }
}

static int setup_video_transport(Client *self, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    if (setup_rtp_transport(self, ctx, req, 96, 90000,
                             &self->rtp_transport, &self->rtp_udp_fd, &self->rtcp_udp_fd) < 0)
        return -1;
    self->nal_transport = SmolRTSP_NalTransport_new(self->rtp_transport);
    return 0;
}

static int setup_audio_transport(Client *self, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    return setup_rtp_transport(self, ctx, req, 97, AUDIO_SAMPLE_RATE,
                                &self->audio_rtp_transport,
                                &self->audio_rtp_udp_fd, &self->audio_rtcp_udp_fd);
}

/* -------------------------------------------------------------------------
 * Audio backchannel (talkback) — ONVIF Streaming Spec §5.3, as used by
 * go2rtc (and through it Home Assistant / Frigate two-way audio). Based on
 * armSeb's hardware-tested patch in issue #2.
 * ------------------------------------------------------------------------- */
#define BACKCHANNEL_REQUIRE  "www.onvif.org/ver20/backchannel"

/* Substring search over an untrusted header value without copying it to the
 * stack (CharSlice99_alloca_c_str on a client-controlled length is the
 * unbounded-alloca pattern SmolRTSP upstream fixed in #58/#59). */
static bool slice_contains(CharSlice99 hay, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= hay.len; i++)
        if (memcmp(hay.ptr + i, needle, n) == 0) return true;
    return false;
}

/* The camera RECEIVES on this track, so unlike setup_rtp_transport() no
 * RtpTransport is created: TCP just records the interleaved channel the
 * client will send on; UDP opens a local socket and reports it as
 * server_port. Does not touch the video/audio transport fields. */
static int setup_backchannel_transport(Client *self, SmolRTSP_Context *ctx,
                                       const SmolRTSP_Request *req) {
    CharSlice99 transport_val;
    if (!SmolRTSP_HeaderMap_find(&req->header_map, SMOLRTSP_HEADER_TRANSPORT, &transport_val)) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Transport not present");
        return -1;
    }
    SmolRTSP_TransportConfig config;
    if (smolrtsp_parse_transport(&config, transport_val) == -1) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "Malformed Transport");
        return -1;
    }

    if (config.lower == SmolRTSP_LowerTransport_TCP) {
        ifLet(config.interleaved, SmolRTSP_ChannelPair_Some, interleaved) {
            self->bc_channel = interleaved->rtp_channel;
            printf("[talk] backchannel: TCP interleaved RTP ch %d\n", self->bc_channel);
            smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
                "RTP/AVP/TCP;unicast;interleaved=%d-%d",
                (int)interleaved->rtp_channel, (int)interleaved->rtcp_channel);
            return 0;
        }
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "interleaved not found");
        return -1;
    }

    ifLet(config.client_port, SmolRTSP_PortPair_Some, client_port) {
        if (self->bc_udp_fd >= 0) {               /* repeated SETUP: no leak */
            close(self->bc_udp_fd);
            self->bc_udp_fd = -1;
        }
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = INADDR_ANY;
        sa.sin_port        = 0;
        socklen_t sl = sizeof(sa);
        if (fd < 0 || bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
            getsockname(fd, (struct sockaddr *)&sa, &sl) < 0) {
            perror("[talk] backchannel UDP socket");
            if (fd >= 0) close(fd);
            smolrtsp_respond_internal_error(ctx);
            return -1;
        }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        self->bc_udp_fd = fd;
        uint16_t port = ntohs(sa.sin_port);
        printf("[talk] backchannel: UDP local port %u\n", port);
        smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT,
            "RTP/AVP/UDP;unicast;client_port=%u-%u;server_port=%u-%u",
            client_port->rtp_port, client_port->rtcp_port, port, port + 1);
        return 0;
    }
    smolrtsp_respond(ctx, SMOLRTSP_STATUS_BAD_REQUEST, "client_port not found");
    return -1;
}

/* Strips the RTP header (RFC 3550: CSRCs, extension, padding) and queues the
 * G.711 payload for the speaker. */
static void handle_backchannel_rtp(const uint8_t *pkt, size_t len) {
    if (len < 12 || (pkt[0] >> 6) != 2) return;
    size_t hdr = 12 + 4u * (pkt[0] & 0x0f);
    if (pkt[0] & 0x10) {                       /* header extension */
        if (len < hdr + 4) return;
        hdr += 4 + 4u * (((size_t)pkt[hdr + 2] << 8) | pkt[hdr + 3]);
    }
    if (len <= hdr) return;
    size_t payload_len = len - hdr;
    if (pkt[0] & 0x20) {                       /* padding */
        uint8_t pad = pkt[len - 1];
        if (pad >= payload_len) return;
        payload_len -= pad;
    }
    audio_talk_push_g711(pkt + hdr, payload_len, pkt[1] & 0x7f);
}

/* Which video stream a request URI asks for: the substream for a path that
 * starts with /sub or /stream2 (rtsp://<camera>/sub, and its SETUP URIs
 * .../sub/streamid=0), the main stream for anything else (the server stays
 * path-agnostic for it, as before). */
static int stream_for_uri(CharSlice99 uri) {
    char path[256];
    size_t n = uri.len < sizeof(path) - 1 ? uri.len : sizeof(path) - 1;
    memcpy(path, uri.ptr, n);
    path[n] = '\0';
    const char *p = strstr(path, "://");
    p = p ? strchr(p + 3, '/') : path;
    if (!p) return STREAM_MAIN;
    static const char *const sub[] = { "/sub", "/stream2" };
    for (size_t i = 0; i < sizeof(sub) / sizeof(sub[0]); i++) {
        size_t l = strlen(sub[i]);
        if (strncasecmp(p, sub[i], l) == 0 && (p[l] == '\0' || p[l] == '/' || p[l] == '?'))
            return STREAM_SUB;
    }
    return STREAM_MAIN;
}

static void base64(const uint8_t *in, size_t len, char *out) {
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        out[o++] = t[(v >> 18) & 63];
        out[o++] = t[(v >> 12) & 63];
        out[o++] = i + 1 < len ? t[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? t[v & 63] : '=';
    }
    out[o] = '\0';
}

/* The fmtp line's parameters beyond packetization-mode: profile-level-id and
 * sprop-parameter-sets from the encoder's own SPS and PPS. Without them a
 * client (go2rtc) has to start with a placeholder SPS until one arrives in the
 * stream, and players take the picture's shape from that placeholder. Right
 * after boot the encoder may not have made a keyframe yet: wait up to one GOP
 * (2 s) for it; if there still is none, leave them out as before. */
static void sdp_h264_params(int s, char *out, size_t cap) {
    uint8_t sps[STREAM_PARAM_MAX], pps[STREAM_PARAM_MAX];
    size_t sps_len = 0, pps_len = 0;
    out[0] = '\0';
    for (int waited = 0; !stream_video_params(s, sps, &sps_len, pps, &pps_len); waited += 50) {
        if (waited >= 2500 || !stream_video_available(s)) {
            printf("[ak_rtsp] no SPS/PPS yet: SDP without sprop-parameter-sets\n");
            return;
        }
        usleep(50000);
    }
    char sps64[STREAM_PARAM_MAX * 2], pps64[STREAM_PARAM_MAX * 2];
    base64(sps, sps_len, sps64);
    base64(pps, pps_len, pps64);
    if (sps_len >= 4)
        snprintf(out, cap, ";profile-level-id=%02X%02X%02X;sprop-parameter-sets=%s,%s",
                 sps[1], sps[2], sps[3], sps64, pps64);
    else
        snprintf(out, cap, ";sprop-parameter-sets=%s,%s", sps64, pps64);
}

static void Client_options(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    (void)self; (void)req;
    smolrtsp_header(ctx, SMOLRTSP_HEADER_PUBLIC, "DESCRIBE, SETUP, PLAY, TEARDOWN");
    smolrtsp_respond_ok(ctx);
}

static void Client_describe(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    char sdp_buf[1536];

    self->stream = stream_for_uri(req->start_line.uri);
    if (self->stream == STREAM_SUB && !stream_video_available(STREAM_SUB)) {
        smolrtsp_respond(ctx, SMOLRTSP_STATUS_NOT_FOUND, "No substream");
        return;
    }
    char h264[STREAM_PARAM_MAX * 6];
    sdp_h264_params(self->stream, h264, sizeof(h264));

    CharSlice99 require_val;
    self->backchannel_offered =
        SmolRTSP_HeaderMap_find(&req->header_map, CharSlice99_from_str("Require"), &require_val) &&
        slice_contains(require_val, BACKCHANNEL_REQUIRE);
    /* Audio track uses payload type 97 with L16 (linear PCM): anyka_ipc's own
     * capture stream is raw 8kHz/mono/16-bit, not G.711, so RFC 3551 L16
     * needs no fmtp at all. PT 97 (dynamic) matches the convention anyka_ipc's
     * own RTSP SDP builder uses for all of its audio codec options ("Session 3"
     * correction), even though it's not required for L16 specifically. */
    snprintf(sdp_buf, sizeof(sdp_buf),
        "v=0\r\n"
        "o=- %llu %llu IN IP4 0.0.0.0\r\n"
        "s=ak_rtsp\r\n"
        "t=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1%s\r\n"
        "a=control:streamid=0\r\n"
        "m=audio 0 RTP/AVP 97\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:97 L16/%d/%d\r\n"
        "a=control:streamid=1\r\n",
        (unsigned long long)ak_real_sec(), (unsigned long long)ak_real_sec(),
        h264, AUDIO_SAMPLE_RATE, AUDIO_CHANNELS);

    /* "sendonly" from the camera's SDP for the backchannel, as in the ONVIF
     * Streaming Specification examples. PCMA first: it's what go2rtc
     * transcodes WebRTC/HA talk audio to by default. */
    if (self->backchannel_offered) {
        size_t used = strlen(sdp_buf);
        snprintf(sdp_buf + used, sizeof(sdp_buf) - used,
            "m=audio 0 RTP/AVP 8 0\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=rtpmap:8 PCMA/8000\r\n"
            "a=rtpmap:0 PCMU/8000\r\n"
            "a=control:streamid=2\r\n"
            "a=sendonly\r\n");
        printf("[talk] backchannel offered in SDP\n");
    }

    smolrtsp_header(ctx, SMOLRTSP_HEADER_CONTENT_TYPE, "application/sdp");
    smolrtsp_body(ctx, CharSlice99_from_str(sdp_buf));
    smolrtsp_respond_ok(ctx);
}

static void Client_setup(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);

    /* Which track this SETUP is for is carried in the request URI, matching
     * the "a=control:streamid=N" values handed out in Client_describe above
     * (clients build the SETUP URI as <base>/<control-value>). */
    const char *uri = CharSlice99_alloca_c_str(req->start_line.uri);
    bool is_audio = strstr(uri, "streamid=1") != NULL;
    bool is_backchannel = strstr(uri, "streamid=2") != NULL;

    if (is_backchannel) {
        if (!self->backchannel_offered) {
            smolrtsp_respond(ctx, SMOLRTSP_STATUS_NOT_FOUND, "No backchannel");
            return;
        }
        if (rtsp_talk_acquire(self) == 0) self->has_talk = true;
        else {
            printf("[talk] backchannel refused: another client is talking\n");
            smolrtsp_respond(ctx, SMOLRTSP_STATUS_SERVICE_UNAVAILABLE, "Talkback in use");
            return;
        }
        if (setup_backchannel_transport(self, ctx, req) < 0) return;
    } else if (is_audio) {
        if (setup_audio_transport(self, ctx, req) < 0) return;
    } else {
        /* A client may SETUP without DESCRIBE: the URI says which stream too. */
        self->stream = stream_for_uri(req->start_line.uri);
        if (self->stream == STREAM_SUB && !stream_video_available(STREAM_SUB)) {
            smolrtsp_respond(ctx, SMOLRTSP_STATUS_NOT_FOUND, "No substream");
            return;
        }
        if (setup_video_transport(self, ctx, req) < 0) return;
    }

    /* Session ID must stay the same across both tracks' SETUP calls within
     * one session — only generate it once. */
    if (self->session_id == 0) self->session_id = (uint64_t)rand();
    smolrtsp_header(ctx, SMOLRTSP_HEADER_SESSION, "%llu", (unsigned long long)self->session_id);
    smolrtsp_respond_ok(ctx);
}

static void Client_play(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    (void)req;
    /* From the next frame the encoder delivers, like a fresh single-client
     * session used to start (the player waits for the next I-frame, <= 2 s);
     * starting at an older I-frame in the ring would add that much latency
     * for good. */
    if (!self->is_playing) {
        self->vseq = stream_video_next(self->stream);
        self->aseq = stream_audio_next();
    }
    self->is_playing = true;
    smolrtsp_header(ctx, SMOLRTSP_HEADER_RANGE, "npt=now-");
    smolrtsp_respond_ok(ctx);
}

static void Client_teardown(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    (void)req;
    self->is_playing = false;
    smolrtsp_respond_ok(ctx);
}

static void Client_unknown(VSelf, SmolRTSP_Context *ctx, const SmolRTSP_Request *req) {
    VSELF(Client);
    (void)self; (void)req;
    smolrtsp_respond(ctx, SMOLRTSP_STATUS_METHOD_NOT_ALLOWED, "Method Not Allowed");
}

/* Close the connection after this many wrong passwords, and wait this long
 * before answering each one, so guessing over the LAN is slow. The wait
 * blocks the whole server, which is serving nobody else anyway. */
#define AUTH_MAX_FAILURES   5
#define AUTH_FAIL_DELAY_SEC 1

static void client_ip(const Client *self, char *out, size_t cap) {
    snprintf(out, cap, "unknown");
    if (self->addr.ss_family == AF_INET)
        inet_ntop(AF_INET, &((const struct sockaddr_in *)&self->addr)->sin_addr, out, cap);
}

static SmolRTSP_ControlFlow Client_before(VSelf, SmolRTSP_Context *ctx,
                                           const SmolRTSP_Request *req) {
    VSELF(Client);
    printf("[ak_rtsp] %s %s CSeq=%u\n",
           CharSlice99_alloca_c_str(req->start_line.method),
           CharSlice99_alloca_c_str(req->start_line.uri),
           req->cseq);

    /* OPTIONS stays open: clients probe with it before authenticating. Every
     * other method (DESCRIBE, SETUP incl. the talkback backchannel, PLAY,
     * TEARDOWN, unknown ones) needs a passed Digest on this connection. */
    const SmolRTSP_Method method = req->start_line.method, options = SMOLRTSP_METHOD_OPTIONS;
    if (!rtsp_auth_enabled() || self->authorized || SmolRTSP_Method_eq(&method, &options))
        return SmolRTSP_ControlFlow_Continue;

    CharSlice99 auth_val;
    bool have = SmolRTSP_HeaderMap_find(&req->header_map, SMOLRTSP_HEADER_AUTHORIZATION, &auth_val);
    rtsp_auth_result r = rtsp_auth_check(have ? auth_val.ptr : NULL, have ? auth_val.len : 0,
                                         method.ptr, method.len, self->nonce);
    char ip[64];
    client_ip(self, ip, sizeof(ip));
    if (r == RTSP_AUTH_OK) {
        self->authorized = true;
        printf("[auth] %s authenticated\n", ip);
        return SmolRTSP_ControlFlow_Continue;
    }
    if (r == RTSP_AUTH_BAD) {
        self->auth_failures++;
        printf("[auth] %s: wrong credentials (%d/%d)\n", ip, self->auth_failures, AUTH_MAX_FAILURES);
        sleep(AUTH_FAIL_DELAY_SEC);
    }
    smolrtsp_header(ctx, SMOLRTSP_HEADER_WWW_AUTHENTICATE,
        "Digest realm=\"%s\", nonce=\"%s\", algorithm=MD5%s",
        RTSP_AUTH_REALM, self->nonce, r == RTSP_AUTH_STALE ? ", stale=TRUE" : "");
    smolrtsp_respond(ctx, SMOLRTSP_STATUS_UNAUTHORIZED, "Unauthorized");
    return SmolRTSP_ControlFlow_Break;
}

static void Client_after(VSelf, ssize_t ret, SmolRTSP_Context *ctx,
                          const SmolRTSP_Request *req) {
    VSELF(Client);
    (void)self; (void)ctx; (void)req;
    if (ret < 0) printf("[ak_rtsp] Failed to respond to client\n");
}

impl(SmolRTSP_Controller, Client);

/* -------------------------------------------------------------------------
 * H.264 frame packetization
 *
 * Walks Annex-B start codes, wraps each NALU in SmolRTSP_NalUnit, sets the
 * marker bit on the last VCL NALU of each access unit, and hands it to
 * SmolRTSP_NalTransport_send_packet for FU-A fragmentation if needed.
 * Timestamps: VENC gives milliseconds → multiply by 90 for 90 kHz RTP clock.
 * ------------------------------------------------------------------------- */
/* Returns -1 if any packet failed to send, 0 otherwise. */
static int send_frame_nalus(Client *client, uint8_t *data, size_t len,
                             uint32_t timestamp)
{
    int    ret = 0;
    size_t i = 0;
    while (i + 3 < len) {
        size_t start_code_len = 0;
        if (data[i] == 0x00 && data[i+1] == 0x00 &&
            data[i+2] == 0x00 && data[i+3] == 0x01)
            start_code_len = 4;
        else if (data[i] == 0x00 && data[i+1] == 0x00 && data[i+2] == 0x01)
            start_code_len = 3;

        if (start_code_len > 0) {
            size_t nalu_start = i + start_code_len;
            size_t next_nalu_start = len;
            size_t j = nalu_start;
            while (j + 2 < len) {
                if (data[j] == 0x00 && data[j+1] == 0x00 && data[j+2] == 0x01) {
                    next_nalu_start = (j > 0 && data[j-1] == 0x00) ? j - 1 : j;
                    break;
                }
                j++;
            }

            size_t nalu_len = next_nalu_start - nalu_start;
            if (nalu_len > 0) {
                uint8_t nalu_type = data[nalu_start] & 0x1F;
                SmolRTSP_H264NalHeader h264_hdr =
                    SmolRTSP_H264NalHeader_parse(data[nalu_start]);
                SmolRTSP_NalUnit nalu = {
                    .header  = SmolRTSP_NalHeader_H264(h264_hdr),
                    .payload = U8Slice99_new(data + nalu_start + 1, nalu_len - 1),
                };
                bool is_vcl = (nalu_type >= 1 && nalu_type <= 5);
                if (SmolRTSP_NalTransport_send_packet(
                        client->nal_transport,
                        SmolRTSP_RtpTimestamp_Raw(timestamp),
                        is_vcl, nalu) == -1) {
                    perror("send RTP/NAL");
                    ret = -1;
                }
            }
            i = next_nalu_start;
        } else {
            i++;
        }
    }
    return ret;
}

/* Sends every frame this client hasn't had yet. -1 = drop the client. */
static int send_video_frames(Client *client)
{
    stream_frame_t f;
    int r;
    while ((r = stream_video_get(client->stream, &client->vseq, &client->vbuf, &client->vcap, &f)) != 0) {
        if (r == 2) {
            printf("[ak_rtsp] client fell behind, skipping to the newest I-frame\n");
            continue;
        }
        int send_ret = send_frame_nalus(client, client->vbuf, f.len, (uint32_t)(f.ts_ms * 90));
        /* Over TCP a failed write means the send timed out (client stalled) or
         * the peer is gone — and a timed-out write may have been partial, which
         * desyncs the '$'-interleaved framing for the rest of the session.
         * Drop the client rather than keep feeding it a corrupted stream. Over
         * UDP a lost packet is just a lost packet; carry on. */
        if (send_ret < 0 && client->is_tcp) {
            fprintf(stderr, "[ak_rtsp] TCP send failed, dropping client\n");
            return -1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Audio: drain whatever periods audio.c's capture thread has ready and send
 * them as plain RTP (no NAL framing — this isn't H.264).
 *
 * Timestamp: a running sample counter (RFC 3551's intended scheme for a
 * fixed-rate PCM stream like L16), NOT wall-clock time. Originally used
 * SmolRTSP_RtpTimestamp_SysClockUs(clock_gettime(CLOCK_MONOTONIC)), which
 * hardware-confirmed broke badly: CLOCK_MONOTONIC is time-since-boot, while
 * the video track's timestamp (rtsp.c's send_video_frame, ms_ts*90) comes
 * from the VENC hardware encoder's own internal clock, which resets near
 * zero when the encoder channel initializes — a totally different epoch.
 * Whatever gap exists between "camera booted" and "ak_rtsp started the VENC
 * channel" (30-40s observed) showed up directly as a matching offset
 * between the two tracks' first timestamps, which broke VLC's initial A/V
 * sync badly (~34s stream-buffering stall, then large "buffer too late"
 * drops). A monotonically-incrementing sample count has no wall-clock
 * dependency at all and matches the actual data rate exactly, avoiding this
 * whole class of bug. Starts from a random 32-bit value per RFC 3550 §5.1
 * (receivers must not assume a stream's initial timestamp is 0). RFC 3551
 * L16 payload must be network (big-endian) byte order; our samples are
 * native (little-endian on ARM), so each sample is byte-swapped before
 * sending. */
/* Sends every mic period this client hasn't had yet. The timestamp is the
 * client's random origin plus the period's position in the running sample
 * count (stream.c), so a client that skipped ahead still has a timeline that
 * matches the samples. */
static void send_audio_frames(Client *client)
{
    if (!client->audio_rtp_transport) return;

    int16_t  pcm[AUDIO_PERIOD_SAMPLES];
    uint16_t net_pcm[AUDIO_PERIOD_SAMPLES];
    size_t   n_samples = 0;
    uint64_t pos = 0;
    int r;
    while ((r = stream_audio_get(&client->aseq, pcm, AUDIO_PERIOD_SAMPLES, &n_samples, &pos)) != 0) {
        if (r == 2) continue;
        for (size_t i = 0; i < n_samples; i++)
            net_pcm[i] = htons((uint16_t)pcm[i]);
        U8Slice99 payload = U8Slice99_new((uint8_t *)net_pcm, n_samples * sizeof(uint16_t));
        if (SmolRTSP_RtpTransport_send_packet(
                client->audio_rtp_transport,
                SmolRTSP_RtpTimestamp_Raw(client->audio_ts_base + (uint32_t)pos),
                true, U8Slice99_empty(), payload) == -1)
            perror("send RTP/audio");
    }
}

/* -------------------------------------------------------------------------
 * RTCP Sender Reports.
 *
 * Added to fix a VLC(/live555)-specific bug: without ANY RTCP SR at all
 * (this server previously opened RTCP sockets but never sent anything on
 * them), VLC's audio track eventually hit a hard "Timestamp conversion
 * failed" error and dropped audio permanently for the rest of the session
 * — video was unaffected. ffplay played the identical stream with no
 * dropout, confirming the wire data itself was correct and the receiver
 * just had no RTP-timestamp-to-wallclock mapping to fall back on once its
 * own internal clock model drifted.
 * An SR gives a receiver exactly that mapping (an (NTP time, RTP
 * timestamp) pair) so it can correct for drift indefinitely instead of
 * eventually giving up. UDP-transport only for now — TCP-interleaved RTCP
 * would need to write framed bytes over the RTSP TCP connection instead of
 * a separate socket; not implemented since this project only exercises UDP
 * transport in practice. */
#define RTCP_SR_INTERVAL_SEC 5

static void send_one_rtcp_sr(SmolRTSP_RtpTransport *transport, int rtcp_fd) {
    if (!transport || rtcp_fd < 0) return;

    uint32_t rt_sec = 0, rt_nsec = 0;
    ak_clock_get(CLOCK_REALTIME, &rt_sec, &rt_nsec);   /* see ak_time.h */
    /* Unix epoch (1970) -> NTP epoch (1900): RFC 3550 §4. */
    uint32_t ntp_sec  = rt_sec + 2208988800u;
    uint32_t ntp_frac = (uint32_t)(((uint64_t)rt_nsec << 32) / 1000000000ull);

    SmolRTSP_RtcpSr sr = {
        .padding     = false,
        .rc          = 0,
        .ssrc        = SmolRTSP_RtpTransport_ssrc(transport),
        .ntp_sec     = htonl(ntp_sec),
        .ntp_frac    = htonl(ntp_frac),
        .rtp_ts      = htonl(SmolRTSP_RtpTransport_last_rtp_ts(transport)),
        .pkt_count   = htonl(SmolRTSP_RtpTransport_pkt_count(transport)),
        .octet_count = htonl(SmolRTSP_RtpTransport_octet_count(transport)),
    };

    uint8_t buf[SMOLRTSP_RTCP_SR_SIZE_BASE];
    if (write(rtcp_fd, SmolRTSP_RtcpSr_serialize(sr, buf), sizeof(buf)) < 0)
        perror("send RTCP SR");
}

/* Sends an SR for every track that's been SETUP, at most once every
 * RTCP_SR_INTERVAL_SEC seconds. Called once per client-loop iteration —
 * cheap to call every time since it no-ops between intervals. */
static void send_rtcp_reports(Client *client) {
    time_t now = (time_t)ak_real_sec();
    if (now < client->next_rtcp_sr_sec) return;
    client->next_rtcp_sr_sec = now + RTCP_SR_INTERVAL_SEC;

    send_one_rtcp_sr(client->rtp_transport, client->rtcp_udp_fd);
    send_one_rtcp_sr(client->audio_rtp_transport, client->audio_rtcp_udp_fd);
}

/* -------------------------------------------------------------------------
 * Client connection loop
 *
 * Uses poll() with:
 *   timeout = 0   when is_playing (check for commands, then immediately send)
 *   timeout = 5000 ms when idle (block until a request arrives)
 *
 * The socket stays BLOCKING (it used to be O_NONBLOCK). SmolRTSP's TCP
 * transport issues one plain write() per interleaved RTP packet and has no
 * retry: on a non-blocking socket, a large I-frame (~134 KB) over WiFi
 * filled the send buffer, so packets were silently dropped (EAGAIN — the
 * client sees smearing/blocking until the next I-frame) or, worse, written
 * partially, which desyncs the '$' framing for the rest of the session.
 * Blocking writes with SO_SNDTIMEO give backpressure instead, and a client
 * that stalls for longer than the timeout is dropped (send_video_frame).
 * recv() is only ever called after poll() reports POLLIN, so blocking reads
 * never stall the loop. UDP clients are unaffected (separate sockets).
 * ------------------------------------------------------------------------- */
#define CLIENT_SEND_TIMEOUT_SEC 3
/* With auth on, a connection that hasn't authenticated by then is closed:
 * the client slots are few (RTSP_MAX_CLIENTS), so idle strangers must not
 * hold them. */
#define AUTH_IDLE_TIMEOUT_SEC   20

static uint32_t mono_sec(void) {
    uint32_t sec = 0, nsec = 0;
    ak_clock_get(CLOCK_MONOTONIC, &sec, &nsec);
    return sec;
}

void handle_client(int client_fd, struct sockaddr_storage *client_addr,
                   socklen_t addr_len)
{
    int flags = fcntl(client_fd, F_GETFL, 0);
    fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK);
    struct timeval snd_timeout = { CLIENT_SEND_TIMEOUT_SEC, 0 };
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &snd_timeout, sizeof(snd_timeout));

    Client client;
    memset(&client, 0, sizeof(client));
    client.socket_fd = client_fd;
    memcpy(&client.addr, client_addr, addr_len);
    client.addr_len = addr_len;
    client.rtp_udp_fd = -1;
    client.rtcp_udp_fd = -1;
    client.audio_rtp_udp_fd = -1;
    client.audio_rtcp_udp_fd = -1;
    client.bc_channel = -1;
    client.bc_udp_fd = -1;
    client.audio_ts_base = (uint32_t)rand();
    rtsp_auth_new_nonce(client.nonce);
    uint32_t connected_at = mono_sec();

    SmolRTSP_Controller controller = DYN(Client, SmolRTSP_Controller, &client);
    SmolRTSP_Writer writer = smolrtsp_fd_writer(&client_fd);

    char buf[4096];
    size_t buf_len = 0;

    printf("[ak_rtsp] Client connected\n");

    while (client_fd >= 0) {
        struct pollfd pfds[2];
        pfds[0].fd      = client_fd;
        pfds[0].events  = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd      = client.bc_udp_fd;     /* -1 is ignored by poll() */
        pfds[1].events  = POLLIN;
        pfds[1].revents = 0;
        /* Playing: wake every 10 ms for new frames from stream.c's rings
         * (one every 66 ms at 15 fps, a mic period every 32 ms). */
        int timeout = !client.is_playing ? 5000 : 10;
        if (rtsp_auth_enabled() && !client.authorized) {
            if (client.auth_failures >= AUTH_MAX_FAILURES) {
                printf("[auth] too many failures, closing\n");
                break;
            }
            if (mono_sec() - connected_at >= AUTH_IDLE_TIMEOUT_SEC) {
                printf("[auth] not authenticated within %d s, closing\n", AUTH_IDLE_TIMEOUT_SEC);
                break;
            }
            timeout = 1000;
        }
        int poll_ret = poll(pfds, 2, timeout);

        if (poll_ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (poll_ret > 0 && (pfds[1].revents & POLLIN)) {
            uint8_t pkt[2048];
            ssize_t m;
            while ((m = recv(client.bc_udp_fd, pkt, sizeof(pkt), 0)) > 0)
                handle_backchannel_rtp(pkt, (size_t)m);
        }

        if (poll_ret > 0 && (pfds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
            if (buf_len >= sizeof(buf) - 1) {
                printf("[ak_rtsp] Request buffer full (%zu bytes), discarding\n", buf_len);
                buf_len = 0;
            }
            ssize_t n = recv(client_fd, buf + buf_len, sizeof(buf) - buf_len - 1, 0);
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    perror("recv"); break;
                }
            } else if (n == 0) {
                printf("[ak_rtsp] Client disconnected\n");
                break;
            } else {
                buf_len += n;
                buf[buf_len] = '\0';

                /* RTSP-interleaved binary frames ('$' ch len16 data): the
                 * backchannel audio, plus the RTCP receiver reports every
                 * TCP client sends. Consume them before handing text to the
                 * RTSP parser, which used to choke on them and discard the
                 * whole buffer — including any real request queued behind
                 * them (a lost TEARDOWN/keep-alive). */
                while (buf_len >= 4 && buf[0] == '$') {
                    size_t flen = ((size_t)(uint8_t)buf[2] << 8) | (uint8_t)buf[3];
                    if (4 + flen > sizeof(buf) - 1) {      /* can never fit: resync */
                        printf("[ak_rtsp] oversized interleaved frame (%zu), discarding\n", flen);
                        buf_len = 0;
                        break;
                    }
                    if (buf_len < 4 + flen) break;            /* wait for the rest */
                    if ((int)(uint8_t)buf[1] == client.bc_channel)
                        handle_backchannel_rtp((const uint8_t *)buf + 4, flen);
                    memmove(buf, buf + 4 + flen, buf_len - 4 - flen);
                    buf_len -= 4 + flen;
                    buf[buf_len] = '\0';
                }

                if (buf_len > 0 && buf[0] != '$') {
                    SmolRTSP_Request req = SmolRTSP_Request_uninit();
                    CharSlice99 input = CharSlice99_new(buf, buf_len);
                    SmolRTSP_ParseResult res = SmolRTSP_Request_parse(&req, input);

                    bool should_consume = false;
                    size_t bytes_to_consume = 0;

                    match(res) {
                        of(SmolRTSP_ParseResult_Success, status) {
                            match(*status) {
                                of(SmolRTSP_ParseStatus_Complete, offset) {
                                    should_consume = true;
                                    bytes_to_consume = *offset;
                                }
                                otherwise {}
                            }
                        }
                        of(SmolRTSP_ParseResult_Failure, err) {
                            (void)err;
                            printf("[ak_rtsp] Request parse failed (%zu bytes buffered)\n",
                                   buf_len);
                            buf_len = 0;
                        }
                    }

                    if (should_consume) {
                        smolrtsp_dispatch(writer, controller, &req);
                        if (bytes_to_consume < buf_len) {
                            memmove(buf, buf + bytes_to_consume, buf_len - bytes_to_consume);
                            buf_len -= bytes_to_consume;
                        } else {
                            buf_len = 0;
                        }
                    }
                }
            }
        }

        if (client.is_playing) {
            /* no video track SETUP (e.g. backchannel-only talk): nothing to send */
            if (client.nal_transport && send_video_frames(&client) < 0) {
                printf("[ak_rtsp] Error sending frame, closing\n");
                break;
            }
            send_audio_frames(&client);
            send_rtcp_reports(&client); /* no-op for tracks not yet SETUP, or off-interval */
        }
    }

    VCALL(DYN(Client, SmolRTSP_Droppable, &client), drop);
    close(client_fd);
    printf("[ak_rtsp] Client connection closed\n");
}

/* -------------------------------------------------------------------------
 * Several clients: one thread per session, up to RTSP_MAX_CLIENTS.
 * ------------------------------------------------------------------------- */
static pthread_mutex_t g_clients_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_clients;

typedef struct { int fd; struct sockaddr_storage addr; socklen_t len; } client_arg_t;

static void *client_thread(void *p)
{
    client_arg_t a = *(client_arg_t *)p;
    free(p);
    handle_client(a.fd, &a.addr, a.len);
    pthread_mutex_lock(&g_clients_lock);
    g_clients--;
    pthread_mutex_unlock(&g_clients_lock);
    return NULL;
}

/* All slots taken: answer the first request with 503 (with its CSeq, so the
 * client reports it instead of timing out) and close. Waits at most 1 s. */
static void reject_busy(int fd)
{
    char buf[1024];
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    unsigned cseq = 0;
    if (n > 0) {
        buf[n] = 0;
        char *c = strcasestr(buf, "\nCSeq:");
        if (c) cseq = (unsigned)strtoul(c + 7, NULL, 10);
    }
    char resp[128];
    int len = snprintf(resp, sizeof(resp), "RTSP/1.0 503 Service Unavailable\r\nCSeq: %u\r\n\r\n", cseq);
    if (write(fd, resp, len) < 0) {}
    close(fd);
}

void rtsp_accept_client(int fd, struct sockaddr_storage *addr, socklen_t len)
{
    pthread_mutex_lock(&g_clients_lock);
    bool full = g_clients >= RTSP_MAX_CLIENTS;
    if (!full) g_clients++;
    pthread_mutex_unlock(&g_clients_lock);
    if (full) {
        printf("[ak_rtsp] %d clients already, refusing another\n", RTSP_MAX_CLIENTS);
        reject_busy(fd);
        return;
    }
    client_arg_t *a = malloc(sizeof(*a));
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);   /* SDP/request buffers + SmolRTSP's allocas */
    if (a) { a->fd = fd; memcpy(&a->addr, addr, len); a->len = len; }
    if (!a || pthread_create(&t, &at, client_thread, a) != 0) {
        perror("[ak_rtsp] client thread");
        free(a);
        close(fd);
        pthread_mutex_lock(&g_clients_lock);
        g_clients--;
        pthread_mutex_unlock(&g_clients_lock);
    }
    pthread_attr_destroy(&at);
}
