/*
 * omnia_aac_decoder.cpp — AAC/HE-AAC-плагин контроллера радио
 * (Stage-2, §5.1a). Обёртка над vendored libfaad2 (GPLv2).
 *
 * ADTS-потоки (audio/aac, audio/aacp):
 *   — NeAACDecInit читает частоту/каналы из ADTS-заголовка, implicit-SBR
 *     удваивает Fs (22,05→44,1; 24→48) — как требует спека;
 *   — истина по КАДРУ: NeAACDecFrameInfo.samplerate/channels (SBR/PS
 *     учитывается сам); параметры кадра отличаются от формата →
 *     FORMAT_CHANGED, PCM кадра сохраняется в g_pcm16 и выдаётся
 *     повторным вызовом (контракт ABI «перенастрой sink, затем повтори»);
 *   — 16 бит → OMNIA_DECODER_PCM_S32_16 (value << 16);
 *   — битые кадры/лишний мусор пропускаем по синхронизации (терпимо);
 *   — МНОГОКАНАЛЬНОСТЬ (5.1/7.1 AAC из HLS Surround): вендорный FAAD2 при
 *     conf->downMatrix = 1 отдаёт 2ch с ТИШИНОЙ (стенд: Soma FM Groove
 *     Salad Surround — PCM копится, peak ~= 1), поэтому даунмикс делаем
 *     САМИ: conf->downMatrix = 0 -> фактические fi.channels (до 8) ->
 *     явный downmix в стерео с clamp (см. aac_downmix_inplace).
 *
 * Состояние: один декодер на задачу (ctx не используется), все вызовы —
 * из radio_decoder_task, блокировки не нужны.
 */
