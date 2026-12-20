#pragma once
#include <stddef.h>
#include <stdint.h>

/* Frame distribution for several consumers (RTSP clients, the local video tap
 * for the web interface).
 *
 * One pump thread is the only reader of the encoders (VENC GET_STREAM /
 * RELEASE_STREAM, on every channel that runs) and of the mic
 * (audio_get_frame). It copies every frame into a RAM ring right away, one
 * ring per encoder, so an encoder's own ring never waits for a slow client,
 * and every consumer reads from the RAM rings at its own pace with its own
 * sequence number. A consumer that falls further behind than the ring holds
 * skips ahead to the newest keyframe (video) or the newest period (audio): it
 * loses a moment, the others don't notice. */

/* The video streams: the main 1920x1080 encoder, and the 640x360 substream
 * (encoder channel 1 on VI channel 1) when it runs. */
enum { STREAM_MAIN = 0, STREAM_SUB = 1, STREAM_COUNT = 2 };

/* Largest SPS or PPS kept (an H.264 SPS is a few dozen bytes). */
#define STREAM_PARAM_MAX 128

/* Starts the pump thread; call after the encoders and audio are running.
 * The substream is read only if its encoder was set up (g_chn1_fd >= 0). */
int stream_start(void);

/* ---- video ---- */
typedef struct {
    uint32_t seq;      /* frame number, counts up from 0 */
    uint32_t len;      /* bytes in buf (Annex-B, start codes included) */
    uint64_t ts_ms;    /* encoder timestamp */
    int      idr;      /* 1 = I-frame (stream can start here) */
} stream_frame_t;

/* 1 if stream s has an encoder behind it. */
int stream_video_available(int s);

/* Sequence number of the next frame the encoder will deliver. */
uint32_t stream_video_next(int s);
/* Newest I-frame still in the ring, or stream_video_next() if none is. */
uint32_t stream_video_last_idr(int s);

/* Copies frame *seq into *buf (grown with realloc as needed, *cap updated).
 * Returns 1 = frame copied (*seq advanced past it), 0 = not there yet,
 * 2 = *seq had already left the ring: *seq moved to the newest I-frame,
 * call again. */
int stream_video_get(int s, uint32_t *seq, uint8_t **buf, size_t *cap, stream_frame_t *info);

/* The newest SPS and PPS the encoder sent (NAL units without start codes,
 * header byte included), for the SDP's sprop-parameter-sets. Each buffer holds
 * STREAM_PARAM_MAX bytes. Returns 1 when both are known, 0 before the first
 * keyframe. */
int stream_video_params(int s, uint8_t *sps, size_t *sps_len, uint8_t *pps, size_t *pps_len);

/* ---- audio (mic periods, AUDIO_PERIOD_SAMPLES samples, native byte order) ---- */
uint32_t stream_audio_next(void);
/* Returns 1 = period copied into pcm (*n samples; *sample_pos = running sample
 * count of its first sample, for RTP timestamps), 0 = none new, 2 = skipped
 * ahead (fell behind), call again. */
int stream_audio_get(uint32_t *seq, int16_t *pcm, size_t max, size_t *n, uint64_t *sample_pos);
