/* Stable stream bitrate estimator (KBPS). Header-only, no ESP-IDF deps.
 *
 * Rules:
 *   - CBR MP3: exact MPEG frame header bitrate (e.g. 128, 192, 256, 320).
 *   - AAC with icy-br: exact declared icy-br (faad2 NeAACDecFrameInfo has no
 *     per-frame bitrate field and ADTS uses a bit reservoir).
 *   - VBR MP3 (frames with differing header bitrate), AAC without icy-br, and
 *     FLAC: 5-second audio-time sliding window (5 x 1 s buckets based on
 *     decoded PCM duration, not wall-clock decode bursts), rounded to 5 kbps
 *     for VBR MP3/AAC and 10 kbps for FLAC so the display stays steady.
 */
#ifndef OMNIA_BITRATE_H
#define OMNIA_BITRATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_BR_WINDOW_BUCKETS    5U
#define OMNIA_BR_BUCKET_AUDIO_US   1000000ULL
#define OMNIA_BR_STEP_VBR_KBPS     5U
#define OMNIA_BR_STEP_FLAC_KBPS    10U

typedef enum {
    OMNIA_BR_MODE_UNKNOWN = 0,
    OMNIA_BR_MODE_MP3,
    OMNIA_BR_MODE_AAC,
    OMNIA_BR_MODE_FLAC
} omnia_br_mode_t;

typedef struct {
    uint64_t bytes;
    uint64_t audio_us;
} omnia_br_bucket_t;

typedef struct {
    omnia_br_mode_t mode;
    uint16_t icy_br_kbps;
    uint16_t mp3_first_kbps;
    uint16_t window_kbps;
    bool mp3_is_vbr;
    bool has_window;
    omnia_br_bucket_t buckets[OMNIA_BR_WINDOW_BUCKETS];
    uint8_t head;
    uint8_t filled;
    uint64_t cur_bytes;
    uint64_t cur_audio_us;
} omnia_bitrate_t;

static inline void omnia_bitrate_reset(omnia_bitrate_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

static inline void omnia_bitrate_set_mode(omnia_bitrate_t *st, omnia_br_mode_t mode)
{
    if (!st) return;
    st->mode = mode;
}

static inline void omnia_bitrate_set_icy(omnia_bitrate_t *st, uint16_t icy_br_kbps)
{
    if (!st || icy_br_kbps == 0U) return;
    st->icy_br_kbps = icy_br_kbps;
}

static inline uint16_t omnia_bitrate_round_step(uint64_t raw_kbps, uint16_t step)
{
    if (raw_kbps == 0ULL) return 0U;
    if (step <= 1U) {
        return (raw_kbps > 65535ULL) ? 65535U : (uint16_t)raw_kbps;
    }
    uint64_t rounded = ((raw_kbps + (uint64_t)(step / 2U)) / (uint64_t)step) * (uint64_t)step;
    if (rounded < (uint64_t)step) rounded = (uint64_t)step;
    if (rounded > 65535ULL) rounded = 65535ULL;
    return (uint16_t)rounded;
}

static inline void omnia_bitrate_push_window(omnia_bitrate_t *st,
                                             size_t consumed_bytes,
                                             size_t produced_frames,
                                             uint32_t sample_rate_hz)
{
    if (!st) return;
    st->cur_bytes += (uint64_t)consumed_bytes;
    if (produced_frames > 0U && sample_rate_hz > 0U) {
        st->cur_audio_us += ((uint64_t)produced_frames * 1000000ULL) /
                            (uint64_t)sample_rate_hz;
    }
    if (st->cur_audio_us < OMNIA_BR_BUCKET_AUDIO_US) return;

    st->buckets[st->head].bytes = st->cur_bytes;
    st->buckets[st->head].audio_us = st->cur_audio_us;
    st->head = (uint8_t)((st->head + 1U) % OMNIA_BR_WINDOW_BUCKETS);
    if (st->filled < OMNIA_BR_WINDOW_BUCKETS) ++st->filled;
    st->cur_bytes = 0ULL;
    st->cur_audio_us = 0ULL;

    uint64_t sum_bytes = 0ULL;
    uint64_t sum_audio_us = 0ULL;
    for (uint8_t i = 0U; i < st->filled; ++i) {
        sum_bytes += st->buckets[i].bytes;
        sum_audio_us += st->buckets[i].audio_us;
    }
    if (sum_audio_us == 0ULL) return;
    /* kbps = (bytes * 8 bits) / (audio_us / 1e6 s) / 1000 = bytes * 8000 / audio_us. */
    const uint64_t raw_kbps = (sum_bytes * 8000ULL + sum_audio_us / 2ULL) / sum_audio_us;
    const uint16_t step = (st->mode == OMNIA_BR_MODE_FLAC)
        ? OMNIA_BR_STEP_FLAC_KBPS : OMNIA_BR_STEP_VBR_KBPS;
    st->window_kbps = omnia_bitrate_round_step(raw_kbps, step);
    st->has_window = (st->window_kbps > 0U);
}

static inline void omnia_bitrate_add_mp3_frame(omnia_bitrate_t *st,
                                               uint16_t frame_kbps,
                                               size_t frame_bytes,
                                               size_t samples,
                                               uint32_t sample_rate_hz)
{
    if (!st) return;
    if (frame_kbps > 0U) {
        if (st->mp3_first_kbps == 0U) {
            st->mp3_first_kbps = frame_kbps;
        } else if (frame_kbps != st->mp3_first_kbps) {
            st->mp3_is_vbr = true;
        }
    }
    omnia_bitrate_push_window(st, frame_bytes, samples, sample_rate_hz);
}

static inline void omnia_bitrate_add_stream(omnia_bitrate_t *st,
                                            size_t consumed_bytes,
                                            size_t produced_frames,
                                            uint32_t sample_rate_hz)
{
    if (!st) return;
    omnia_bitrate_push_window(st, consumed_bytes, produced_frames, sample_rate_hz);
}

static inline uint16_t omnia_bitrate_kbps(const omnia_bitrate_t *st)
{
    if (!st) return 0U;
    switch (st->mode) {
    case OMNIA_BR_MODE_MP3:
        if (!st->mp3_is_vbr) {
            if (st->mp3_first_kbps > 0U) return st->mp3_first_kbps;
            return st->icy_br_kbps;
        }
        if (st->has_window) return st->window_kbps;
        if (st->icy_br_kbps > 0U) return st->icy_br_kbps;
        return omnia_bitrate_round_step(st->mp3_first_kbps, OMNIA_BR_STEP_VBR_KBPS);
    case OMNIA_BR_MODE_AAC:
        if (st->icy_br_kbps > 0U) return st->icy_br_kbps;
        return st->has_window ? st->window_kbps : 0U;
    case OMNIA_BR_MODE_FLAC:
        if (st->has_window) return st->window_kbps;
        return st->icy_br_kbps;
    default:
        return st->icy_br_kbps;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_BITRATE_H */
