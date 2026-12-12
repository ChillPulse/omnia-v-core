/* Small bounded byte ring used between the radio HTTP and MP3 worker tasks. */
#ifndef OMNIA_BYTE_RING_H
#define OMNIA_BYTE_RING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *data;
    size_t capacity;
    size_t read_offset;
    size_t write_offset;
    size_t used;
} omnia_byte_ring_t;

/* Invalid/zero-sized storage leaves the ring in an inert state. */
void omnia_byte_ring_init(omnia_byte_ring_t *ring, uint8_t *storage, size_t capacity);
void omnia_byte_ring_clear(omnia_byte_ring_t *ring);
size_t omnia_byte_ring_size(const omnia_byte_ring_t *ring);
size_t omnia_byte_ring_free(const omnia_byte_ring_t *ring);

/* Write/peek/consume are bounded and may complete partially. Callers that share
 * a ring across tasks must serialize these operations. Peek does not consume. */
size_t omnia_byte_ring_write(omnia_byte_ring_t *ring, const uint8_t *src, size_t len);
size_t omnia_byte_ring_peek(const omnia_byte_ring_t *ring, uint8_t *dst, size_t len);
size_t omnia_byte_ring_consume(omnia_byte_ring_t *ring, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_BYTE_RING_H */
