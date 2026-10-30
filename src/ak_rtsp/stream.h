#pragma once
#include <stddef.h>
#include <stdint.h>

/* Frame distribution for several consumers (RTSP clients, the local video tap
 * for the web interface).
 *
 * One pump thread is the only reader of the encoder (VENC GET_STREAM /
 * RELEASE_STREAM) and of the mic (audio_get_frame). It copies every frame
 * into a RAM ring right away, so the encoder's own ring never waits for a
 * slow client, and every consumer reads from the RAM rings at its own pace
 * with its own sequence number. A consumer that falls further behind than
 * the ring holds skips ahead to the newest keyframe (video) or the newest
 * period (audio): it loses a moment, the others don't notice. */

/* Starts the pump thread; call after the encoder and audio are running. */
int stream_start(void);

/* ---- video ---- */
typedef struct {
    uint32_t seq;      /* frame number, counts up from 0 */
    uint32_t len;      /* bytes in buf (Annex-B, start codes included) */
    uint64_t ts_ms;    /* encoder timestamp */
    int      idr;      /* 1 = I-frame (stream can start here) */
} stream_frame_t;

/* Sequence number of the next frame the encoder will deliver. */
uint32_t stream_video_next(void);
/* Newest I-frame still in the ring, or stream_video_next() if none is. */
uint32_t stream_video_last_idr(void);

/* Copies frame *seq into *buf (grown with realloc as needed, *cap updated).
 * Returns 1 = frame copied (*seq advanced past it), 0 = not there yet,
 * 2 = *seq had already left the ring: *seq moved to the newest I-frame,
 * call again. */
int stream_video_get(uint32_t *seq, uint8_t **buf, size_t *cap, stream_frame_t *info);

/* ---- audio (mic periods, AUDIO_PERIOD_SAMPLES samples, native byte order) ---- */
uint32_t stream_audio_next(void);
/* Returns 1 = period copied into pcm (*n samples; *sample_pos = running sample
 * count of its first sample, for RTP timestamps), 0 = none new, 2 = skipped
 * ahead (fell behind), call again. */
int stream_audio_get(uint32_t *seq, int16_t *pcm, size_t max, size_t *n, uint64_t *sample_pos);
