#include "omnia_bitrate.h"
#include <assert.h>
#include <stdio.h>

static void feed_seconds(omnia_bitrate_t *st, uint32_t kbps, unsigned seconds,
                         uint32_t sample_rate_hz, bool is_mp3, uint16_t hdr_kbps)
{
    /* bytes per second = kbps * 1000 / 8 = kbps * 125 */
    const size_t bytes_per_sec = (size_t)kbps * 125U;
    for (unsigned s = 0U; s < seconds; ++s) {
        if (is_mp3) {
            /* Split into 10 chunks per second (simulates frames regardless of wall clock). */
            const size_t chunk_b = bytes_per_sec / 10U;
            const size_t rem_b = bytes_per_sec % 10U;
            const size_t chunk_f = sample_rate_hz / 10U;
            const size_t rem_f = sample_rate_hz % 10U;
            for (unsigned i = 0U; i < 10U; ++i) {
                omnia_bitrate_add_mp3_frame(
                    st, hdr_kbps, chunk_b + (i == 9U ? rem_b : 0U),
                    chunk_f + (i == 9U ? rem_f : 0U), sample_rate_hz);
            }
        } else {
            /* Simulate Ogg-FLAC split: bytes consumed before PCM drained from stash. */
            omnia_bitrate_add_stream(st, bytes_per_sec, 0U, sample_rate_hz);
            omnia_bitrate_add_stream(st, 0U, sample_rate_hz / 2U, sample_rate_hz);
            omnia_bitrate_add_stream(st, 0U, sample_rate_hz - sample_rate_hz / 2U,
                                     sample_rate_hz);
        }
    }
}

static void test_mp3_cbr_exact(void)
{
    const uint16_t rates[] = {64U, 96U, 128U, 192U, 256U, 320U};
    for (size_t i = 0U; i < sizeof(rates) / sizeof(rates[0]); ++i) {
        omnia_bitrate_t st;
        omnia_bitrate_reset(&st);
        omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_MP3);
        omnia_bitrate_set_icy(&st, 999U); /* frame header wins for CBR MP3 */
        feed_seconds(&st, rates[i], 6U, 44100U, true, rates[i]);
        assert(!st.mp3_is_vbr);
        /* Exact value — NOT rounded (e.g. 128 stays 128, 192 stays 192). */
        assert(omnia_bitrate_kbps(&st) == rates[i]);
    }
    /* Before first frame arrives, icy-br provides initial hint. */
    omnia_bitrate_t st;
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_MP3);
    omnia_bitrate_set_icy(&st, 320U);
    assert(omnia_bitrate_kbps(&st) == 320U);
}

static void test_mp3_vbr_sliding_5s(void)
{
    omnia_bitrate_t st;
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_MP3);
    /* Alternating header bitrates latch VBR. */
    feed_seconds(&st, 160U, 1U, 44100U, true, 160U);
    assert(!st.mp3_is_vbr && omnia_bitrate_kbps(&st) == 160U);
    feed_seconds(&st, 240U, 1U, 44100U, true, 240U);
    assert(st.mp3_is_vbr);
    /* Avg of (160, 240) = 200 -> exact multiple of 5. */
    assert(omnia_bitrate_kbps(&st) == 200U);
    feed_seconds(&st, 200U, 3U, 44100U, true, 224U);
    /* Avg of (160, 240, 200, 200, 200) = 200. */
    assert(omnia_bitrate_kbps(&st) == 200U);
    /* 1-second spike of 320 evicts 160 -> avg(240, 200, 200, 200, 320) = 232 -> rounds to 230. */
    feed_seconds(&st, 320U, 1U, 44100U, true, 320U);
    assert(omnia_bitrate_kbps(&st) == 230U);
    /* Verify rounding to nearest 5: avg = 233 -> 235 (replace 240 with 245). */
    feed_seconds(&st, 245U, 1U, 44100U, true, 256U);
    /* (200+200+200+320+245)/5 = 1165/5 = 233 -> 235. */
    assert(omnia_bitrate_kbps(&st) == 235U);
}

static void test_aac_icy_and_fallback(void)
{
    omnia_bitrate_t st;
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_AAC);
    omnia_bitrate_set_icy(&st, 128U);
    /* Exact icy-br must NOT be overwritten by noisy/bursty stream chunks. */
    feed_seconds(&st, 480U, 5U, 48000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 128U);

    /* Without icy-br, fall back to 5-second sliding window rounded to 5 kbps. */
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_AAC);
    assert(omnia_bitrate_kbps(&st) == 0U);
    feed_seconds(&st, 128U, 5U, 48000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 130U);
}

static void test_flac_sliding_5s_round10(void)
{
    omnia_bitrate_t st;
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_FLAC);
    omnia_bitrate_set_icy(&st, 1411U);
    /* Before first 1-second bucket fills, show icy-br hint. */
    assert(omnia_bitrate_kbps(&st) == 1411U);
    feed_seconds(&st, 900U, 5U, 96000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 900U);
    /* Single 1-second loud spike (1200) -> avg(900*4 + 1200)/5 = 960 (not 1200!). */
    feed_seconds(&st, 1200U, 1U, 96000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 960U);
    /* Next second quiet (720) -> avg(900*3 + 1200 + 720)/5 = 924 -> rounds to 920. */
    feed_seconds(&st, 720U, 1U, 96000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 920U);
    /* Next second (730) -> avg(900*2 + 1200 + 720 + 730)/5 = 890 -> 890. */
    feed_seconds(&st, 730U, 1U, 96000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 890U);
    /* Next second (735 -> avg 857) -> rounds to 860. */
    feed_seconds(&st, 735U, 1U, 96000U, false, 0U);
    assert(omnia_bitrate_kbps(&st) == 860U);
    assert(omnia_bitrate_kbps(&st) % 10U == 0U);
}

static void test_edge_cases(void)
{
    omnia_bitrate_reset(NULL);
    omnia_bitrate_set_mode(NULL, OMNIA_BR_MODE_FLAC);
    omnia_bitrate_set_icy(NULL, 128U);
    omnia_bitrate_add_mp3_frame(NULL, 128U, 417U, 1152U, 44100U);
    omnia_bitrate_add_stream(NULL, 1000U, 1000U, 44100U);
    assert(omnia_bitrate_kbps(NULL) == 0U);

    omnia_bitrate_t st;
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_FLAC);
    /* Zero sample rate must not divide by zero or close bucket. */
    omnia_bitrate_add_stream(&st, 50000U, 4096U, 0U);
    assert(omnia_bitrate_kbps(&st) == 0U);
    /* Clamp extreme raw kbps to uint16_t max. */
    omnia_bitrate_reset(&st);
    omnia_bitrate_set_mode(&st, OMNIA_BR_MODE_FLAC);
    omnia_bitrate_add_stream(&st, 20000000U, 44100U, 44100U);
    assert(omnia_bitrate_kbps(&st) == 65535U);
    /* Reset clears VBR latch and buckets. */
    omnia_bitrate_reset(&st);
    assert(omnia_bitrate_kbps(&st) == 0U && !st.mp3_is_vbr && st.filled == 0U);
}

int main(void)
{
    test_mp3_cbr_exact();
    test_mp3_vbr_sliding_5s();
    test_aac_icy_and_fallback();
    test_flac_sliding_5s_round10();
    test_edge_cases();
    puts("[OK] Stable bitrate: CBR MP3 exact, AAC icy-br exact, VBR/FLAC 5s audio-time sliding window (5/10 kbps step)");
    return 0;
}
