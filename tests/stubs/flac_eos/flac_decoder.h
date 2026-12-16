/* Стаб micro_flac/flac_decoder.h для прямого юнит-теста ветки
 * FLAC_DECODER_END_OF_STREAM в основном цикле кадров omnia_flac_decoder.cpp. */
#pragma once
#include <cstddef>
#include <cstdint>

namespace micro_flac {

enum FLACDecoderResult {
    FLAC_DECODER_SUCCESS = 0,
    FLAC_DECODER_HEADER_READY = 1,
    FLAC_DECODER_NEED_MORE_DATA = 2,
    FLAC_DECODER_END_OF_STREAM = 3,
    FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL = -10,
    FLAC_DECODER_ERROR_SYNC_NOT_FOUND = -11
};

class FLACStreamInfo {
public:
    uint32_t rate_ = 48000U;
    uint32_t ch_ = 2U;
    uint32_t bits_ = 24U;
    uint32_t max_blk_ = 4096U;
    uint32_t sample_rate() const { return rate_; }
    uint32_t num_channels() const { return ch_; }
    uint32_t bits_per_sample() const { return bits_; }
    uint32_t max_block_size() const { return max_blk_; }
};

struct MockFlacState {
    FLACDecoderResult queue[16]{};
    size_t q_bytes[16]{};
    size_t q_samples[16]{};
    size_t q_len = 0U;
    size_t q_pos = 0U;
    int reset_calls = 0;
    int null_out_decode_calls = 0;
    FLACStreamInfo si{};
};

extern MockFlacState g_mock_flac;

class FLACDecoder {
public:
    void reset() { ++g_mock_flac.reset_calls; }
    const FLACStreamInfo &get_stream_info() const { return g_mock_flac.si; }

    FLACDecoderResult decode(const uint8_t *in, size_t in_len,
                             int32_t *out, size_t out_samples,
                             size_t &bytes_consumed, size_t &samples_decoded)
    {
        (void)in;
        (void)in_len;
        (void)out_samples;
        if (out == nullptr) ++g_mock_flac.null_out_decode_calls;
        if (g_mock_flac.q_pos >= g_mock_flac.q_len) {
            bytes_consumed = 0U;
            samples_decoded = 0U;
            return FLAC_DECODER_NEED_MORE_DATA;
        }
        const size_t i = g_mock_flac.q_pos++;
        bytes_consumed = g_mock_flac.q_bytes[i];
        samples_decoded = g_mock_flac.q_samples[i];
        return g_mock_flac.queue[i];
    }
};

} /* namespace micro_flac */
