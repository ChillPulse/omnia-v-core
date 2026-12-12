#include "omnia_byte_ring.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_wrap_and_partial_operations(void)
{
    uint8_t storage[8];
    uint8_t first[] = {0, 1, 2, 3, 4, 5, 6, 7};
    uint8_t second[] = {8, 9, 10, 11, 12};
    uint8_t out[8] = {0};
    omnia_byte_ring_t ring;

    omnia_byte_ring_init(&ring, storage, sizeof(storage));
    assert(omnia_byte_ring_size(&ring) == 0U);
    assert(omnia_byte_ring_free(&ring) == sizeof(storage));
    assert(omnia_byte_ring_write(&ring, first, sizeof(first)) == sizeof(first));
    assert(omnia_byte_ring_consume(&ring, 5U) == 5U);
    assert(omnia_byte_ring_write(&ring, second, sizeof(second)) == 5U);
    assert(omnia_byte_ring_size(&ring) == sizeof(storage));
    assert(omnia_byte_ring_free(&ring) == 0U);

    assert(omnia_byte_ring_peek(&ring, out, sizeof(out)) == sizeof(out));
    assert(memcmp(out, first + 5, 3U) == 0);
    assert(memcmp(out + 3, second, 5U) == 0);
    assert(omnia_byte_ring_size(&ring) == sizeof(storage)); /* peek is non-consuming */

    assert(omnia_byte_ring_consume(&ring, 3U) == 3U);
    memset(out, 0, sizeof(out));
    assert(omnia_byte_ring_peek(&ring, out, sizeof(out)) == 5U);
    assert(memcmp(out, second, 5U) == 0);
    assert(omnia_byte_ring_consume(&ring, 100U) == 5U); /* clamp oversized consume */
    assert(omnia_byte_ring_size(&ring) == 0U);
    assert(omnia_byte_ring_free(&ring) == sizeof(storage));
}

static void test_invalid_storage_is_inert(void)
{
    uint8_t byte = 0U;
    uint8_t out = 0U;
    omnia_byte_ring_t ring;

    omnia_byte_ring_init(&ring, NULL, 8U);
    assert(omnia_byte_ring_size(&ring) == 0U);
    assert(omnia_byte_ring_free(&ring) == 0U);
    assert(omnia_byte_ring_write(&ring, &byte, 1U) == 0U);
    assert(omnia_byte_ring_peek(&ring, &out, 1U) == 0U);
    assert(omnia_byte_ring_consume(&ring, 1U) == 0U);

    omnia_byte_ring_init(&ring, &byte, 0U);
    assert(omnia_byte_ring_write(&ring, &byte, 1U) == 0U);
    assert(omnia_byte_ring_consume(&ring, 1U) == 0U);
}

int main(void)
{
    test_wrap_and_partial_operations();
    test_invalid_storage_is_inert();
    puts("[OK] bounded compressed byte ring wrap/backpressure contracts");
    return 0;
}
