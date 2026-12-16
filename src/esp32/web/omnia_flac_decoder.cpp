/*
 * omnia_flac_decoder.cpp — FLAC-плагин контроллера радио (Stage-2, §5.1a).
 *
 * Обёртка над vendored micro_flac (Apache-2.0): native fLaC и Ogg-FLAC,
 * 16/24 бит. Интеграция с omnia_decoder_ops_t (ABI v1):
 *   — после HEADER_READY заполняется format (Fs/channels/valid_bits/layout)
 *     и отдаётся FORMAT_CHANGED — контроллер перенастраивает sink;
 *   — 24 бита → OMNIA_DECODER_PCM_S32_24 (LSB по биту 8), 16 бит →
 *     OMNIA_DECODER_PCM_S32_16 (как у minimp3);
 *   — ошибки ДО заголовка фатальны (ERROR → fail_stream), ошибки кадра
 *     ПОСЛЕ заголовка терпимы: выравниваемся к байту-синхронизации
 *     (0xFF & 0xF8 == 0xF8) и продолжаем — как толерантный MP3-путь.
 *
 * Состояние: один статический декодер на задачу (сессии не пересекаются),
 * ctx в вызовах не используется (контроллер передаёт NULL). reset()
 * вызывается при смене поколения. Все вызовы — из radio_decoder_task,
 * блокировки не нужны.
 */
#include "omnia_decoder_plugins.h"

#include <string.h>

#include "../third_party/micro_flac/flac_decoder.h"

namespace {

using micro_flac::FLACDecoder;
using micro_flac::FLACDecoderResult;

FLACDecoder g_flac;          /* состояние сессии (560 байт + куча) */
bool g_header_ready = false;
bool g_is_ogg = false;       /* контейнер Ogg-FLAC (resync по OggS, не 0xFFF8) */
omnia_decoder_format_t g_format; /* актуальный формат сессии */

/* Следующая точка синхронизации кадра FLAC: 0xFF, затем 111110x0
 * (reserved-бит обязан быть 0 — та же проверка, что у decode_frame). */
size_t flac_sync_scan(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i + 1 < n; ++i) {
        if (b[i] == 0xFFU && (b[i + 1] & 0xFEU) == 0xF8U) return i;
    }
    return n;
}

/* Следующая страница OggS (для resync в Ogg-FLAC без прыжка мимо BOS/EOS). */
size_t ogg_sync_scan(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i + 3 < n; ++i) {
        if (b[i] == 'O' && b[i + 1] == 'g' && b[i + 2] == 'g' && b[i + 3] == 'S') {
            return i;
        }
    }
    return n;
}

} // namespace

