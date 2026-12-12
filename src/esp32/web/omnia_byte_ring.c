#include "omnia_byte_ring.h"

#include <string.h>

void omnia_byte_ring_init(omnia_byte_ring_t *ring, uint8_t *storage, size_t capacity)
{
    if (!ring) return;
    ring->data = (storage && capacity > 0U) ? storage : NULL;
    ring->capacity = ring->data ? capacity : 0U;
    ring->read_offset = 0U;
    ring->write_offset = 0U;
    ring->used = 0U;
}

void omnia_byte_ring_clear(omnia_byte_ring_t *ring)
{
    if (!ring) return;
    ring->read_offset = 0U;
    ring->write_offset = 0U;
    ring->used = 0U;
}

size_t omnia_byte_ring_size(const omnia_byte_ring_t *ring)
{
    return ring ? ring->used : 0U;
}

size_t omnia_byte_ring_free(const omnia_byte_ring_t *ring)
{
    if (!ring || !ring->data || ring->used > ring->capacity) return 0U;
    return ring->capacity - ring->used;
}

size_t omnia_byte_ring_write(omnia_byte_ring_t *ring, const uint8_t *src, size_t len)
{
    if (!ring || !ring->data || !src || ring->capacity == 0U ||
        ring->write_offset >= ring->capacity || ring->used > ring->capacity) {
        return 0U;
    }
    size_t to_write = len;
    const size_t free_bytes = ring->capacity - ring->used;
    if (to_write > free_bytes) to_write = free_bytes;

    const size_t first = (to_write < ring->capacity - ring->write_offset)
        ? to_write : ring->capacity - ring->write_offset;
    if (first > 0U) memcpy(ring->data + ring->write_offset, src, first);
    if (to_write > first) memcpy(ring->data, src + first, to_write - first);
    ring->write_offset = (ring->write_offset + to_write) % ring->capacity;
    ring->used += to_write;
    return to_write;
}

size_t omnia_byte_ring_peek(const omnia_byte_ring_t *ring, uint8_t *dst, size_t len)
{
    if (!ring || !ring->data || !dst || ring->capacity == 0U ||
        ring->read_offset >= ring->capacity || ring->used > ring->capacity) {
        return 0U;
    }
    size_t to_copy = (len < ring->used) ? len : ring->used;
    const size_t first = (to_copy < ring->capacity - ring->read_offset)
        ? to_copy : ring->capacity - ring->read_offset;
    if (first > 0U) memcpy(dst, ring->data + ring->read_offset, first);
    if (to_copy > first) memcpy(dst + first, ring->data, to_copy - first);
    return to_copy;
}

size_t omnia_byte_ring_consume(omnia_byte_ring_t *ring, size_t len)
{
    if (!ring || !ring->data || ring->capacity == 0U ||
        ring->read_offset >= ring->capacity || ring->used > ring->capacity) {
        return 0U;
    }
    const size_t consumed = (len < ring->used) ? len : ring->used;
    ring->read_offset = (ring->read_offset + consumed) % ring->capacity;
    ring->used -= consumed;
    return consumed;
}
