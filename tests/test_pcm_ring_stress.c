/* Стресс-тест кольца PCM на 10 000 000 фреймов через все границы wrap
 * (дефект живого теста: «счётчик кольца переполняется» на 2.5-МиБ
 * переполнении). Реальный размер кольца прошивки (2621440 Б = 327680
 * фреймов): за 10 М фреймов ~30 полных обёрток + десятки тысяч частичных.
 * Производитель/потребитель с взаимно простыми блоками гоняют запись,
 * чтение и backpressure через все позиции указателей. */
#include "omnia_pcm_ring.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define RING_BYTES     2621440U /* 2.5 МиБ, как g_pools->pcm_size в прошивке */
#define TOTAL_FRAMES   10000000U
#define CHUNK_MAX      512U

static uint8_t g_ring[RING_BYTES];          /* не на стеке: 2.5 МиБ */
static int32_t g_chunk[CHUNK_MAX * 2U];
static int32_t g_out[CHUNK_MAX * 2U];

static void check_invariants(size_t wr, size_t rd, size_t filled, const char *where)
{
    assert(filled <= RING_BYTES);
    assert(filled % 8U == 0U);
    assert(wr < RING_BYTES && wr % 8U == 0U);
    assert(rd < RING_BYTES && rd % 8U == 0U);
    /* Главный инвариант wrap-around: rd + filled ≡ wr (mod capacity). */
    assert(wr == (rd + filled) % RING_BYTES);
    (void)where;
}

int main(void)
{
    size_t wr = 0, rd = 0, filled = 0;
    uint32_t lcg = 0x9E3779B9u;
    size_t produced = 0, consumed = 0;
    unsigned full_checks = 0;

    /* Фаза 0: залить кольцо целиком и проверить backpressure-отказ. */
    while (produced < TOTAL_FRAMES) {
        lcg = lcg * 1664525u + 1013904223u;
        size_t want = 1U + (lcg % CHUNK_MAX);
        if (produced + want > TOTAL_FRAMES) want = TOTAL_FRAMES - produced;
        for (size_t i = 0; i < want; ++i) {
            g_chunk[i * 2U] = (int32_t)((produced + i) * 2U + 1U);
            g_chunk[i * 2U + 1U] = -(int32_t)((produced + i) * 2U + 1U);
        }
        size_t off = 0;
        while (off < want) {
            const size_t wrote = omnia_pcm_ring_write(
                g_ring, RING_BYTES, &wr, &filled, g_chunk + off * 2U, want - off);
            check_invariants(wr, rd, filled, "write");
            if (wrote == 0U) break;
            off += wrote;
            produced += wrote;
        }
        if (filled == RING_BYTES) {
            /* Кольцо полное: запись обязан молча отказать и ничего не трогать. */
            uint8_t snapshot[RING_BYTES];
            memcpy(snapshot, g_ring, RING_BYTES);
            const size_t wr_before = wr, filled_before = filled;
            assert(omnia_pcm_ring_write(g_ring, RING_BYTES, &wr, &filled,
                                        g_chunk, CHUNK_MAX) == 0U);
            assert(wr == wr_before && filled == filled_before);
            assert(memcmp(snapshot, g_ring, RING_BYTES) == 0);
            ++full_checks;
            break; /* перейти к фазе чтения */
        }
    }
    assert(full_checks == 1U && filled == RING_BYTES);

    /* Фаза 1: 10 М фреймов, взаимно простые блоки записи/чтения. */
    while (consumed < TOTAL_FRAMES) {
        lcg = lcg * 1664525u + 1013904223u;
        size_t want = 1U + (lcg % CHUNK_MAX);
        if (produced + want > TOTAL_FRAMES) want = TOTAL_FRAMES - produced;
        for (size_t i = 0; i < want; ++i) {
            g_chunk[i * 2U] = (int32_t)((produced + i) * 2U + 1U);
            g_chunk[i * 2U + 1U] = -(int32_t)((produced + i) * 2U + 1U);
        }
        size_t off = 0;
        while (off < want) {
            const size_t wrote = omnia_pcm_ring_write(
                g_ring, RING_BYTES, &wr, &filled, g_chunk + off * 2U, want - off);
            check_invariants(wr, rd, filled, "write-loop");
            if (wrote == 0U) break; /* backpressure: сначала читаем */
            off += wrote;
            produced += wrote;
        }
        if (filled == RING_BYTES && full_checks < 3U) {
            uint8_t snapshot[RING_BYTES];
            memcpy(snapshot, g_ring, RING_BYTES);
            assert(omnia_pcm_ring_write(g_ring, RING_BYTES, &wr, &filled,
                                        g_chunk, CHUNK_MAX) == 0U);
            assert(memcmp(snapshot, g_ring, RING_BYTES) == 0);
            ++full_checks;
        }

        lcg = lcg * 1664525u + 1013904223u;
        /* Потребитель намеренно мельче производителя: кольцо периодически
         * упирается в полноту и тренирует backpressure на каждой обёртке. */
        const size_t take = 1U + (lcg % 64U);
        const size_t got = omnia_pcm_ring_read(g_ring, RING_BYTES, &rd, &filled,
                                               g_out, take);
        check_invariants(wr, rd, filled, "read");
        assert(got <= take);
        for (size_t i = 0; i < got; ++i) {
            const int32_t expect = (int32_t)((consumed + i) * 2U + 1U);
            assert(g_out[i * 2U] == expect);
            assert(g_out[i * 2U + 1U] == -expect);
        }
        consumed += got;
        if (got == 0U) assert(produced < TOTAL_FRAMES);
    }

    assert(produced == TOTAL_FRAMES && consumed == TOTAL_FRAMES);
    assert(filled == 0U && wr == rd);
    assert(full_checks >= 3U);
    printf("[OK] PCM ring stress: %u фреймов, ~%u полных обёрток кольца %u Б, "
           "инварианты rd+filled=wr и данные на месте\n",
           TOTAL_FRAMES, TOTAL_FRAMES / (RING_BYTES / 8U) + 1U, RING_BYTES);
    return 0;
}