extern "C" {

static bool omnia_flac_probe(const uint8_t *data, size_t len)
{
    if (len < 4U) return false;
    if (data[0] == 'f' && data[1] == 'L' && data[2] == 'a' && data[3] == 'C')
        return true;
    if (data[0] == 'O' && data[1] == 'g' && data[2] == 'g' && data[3] == 'S')
        return true; /* Ogg-FLAC подтверждает первый аудиопакет (детектор) */
    return false;
}

static void omnia_flac_reset(void *ctx)
{
    (void)ctx;
    g_flac.reset();
    g_header_ready = false;
    g_is_ogg = false;
    memset(&g_format, 0, sizeof(g_format));
}

static omnia_decoder_result_t omnia_flac_decode_chunk(void *ctx,
                                                      const uint8_t *in,
                                                      size_t in_len,
                                                      size_t *consumed,
                                                      int32_t *out,
                                                      size_t out_frames,
                                                      size_t *produced,
                                                      omnia_decoder_format_t *format)
{
    (void)ctx;
    *consumed = 0;
    *produced = 0;
    if (!format) return OMNIA_DECODER_ERROR;
    if (in_len > 0U && !in) return OMNIA_DECODER_ERROR;
    /* При in_len == 0 вызов всё равно идёт: micro_flac дорабатывает
     * ogg_stash_ (хвост пакетов) пустым входом — иначе финальные кадры
     * сегмента потерялись бы. */

    size_t bytes = 0;
    size_t samples = 0;

    if (!g_header_ready) {
        if (!g_is_ogg && in_len >= 4U &&
            in[0] == 'O' && in[1] == 'g' && in[2] == 'g' && in[3] == 'S') {
            g_is_ogg = true;
        }
        /* До заголовка выход не нужен (output == nullptr допустим). */
        const FLACDecoderResult r =
            g_flac.decode(in, in_len, static_cast<int32_t *>(nullptr), 0, bytes, samples);
        *consumed = bytes;
        if (r == micro_flac::FLAC_DECODER_HEADER_READY) {
            const micro_flac::FLACStreamInfo &si = g_flac.get_stream_info();
            const uint32_t rate = si.sample_rate();
            const uint32_t ch = si.num_channels();
            const uint32_t bits = si.bits_per_sample();
            if (rate == 0U || ch < 1U || ch > 2U) return OMNIA_DECODER_ERROR;
            if (bits != 16U && bits != 24U) return OMNIA_DECODER_ERROR;
            if (si.max_block_size() > out_frames) return OMNIA_DECODER_ERROR;
            format->sample_rate_hz = rate;
            format->channels = (uint16_t)ch;
            format->valid_bits = (uint16_t)bits;
            format->layout = (bits == 24U) ? OMNIA_DECODER_PCM_S32_24
                                           : OMNIA_DECODER_PCM_S32_16;
            format->max_output_frames = (uint32_t)out_frames;
            g_format = *format;
            g_header_ready = true;
            return OMNIA_DECODER_FORMAT_CHANGED;
        }
        if (r == micro_flac::FLAC_DECODER_NEED_MORE_DATA) return OMNIA_DECODER_NEED_INPUT;
        if (r == micro_flac::FLAC_DECODER_END_OF_STREAM) {
            if (g_is_ogg) {
                g_flac.reset();
                g_header_ready = false;
                return OMNIA_DECODER_NEED_INPUT;
            }
            return OMNIA_DECODER_EOF;
        }
        if (r < 0) return OMNIA_DECODER_ERROR; /* фатально до заголовка */
        /* Неожиданный результат без заголовка — не крутимся на месте. */
        return OMNIA_DECODER_NEED_INPUT;
    }

    /* Режим кадров: output обязателен, объём = out_frames * channels. */
    const uint32_t ch = (format->channels >= 1U && format->channels <= 2U)
                            ? format->channels
                            : 2U;
    const size_t out_samples = out_frames * ch;
    const FLACDecoderResult r =
        g_flac.decode(in, in_len, out, out_samples, bytes, samples);
    *consumed = bytes;

    if (r == micro_flac::FLAC_DECODER_SUCCESS) {
        *produced = samples / ch;
        if (*produced > 0U) return OMNIA_DECODER_NEED_OUTPUT;
        if (bytes == 0U) {
            /* Прогресса нет: ищем границу (OggS для Ogg-FLAC, 0xFFF8 для native). */
            const size_t off = g_is_ogg ? ogg_sync_scan(in, in_len)
                                        : flac_sync_scan(in, in_len);
            if (off == 0U || off >= in_len) return OMNIA_DECODER_NEED_INPUT;
            *consumed = off;
        }
        return OMNIA_DECODER_NEED_INPUT;
    }
    if (r == micro_flac::FLAC_DECODER_NEED_MORE_DATA) return OMNIA_DECODER_NEED_INPUT;
    if (r == micro_flac::FLAC_DECODER_END_OF_STREAM) {
        if (g_is_ogg) {
            /* Живой Ogg-FLAC (например SECTOR): логический EOS между треками
             * не завершает HTTP-сессию — мягко сбрасываем декодер и ждём
             * следующую OggS-страницу (новый BOS) в том же соединении. */
            g_flac.reset();
            g_header_ready = false;
            return OMNIA_DECODER_NEED_INPUT;
        }
        return OMNIA_DECODER_EOF;
    }
    if (r == micro_flac::FLAC_DECODER_HEADER_READY) {
        /* Смена STREAMINFO на лету (редко): обновляем формат, PCM нет. */
        const micro_flac::FLACStreamInfo &si = g_flac.get_stream_info();
        if (si.sample_rate() != format->sample_rate_hz ||
            si.num_channels() != format->channels ||
            si.bits_per_sample() != format->valid_bits) {
            if (si.bits_per_sample() != 16U && si.bits_per_sample() != 24U)
                return OMNIA_DECODER_ERROR;
            format->sample_rate_hz = si.sample_rate();
            format->channels = (uint16_t)si.num_channels();
            format->valid_bits = (uint16_t)si.bits_per_sample();
            format->layout = (si.bits_per_sample() == 24U)
                                 ? OMNIA_DECODER_PCM_S32_24
                                 : OMNIA_DECODER_PCM_S32_16;
            g_format = *format;
            return OMNIA_DECODER_FORMAT_CHANGED;
        }
        return OMNIA_DECODER_NEED_INPUT;
    }

    /* Ошибки кадра после заголовка: терпимо. micro_flac не ищет sync сам
     * (ждёт выровненный вход), поэтому выравниваем ОКНО к следующей
     * точке синхронизации — иначе 5-байтовые промахи после порчи кадра
     * никогда не попадут точно на границу кадра. */
    if (r == micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL) {
        /* Размерность не сошлася — поток вне нашего лимита блока. */
        return OMNIA_DECODER_ERROR;
    }
    {
        if (g_is_ogg) {
            const size_t off = ogg_sync_scan(in, in_len);
            if (off < in_len) {
                if (off + 5U < in_len && (in[off + 5U] & 0x02U) != 0U) {
                    /* Новая логическая страница OggS BOS (сцепленный сегмент
                     * или реконнект без EOS): сбрасываем декодер, чтобы
                     * разобрать 0x7F 'F''L''A''C' + STREAMINFO заново. */
                    g_flac.reset();
                    g_header_ready = false;
                    *consumed = off;
                    return OMNIA_DECODER_NEED_INPUT;
                }
                if (off > 0U) {
                    *consumed = off;
                    return OMNIA_DECODER_NEED_INPUT;
                }
                *consumed = (bytes > 0U) ? bytes : 1U;
                return OMNIA_DECODER_NEED_INPUT;
            }
            if (bytes > 0U) *consumed = bytes;
            return OMNIA_DECODER_NEED_INPUT;
        }
        const size_t off = flac_sync_scan(in, in_len);
        if (off > 0U && off < in_len) {
            *consumed = off; /* прыжок к байту-синхронизации */
            return OMNIA_DECODER_NEED_INPUT;
        }
        if (off == 0U) {
            /* Окно уже на sync, но кадр не разобрался — сдвигаемся на то,
             * что декодер успел съесть (минимум на 1 байт — прогресс). */
            *consumed = (bytes > 0U) ? bytes : 1U;
            return OMNIA_DECODER_NEED_INPUT;
        }
        /* Sync не найден во всём окне: если декодер что-то съел — двигаемся,
         * иначе ждём свежие байты (полное окно сожжёт контроллер). */
        if (bytes > 0U) *consumed = bytes;
    }
    return OMNIA_DECODER_NEED_INPUT;
}

static void omnia_flac_get_info(const void *ctx, omnia_decoder_format_t *format,
                                const char **codec_name)
{
    (void)ctx;
    if (format) *format = g_format;
    if (codec_name) *codec_name = "FLAC";
}

static const omnia_decoder_ops_t g_flac_ops_table = {
    .abi_version = OMNIA_DECODER_ABI_VERSION,
    .name = "FLAC",
    .probe = omnia_flac_probe,
    .decode_chunk = omnia_flac_decode_chunk,
    .reset = omnia_flac_reset,
    .get_info = omnia_flac_get_info,
};

} // extern "C"

extern "C" const omnia_decoder_ops_t *omnia_flac_ops(void)
{
    return &g_flac_ops_table;
}
