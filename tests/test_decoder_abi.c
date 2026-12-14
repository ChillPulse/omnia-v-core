/* Хост-контракт ABI плагина декодера (аудит §4.2–4.3, P3): заголовок
 * omnia_decoder.h должен быть самодостаточным (без esp-зависимостей) и
 * реализуемым «вторым» декодером (AAC/FLAC) без изменения контроллера. */
#include "omnia_decoder.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Референсный плагин-минималка: генерирует рампу из сжатых байт (любой вход),
 * демонстрируя каждый код результата контракта. */
typedef struct {
    omnia_decoder_format_t format;
    int eof_after;      /* сколько вызовов до EOF */
    int calls;
    int fail_after;     /* >0: ERROR после N-го вызова */
} ref_decoder_t;

static bool ref_probe(const uint8_t *data, size_t len)
{
    return data != NULL && len > 0 && data[0] == 'R';
}

static omnia_decoder_result_t ref_decode(void *ctx, const uint8_t *in,
                                         size_t in_len, size_t *consumed,
                                         int32_t *out, size_t out_frames,
                                         size_t *produced,
                                         omnia_decoder_format_t *format)
{
    ref_decoder_t *d = (ref_decoder_t *)ctx;
    if (consumed) *consumed = 0;
    if (produced) *produced = 0;
    if (!d || !format) return OMNIA_DECODER_ERROR;
    ++d->calls;
    if (d->fail_after > 0 && d->calls >= d->fail_after) return OMNIA_DECODER_ERROR;

    /* Формат: сначала FORMAT_CHANGED (контроллер перенастраивает sink). */
    if (format->sample_rate_hz == 0U) {
        format->sample_rate_hz = 48000U;
        format->channels = 2U;
        format->valid_bits = 24U;
        format->layout = OMNIA_DECODER_PCM_S32_24;
        format->max_output_frames = (uint32_t)out_frames;
        if (consumed) *consumed = 0;
        if (produced) *produced = 0;
        return OMNIA_DECODER_FORMAT_CHANGED;
    }
    if (!in || in_len == 0U) return OMNIA_DECODER_NEED_INPUT;

    /* Требуем выходного пространства, когда его явно нет (контракт
     * «NEED_OUTPUT без прогресса»). */
    if (out_frames == 0U) return OMNIA_DECODER_NEED_OUTPUT;

    const size_t frames = in_len < out_frames ? in_len : out_frames;
    for (size_t i = 0; i < frames; ++i)
        out[i * 2] = out[i * 2 + 1] = (int32_t)in[i] << 8;  /* 24-bit aligned */
    if (consumed) *consumed = frames;
    if (produced) *produced = frames;

    if (d->eof_after > 0 && d->calls >= d->eof_after) return OMNIA_DECODER_EOF;
    return frames < out_frames ? OMNIA_DECODER_NEED_INPUT : OMNIA_DECODER_NEED_OUTPUT;
}

static void ref_reset(void *ctx)
{
    ref_decoder_t *d = (ref_decoder_t *)ctx;
    if (d) d->calls = 0;
}

static void ref_get_info(const void *ctx, omnia_decoder_format_t *format,
                         const char **codec_name)
{
    const ref_decoder_t *d = (const ref_decoder_t *)ctx;
    if (format && d) *format = d->format;
    if (codec_name) *codec_name = "REF";
}

static const omnia_decoder_ops_t ref_ops = {
    .abi_version = OMNIA_DECODER_ABI_VERSION,
    .name = "REF",
    .probe = ref_probe,
    .decode_chunk = ref_decode,
    .reset = ref_reset,
    .get_info = ref_get_info,
};