#include "omnia_decoder_plugins.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_log.h"
#define OMNIA_AAC_EXT_BSS EXT_RAM_BSS_ATTR
#define OMNIA_AAC_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#else
#include <stdio.h>
#define OMNIA_AAC_EXT_BSS
/* Хост-тесты: одна строка старта декодера уходит в stderr CI. */
#define OMNIA_AAC_LOGI(tag, fmt, ...) \
    fprintf(stderr, "[I][%s] " fmt "\n", tag, ##__VA_ARGS__)
#endif

#include "../third_party/faad2/neaacdec.h"

namespace {

NeAACDecHandle g_h = nullptr;
bool g_inited = false;
bool g_start_logged = false;   /* однократный ESP_LOGI старта декодера */
/* Кадр, сохранённый под FORMAT_CHANGED (int16 interleaved, ≤2048 фреймов).
 * Вместимость под СЫРОЙ многоканальный кадр до downmix: 8 ch × 2048 сэмплов
 * (HE-AAC SBR ×2) = 16384 int16 = 32 КиБ. Не-DMA буфер вынесен в Octal
 * PSRAM BSS (EXT_RAM_BSS_ATTR), внутреннюю SRAM не тратит. */
OMNIA_AAC_EXT_BSS int16_t g_pcm16[16384];
uint32_t g_pending_frames = 0;
omnia_decoder_format_t g_format;

bool adts_sync_at(const uint8_t *p, size_t n)
{
    return n >= 2U && p[0] == 0xFFU && (p[1] & 0xF0U) == 0xF0U &&
           (p[1] & 0x06U) == 0U; /* layer == 00 (AAC) */
}

size_t adts_frame_length(const uint8_t *p)
{
    if (p[0] != 0xFFU || (p[1] & 0xF0U) != 0xF0U) return 0;
    const size_t len = ((size_t)(p[3] & 0x03U) << 11) |
                       ((size_t)p[4] << 3) | ((size_t)p[5] >> 5);
    return (len >= 7U) ? len : 0;
}

/* Явный downmix многоканального кадра FAAD в стерео (in-place: стерео-запись
 * 2 ≤ ch никогда не наезжает на ещё не прочитанные сэмплы).
 * Раскладка FAAD (create_channel_config, ISO/IEC 14496-3):
 *   3..6 = C, L, R, [Bc | Lb, Rb] [, LFE]; 7/8 = C, L, R, Ls, Rs, Lb, Rb
 *   [, LFE] — LFE в стерео НЕ суммируется.
 * L_out = L + 0.707*C + 0.707*Ls, R_out = R + 0.707*C + 0.707*Rs;
 * 0.707 ~= 23170/32768 = 1/sqrt(2); клип — clamp в int16. */
static int16_t aac_clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static void aac_downmix_inplace(int16_t *pcm, uint32_t frames, uint32_t ch)
{
    const int32_t kC = 23170;   /* 0.707 * 32768 */
    for (uint32_t i = 0; i < frames; ++i) {
        const int32_t c = pcm[i * ch + 0];
        const int32_t l = pcm[i * ch + 1];
        const int32_t r = pcm[i * ch + 2];
        int32_t l_sur = 0, r_sur = 0;
        if (ch == 4U) {              /* C, L, R, Bc — задний центр в оба */
            l_sur = r_sur = pcm[i * ch + 3];
        } else if (ch == 5U || ch == 6U) {   /* Lb/Rb (LFE не используется) */
            l_sur = pcm[i * ch + 3];
            r_sur = pcm[i * ch + 4];
        } else if (ch >= 7U) {       /* Ls/Rs + Lb/Rb (LFE не используется) */
            l_sur = pcm[i * ch + 3] + pcm[i * ch + 5];
            r_sur = pcm[i * ch + 4] + pcm[i * ch + 6];
        }
        /* ch == 3 (C, L, R): без сабвуров. Переполнение не выходит:
         * |l_sur| <= 65534 -> x23170 <= 1.5e9 < INT32_MAX. */
        pcm[i * 2 + 0] = aac_clamp16(l + (c * kC >> 15) + (l_sur * kC >> 15));
        pcm[i * 2 + 1] = aac_clamp16(r + (c * kC >> 15) + (r_sur * kC >> 15));
    }
}

void ensure_handle()
{
    if (!g_h) g_h = NeAACDecOpen();
    if (g_h) {
        /* Омнивородный HLS:5.1/7.1 AAC (channelConfiguration 6/7) обязан
         * звучать в стерео-тракте. Встроенный даунмикс FAAD2
         * (conf->downMatrix = 1) на этом потоке отдаёт 2ch с ТИШИНОЙ
         * (пик ~= 1) — downMatrix выключен, сводим сами по фактическим
         * fi.channels (см. aac_downmix_inplace). defObjectType = AAC LC (2)
         * — базовый профиль потока; конфиг — ДО Init. */
        NeAACDecConfigurationPtr conf = NeAACDecGetCurrentConfiguration(g_h);
        if (conf) {
            conf->downMatrix = 0;
            conf->defObjectType = 2; /* LC */
            (void)NeAACDecSetConfiguration(g_h, conf);
        }
    }
}

} // namespace

extern "C" {

static bool omnia_aac_probe(const uint8_t *data, size_t len)
{
    return adts_sync_at(data, len);
}

static void omnia_aac_reset(void *ctx)
{
    (void)ctx;
    if (g_h) {
        NeAACDecClose(g_h);
        g_h = nullptr;
    }
    g_inited = false;
    g_start_logged = false;   /* новая сессия — лог старта снова допустим */
    g_pending_frames = 0;
    memset(&g_format, 0, sizeof(g_format));
}

static omnia_decoder_result_t omnia_aac_decode_chunk(void *ctx,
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

    /* Кадр под FORMAT_CHANGED: контроллер перенастроил sink и повторил. */
    if (g_pending_frames > 0U) {
        if (out_frames == 0U || !out) return OMNIA_DECODER_NEED_OUTPUT;
        const uint32_t ch = (format->channels >= 1U && format->channels <= 2U)
                                ? format->channels
                                : 1U;
        const uint32_t frames = g_pending_frames;
        for (uint32_t i = 0; i < frames * ch; ++i)
            out[i] = (int32_t)g_pcm16[i] << 16;
        g_pending_frames = 0;
        *produced = frames;
        return OMNIA_DECODER_NEED_OUTPUT;
    }

    if (in_len < 7U) return OMNIA_DECODER_NEED_INPUT;

    /* Терпимый поиск ADTS-синхронизации (0xFF 0xFx, layer == 00). */
    size_t pos = 0;
    while (pos + 2U <= in_len && !adts_sync_at(in + pos, in_len - pos)) ++pos;
    if (pos + 7U > in_len) {
        *consumed = pos; /* мусор до конца окна — съедаем, ждём свежих */
        return OMNIA_DECODER_NEED_INPUT;
    }
    if (pos > 0U) {
        *consumed = pos; /* сначала избавляемся от мусора отдельным проходом */
        return OMNIA_DECODER_NEED_INPUT;
    }

    const size_t flen = adts_frame_length(in);
    if (flen == 0U) {
        *consumed = 1; /* ложный синхр — шаг на байт, прогресс гарантирован */
        return OMNIA_DECODER_NEED_INPUT;
    }
    if (in_len < flen) return OMNIA_DECODER_NEED_INPUT; /* кадр не дочитан */

    ensure_handle();
    if (!g_h) return OMNIA_DECODER_ERROR;

    if (!g_inited) {
        uint32_t rate = 0;
        unsigned char ch = 0;
        const long err = NeAACDecInit(g_h, const_cast<uint8_t *>(in), (uint32_t)in_len,
                                      &rate, &ch);
        if (err != 0 || rate == 0U) {
            *consumed = 7; /* заголовок не разобрался — пропускаем его */
            return OMNIA_DECODER_NEED_INPUT;
        }
        g_inited = true;
    }

    void *buf = g_pcm16;
    NeAACDecFrameInfo fi;
    memset(&fi, 0, sizeof(fi));
    NeAACDecDecode2(g_h, &fi, const_cast<uint8_t *>(in), (uint32_t)in_len, &buf,
                    (uint32_t)sizeof(g_pcm16));
    const size_t used = (fi.bytesconsumed > 0U) ? (size_t)fi.bytesconsumed : flen;
    *consumed = used;

    if (fi.error != 0U || fi.samples == 0U || buf == NULL) {
        /* Битый кадр: пропускаем по границе ADTS (терпимо, как у MP3). */
        return OMNIA_DECODER_NEED_INPUT;
    }
    const uint32_t ch = fi.channels;
    const uint32_t rate = fi.samplerate;
    if (ch < 1U || ch > 8U || rate == 0U) {
        return OMNIA_DECODER_ERROR; /* >8 каналов/неизвестный поток */
    }
    const uint32_t frames = fi.samples / ch;
    if (frames == 0U || frames > 2048U) return OMNIA_DECODER_NEED_INPUT;
    if (out_frames == 0U || !out) return OMNIA_DECODER_NEED_OUTPUT;

    /* Многоканальный кадр (5.1/7.1) → стерео ДО format/pending: g_pcm16
     * всегда хранит ровно то, что уйдёт контроллеру. */
    uint32_t out_ch = ch;
    if (ch > 2U) {
        aac_downmix_inplace(g_pcm16, frames, ch);
        out_ch = 2U;
    }

    /* Однократный лог старта: фактические каналы кадра, состояние
     * conf->downMatrix и пик первого НЕНУЛЕВОГО кадра — со стенда
     * (Soma FM Surround) видно, чем реально пришёл поток. */
    if (!g_start_logged) {
        int32_t peak = 0;
        for (uint32_t i = 0; i < frames * out_ch; ++i) {
            int32_t v = g_pcm16[i];
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        if (peak > 0) {
            NeAACDecConfigurationPtr conf = NeAACDecGetCurrentConfiguration(g_h);
            OMNIA_AAC_LOGI("omnia_aac",
                           "AAC start: frameInfo.channels=%u downMatrix=%d "
                           "peak=%ld (%u frames, %u Hz)",
                           (unsigned)ch, conf ? (int)conf->downMatrix : -1,
                           (long)peak, (unsigned)frames, (unsigned)rate);
            g_start_logged = true;
        }
    }

    /* Смена параметров (в т.ч. первый кадр): сохраняем PCM и отдаём
     * FORMAT_CHANGED — контроллер перенастроит sink и повторит вызов. */
    if (format->sample_rate_hz != rate || format->channels != out_ch ||
        format->valid_bits != 16U) {
        format->sample_rate_hz = rate;
        format->channels = (uint16_t)out_ch;
        format->valid_bits = 16U;
        format->layout = OMNIA_DECODER_PCM_S32_16;
        format->max_output_frames = (uint32_t)out_frames;
        g_format = *format;
        g_pending_frames = frames;
        return OMNIA_DECODER_FORMAT_CHANGED;
    }

    for (uint32_t i = 0; i < frames * out_ch; ++i)
        out[i] = (int32_t)g_pcm16[i] << 16;
    *produced = frames;
    return OMNIA_DECODER_NEED_OUTPUT;
}

static void omnia_aac_get_info(const void *ctx, omnia_decoder_format_t *format,
                               const char **codec_name)
{
    (void)ctx;
    if (format) *format = g_format;
    if (codec_name) *codec_name = "AAC";
}

static const omnia_decoder_ops_t g_aac_ops_table = {
    .abi_version = OMNIA_DECODER_ABI_VERSION,
    .name = "AAC",
    .probe = omnia_aac_probe,
    .decode_chunk = omnia_aac_decode_chunk,
    .reset = omnia_aac_reset,
    .get_info = omnia_aac_get_info,
};

} // extern "C"

extern "C" const omnia_decoder_ops_t *omnia_aac_ops(void)
{
    return &g_aac_ops_table;
}
