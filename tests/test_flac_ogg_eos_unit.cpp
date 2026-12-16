/*
 * test_flac_ogg_eos_unit.cpp — прямой регрессионный тест строки 160
 * src/esp32/web/omnia_flac_decoder.cpp:
 *  - когда g_is_ogg == true, FLAC_DECODER_END_OF_STREAM в основном цикле
 *    кадров НЕ возвращает OMNIA_DECODER_EOF, а вызывает g_flac.reset(),
 *    сбрасывает g_header_ready = false (следующий вызов снова читает
 *    заголовок с output == nullptr) и возвращает OMNIA_DECODER_NEED_INPUT;
 *  - когда g_is_ogg == false (native fLaC), FLAC_DECODER_END_OF_STREAM
 *    по-прежнему возвращает OMNIA_DECODER_EOF.
 */
#include <cassert>
#include <cstdio>
#include <cstring>

#include "omnia_flac_decoder.cpp"

namespace micro_flac {
MockFlacState g_mock_flac{};
}

static void reset_mock()
{
    micro_flac::g_mock_flac = micro_flac::MockFlacState{};
}

static void push(micro_flac::FLACDecoderResult r, size_t bytes, size_t samples)
{
    auto &m = micro_flac::g_mock_flac;
    assert(m.q_len < 16U);
    m.queue[m.q_len] = r;
    m.q_bytes[m.q_len] = bytes;
    m.q_samples[m.q_len] = samples;
    ++m.q_len;
}

static void test_ogg_main_loop_eos_soft_resets()
{
    reset_mock();
    const auto *ops = omnia_flac_ops();
    ops->reset(nullptr);
    const int resets_after_init = micro_flac::g_mock_flac.reset_calls;

    const uint8_t ogg_buf[32] = {'O', 'g', 'g', 'S', 0, 2};
    int32_t pcm[4096 * 2]{};
    omnia_decoder_format_t fmt{};
    size_t consumed = 0U, produced = 0U;

    /* 1. Заголовок первого логического трека (включает g_is_ogg = true). */
    push(micro_flac::FLAC_DECODER_HEADER_READY, 16U, 0U);
    /* 2. Один декодированный аудиокадр. */
    push(micro_flac::FLAC_DECODER_SUCCESS, 8U, 2048U);
    /* 3. Логический EOS прямо в основном цикле кадров (бывшая строка 160). */
    push(micro_flac::FLAC_DECODER_END_OF_STREAM, 4U, 0U);
    /* 4. Заголовок второго трека — обязан читаться в режиме !g_header_ready
     *    (out == nullptr), чтобы убедиться, что g_header_ready сброшен в false. */
    push(micro_flac::FLAC_DECODER_HEADER_READY, 16U, 0U);
    /* 5. Кадр второго трека. */
    push(micro_flac::FLAC_DECODER_SUCCESS, 8U, 1024U);

    assert(ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_FORMAT_CHANGED);
    assert(consumed == 16U && produced == 0U && fmt.sample_rate_hz == 48000U);
    assert(micro_flac::g_mock_flac.null_out_decode_calls == 1);

    assert(ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_NEED_OUTPUT);
    assert(produced == 1024U);

    const omnia_decoder_result_t eos_res =
        ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt);
    assert(eos_res == OMNIA_DECODER_NEED_INPUT);
    assert(consumed == 4U && produced == 0U);
    assert(micro_flac::g_mock_flac.reset_calls == resets_after_init + 1);

    const int nulls_before = micro_flac::g_mock_flac.null_out_decode_calls;
    assert(ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_FORMAT_CHANGED);
    assert(micro_flac::g_mock_flac.null_out_decode_calls == nulls_before + 1);

    assert(ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_NEED_OUTPUT);
    assert(produced == 512U);
}

static void test_ogg_pre_header_eos_soft_resets()
{
    reset_mock();
    const auto *ops = omnia_flac_ops();
    ops->reset(nullptr);
    const int resets_after_init = micro_flac::g_mock_flac.reset_calls;

    const uint8_t ogg_buf[32] = {'O', 'g', 'g', 'S', 0, 4};
    int32_t pcm[4096 * 2]{};
    omnia_decoder_format_t fmt{};
    size_t consumed = 0U, produced = 0U;

    push(micro_flac::FLAC_DECODER_END_OF_STREAM, 27U, 0U);
    assert(ops->decode_chunk(nullptr, ogg_buf, sizeof(ogg_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_NEED_INPUT);
    assert(consumed == 27U);
    assert(micro_flac::g_mock_flac.reset_calls == resets_after_init + 1);
}

static void test_native_flac_eos_still_returns_eof()
{
    reset_mock();
    const auto *ops = omnia_flac_ops();
    ops->reset(nullptr);
    const int resets_after_init = micro_flac::g_mock_flac.reset_calls;

    const uint8_t flac_buf[32] = {'f', 'L', 'a', 'C', 0, 0};
    int32_t pcm[4096 * 2]{};
    omnia_decoder_format_t fmt{};
    size_t consumed = 0U, produced = 0U;

    push(micro_flac::FLAC_DECODER_HEADER_READY, 16U, 0U);
    push(micro_flac::FLAC_DECODER_END_OF_STREAM, 0U, 0U);

    assert(ops->decode_chunk(nullptr, flac_buf, sizeof(flac_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_FORMAT_CHANGED);
    assert(ops->decode_chunk(nullptr, flac_buf, sizeof(flac_buf), &consumed, pcm, 4096U, &produced, &fmt) ==
           OMNIA_DECODER_EOF);
    assert(micro_flac::g_mock_flac.reset_calls == resets_after_init);
}

int main()
{
    test_ogg_main_loop_eos_soft_resets();
    test_ogg_pre_header_eos_soft_resets();
    test_native_flac_eos_still_returns_eof();
    puts("[OK] Ogg-FLAC main-loop FLAC_DECODER_END_OF_STREAM soft-resets without EOF");
    return 0;
}