int main(void)
{
    /* Контроллер обязан отклонять неизвестную версию ABI. */
    assert(ref_ops.abi_version == 1U);
    assert(ref_ops.probe != NULL && ref_ops.decode_chunk != NULL);
    assert(ref_ops.reset != NULL && ref_ops.get_info != NULL);
    assert(strcmp(ref_ops.name, "REF") == 0);

    /* probe: сигнатура контейнера, не MIME. */
    const uint8_t sig_ok[] = {'R', 1, 2, 3};
    const uint8_t sig_bad[] = {'X', 1, 2, 3};
    assert(ref_ops.probe(sig_ok, sizeof(sig_ok)));
    assert(!ref_ops.probe(sig_bad, sizeof(sig_bad)));

    ref_decoder_t dec;
    memset(&dec, 0, sizeof(dec));
    omnia_decoder_format_t fmt;
    memset(&fmt, 0, sizeof(fmt));

    /* Поток: FORMAT_CHANGED (контроллер перенастраивает sink) → NEED_INPUT
     * (вход пуст, без прогресса) → decode → NEED_INPUT/NEED_OUTPUT. */
    size_t consumed = 123, produced = 456;
    assert(ref_ops.decode_chunk(&dec, NULL, 0, &consumed, NULL, 0, &produced, &fmt)
           == OMNIA_DECODER_FORMAT_CHANGED);
    assert(fmt.sample_rate_hz == 48000U && fmt.channels == 2U &&
           fmt.valid_bits == 24U && fmt.layout == OMNIA_DECODER_PCM_S32_24);

    assert(ref_ops.decode_chunk(&dec, NULL, 0, &consumed, NULL, 0, &produced, &fmt)
           == OMNIA_DECODER_NEED_INPUT);
    assert(consumed == 0 && produced == 0);

    int32_t pcm[16];
    assert(ref_ops.decode_chunk(&dec, sig_ok, sizeof(sig_ok), &consumed,
                                pcm, 8, &produced, &fmt) == OMNIA_DECODER_NEED_INPUT);
    assert(consumed == sizeof(sig_ok) && produced == sizeof(sig_ok));
    /* 24-bit aligned: старшие 24 бита несут данные, младшие 8 — нулевые. */
    for (size_t i = 0; i < sizeof(sig_ok) * 2U; ++i)
        assert((pcm[i] & 0xFF) == 0);

    /* NEED_OUTPUT: выход заблокирован — без прогресса, контроллер забирает PCM. */
    dec.fail_after = 0;
    assert(ref_ops.decode_chunk(&dec, sig_ok, sizeof(sig_ok), &consumed,
                                pcm, 0, &produced, &fmt) == OMNIA_DECODER_NEED_OUTPUT);
    assert(consumed == 0 && produced == 0);

    /* EOF (позиционная граница сегмента) и ERROR + reset(). */
    dec.eof_after = 1;
    dec.calls = 0;
    assert(ref_ops.decode_chunk(&dec, sig_ok, sizeof(sig_ok), &consumed,
                                pcm, 8, &produced, &fmt) == OMNIA_DECODER_EOF);
    dec.eof_after = 0;
    dec.fail_after = 1;
    dec.calls = 0;
    assert(ref_ops.decode_chunk(&dec, sig_ok, sizeof(sig_ok), &consumed,
                                pcm, 8, &produced, &fmt) == OMNIA_DECODER_ERROR);
    ref_ops.reset(&dec);
    assert(dec.calls == 0);

    /* get_info отдаёт актуальный формат контроллеру. */
    omnia_decoder_format_t info;
    memset(&info, 0, sizeof(info));
    const char *codec = NULL;
    ref_ops.get_info(&dec, &info, &codec);
    assert(codec != NULL && strcmp(codec, "REF") == 0);

    /* Второй плагин (будущий AAC/FLAC) вписывается в тот же ops-таблицой: */
    static const omnia_decoder_ops_t another = {
        .abi_version = OMNIA_DECODER_ABI_VERSION,
        .name = "FLAC",
        .probe = NULL,               /* probe опционален */
        .decode_chunk = ref_decode,
        .reset = ref_reset,
        .get_info = ref_get_info,
    };
    assert(another.abi_version == ref_ops.abi_version);
    assert(another.probe == NULL);   /* контроллер не обязан требовать probe */

    puts("[OK] decoder ABI v1: probe/format-changed/need-input/need-output/EOF/ERROR/reset, 24-bit aligned");
    return 0;
}
