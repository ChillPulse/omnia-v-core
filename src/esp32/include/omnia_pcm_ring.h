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
#endif
