#include "omnia_pcm_ring.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint8_t data[17U * 8U];
    size_t wr = 0, filled = 0, rd = 0, produced = 0, consumed = 0;
    /* Coprime producer/consumer blocks force both wraparound and full/partial
     * writes. Retry only the suffix just as the production decoder does. */
    while (consumed < 200000U) {
        int32_t lr[23U * 2U];
        for (size_t i = 0; i < 23U; ++i) {
            lr[i * 2U] = (int32_t)(produced + i);
            lr[i * 2U + 1U] = -(int32_t)(produced + i);
        }
        size_t wrote = omnia_pcm_ring_write(data, sizeof(data), &wr, &filled, lr, 23U);
        produced += wrote;
        assert(filled <= sizeof(data));
        if (filled == sizeof(data)) {
            uint8_t snapshot[sizeof(data)];
            memcpy(snapshot, data, sizeof(data));
            const size_t old_wr = wr;
            assert(omnia_pcm_ring_write(data, sizeof(data), &wr, &filled, lr, SIZE_MAX) == 0);
            assert(wr == old_wr && memcmp(snapshot, data, sizeof(data)) == 0);
        }
        size_t count = filled / 8U;
        if (count > 7U) count = 7U;
        for (size_t i = 0; i < count; ++i) {
            int32_t frame[2];
            memcpy(frame, data + rd, 8U);
            assert(frame[0] == (int32_t)consumed);
            assert(frame[1] == -(int32_t)consumed);
            ++consumed;
            rd = (rd + 8U) % sizeof(data);
            filled -= 8U;
        }
    }
    assert(produced - consumed == filled / 8U);
    wr = 1;
    int32_t frame[2] = {0, 0};
    assert(omnia_pcm_ring_write(data, sizeof(data), &wr, &filled, frame, 1) == 0);
    puts("[OK] PCM FIFO: 200000 ordered stereo frames, wrap, partial/full backpressure");
}
