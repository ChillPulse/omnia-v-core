/* Frame-aligned, non-overwriting PCM producer. Caller owns synchronization. */
#ifndef OMNIA_PCM_RING_H
#define OMNIA_PCM_RING_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline size_t omnia_pcm_ring_write(uint8_t *data, size_t capacity,
                                          size_t *write_offset, size_t *filled,
                                          const int32_t *lr, size_t frames)
{
    const size_t frame_bytes = 2U * sizeof(int32_t);
    if (!data || !write_offset || !filled || !lr || capacity == 0U ||
        capacity % frame_bytes != 0U || *write_offset >= capacity ||
        *write_offset % frame_bytes != 0U || *filled > capacity ||
        *filled % frame_bytes != 0U) return 0U;
    const size_t free_frames = (capacity - *filled) / frame_bytes;
    const size_t count = frames < free_frames ? frames : free_frames;
    const size_t bytes = count * frame_bytes; /* bounded by capacity, no overflow */
    const size_t tail = capacity - *write_offset;
    const size_t first = bytes < tail ? bytes : tail;
    memcpy(data + *write_offset, lr, first);
    if (bytes > first) memcpy(data, (const uint8_t *)lr + first, bytes - first);
    *write_offset = (*write_offset + bytes) % capacity;
    *filled += bytes;
    return count; /* Caller retries the exact unaccepted suffix. Never moves rd. */
}

/* Consumer side, the mirror of omnia_pcm_ring_write: copies up to max_frames
 * in-order stereo frames out of the ring, advancing the read offset modulo
 * capacity and lowering filled. `filled` is always counted in BYTES and stays
 * frame-aligned (a multiple of 8) under every wraparound, so callers can
 * derive frames as filled/8 without any pointer-difference guesswork. */
static inline size_t omnia_pcm_ring_read(uint8_t *data, size_t capacity,
                                         size_t *read_offset, size_t *filled,
                                         int32_t *out, size_t max_frames)
{
    const size_t frame_bytes = 2U * sizeof(int32_t);
    if (!data || !read_offset || !filled || !out || capacity == 0U ||
        capacity % frame_bytes != 0U || *read_offset >= capacity ||
        *read_offset % frame_bytes != 0U || *filled > capacity ||
        *filled % frame_bytes != 0U || max_frames == 0U) return 0U;
    const size_t avail_frames = *filled / frame_bytes;
    const size_t count = max_frames < avail_frames ? max_frames : avail_frames;
    const size_t bytes = count * frame_bytes; /* bounded by filled, no overflow */
    const size_t tail = capacity - *read_offset;
    const size_t first = bytes < tail ? bytes : tail;
    memcpy(out, data + *read_offset, first);
    if (bytes > first) memcpy((uint8_t *)out + first, data, bytes - first);
    *read_offset = (*read_offset + bytes) % capacity;
    *filled -= bytes;
    return count;
}
#endif
