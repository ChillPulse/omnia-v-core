/*
 * omnia_opus_decoder.cpp — push-ABI плагин Ogg Opus (RFC 7845 / RFC 6716)
 * поверх потокового micro_ogg::OggDemuxer и фиксированно-точечного
 * вендора opus_decoder (SILK + CELT + Hybrid, BSD-3-Clause).
 *
 * Память:
 *  - рабочие буферы декодера, сборщик пакетов OggDemuxer, буфер пакета и
 *    выходной int16 PCM размещаются СТРОГО в Octal PSRAM (ps_malloc /
 *    EXT_RAM_BSS_ATTR), без выделений во внутренней SRAM;
 *  - на reset() (смена станции / Stop) PSRAM-буферы освобождаются;
 *  - на границе логического сегмента OggS (EOS / mid-stream BOS) выполняется
 *    мягкий сброс без освобождения буферов и без возврата OMNIA_DECODER_EOF,
 *    чтобы смена трека в живом Icecast-потоке шла бесшовно в той же HTTP-сессии.
 */
#include "omnia_decoder_plugins.h"

#include <cstring>
#include <new>

#include "../third_party/psram_compat.hpp"
#include "../third_party/micro_flac/micro_ogg/ogg_demuxer.h"
#include "../third_party/opus_decoder/opus_decoder.h"

namespace {

/* Максимум одного Opus-кадра: 120 мс @ 48 кГц = 5760 фреймов (стерео = 22.5 КиБ). */
constexpr size_t kOpusMaxFrameSamples = 5760U;
/* Копия текущего аудио-пакета (нужна для multi-frame TOC codes 1/2/3). */
constexpr size_t kOpusMaxPacketBytes = 16384U;
/* Верхняя граница буфера сборки Ogg-пакетов (обложки > 64 КиБ пропускаются). */
constexpr size_t kOpusMaxOggPacketBytes = 65536U;
constexpr uint32_t kOpusOutputRateHz = 48000U;

EXT_RAM_BSS_ATTR alignas(micro_ogg::OggDemuxer) uint8_t g_ogg_storage[sizeof(micro_ogg::OggDemuxer)];
EXT_RAM_BSS_ATTR int16_t g_pcm16[kOpusMaxFrameSamples * 2U];
EXT_RAM_BSS_ATTR uint8_t g_pkt_buf[kOpusMaxPacketBytes];

bool g_ogg_init = false;
bool g_buffers_ready = false;
bool g_header_ready = false;
bool g_format_sent = false;
uint8_t g_channels = 2U;
uint16_t g_pre_skip = 0U;

size_t g_pkt_len = 0U;
size_t g_pkt_pos = 0U;
bool g_pkt_eos = false;

size_t g_pending_off = 0U;
size_t g_pending_frames = 0U;
uint8_t g_pending_ch = 2U;

omnia_decoder_format_t g_format = {0, 0, 0, OMNIA_DECODER_PCM_S32_16, 0};

micro_ogg::OggDemuxer *ogg_ptr()
{
    return reinterpret_cast<micro_ogg::OggDemuxer *>(g_ogg_storage);
}

void ensure_ogg()
{
    if (g_ogg_init) return;
    micro_ogg::OggDemuxerConfig cfg;
    cfg.min_buffer_size = 2048U;
    cfg.max_buffer_size = kOpusMaxOggPacketBytes;
    cfg.enable_crc = false;
    cfg.relaxed_stream_checks = true;
    cfg.alloc = ps_malloc;
    cfg.realloc = ps_realloc;
    cfg.free = ps_free;
    new (g_ogg_storage) micro_ogg::OggDemuxer(cfg);
    g_ogg_init = true;
}

void destroy_ogg()
{
    if (!g_ogg_init) return;
    ogg_ptr()->~OggDemuxer();
    g_ogg_init = false;
}

bool ensure_buffers()
{
    if (g_buffers_ready) return true;
    if (!OPUSDecoder_AllocateBuffers()) {
        OPUSDecoder_FreeBuffers();
        return false;
    }
    g_buffers_ready = true;
    return true;
}

void soft_reset_logical_stream()
{
    g_header_ready = false;
    g_pre_skip = 0U;
    g_pkt_len = 0U;
    g_pkt_pos = 0U;
    g_pkt_eos = false;
    OPUSResetPacketState();
    if (g_ogg_init) ogg_ptr()->reset();
}

bool is_other_ogg_codec_bos(const uint8_t *data, size_t len)
{
    if (len >= 5U && data[0] == 0x7FU && std::memcmp(data + 1, "FLAC", 4) == 0) return true;
    if (len >= 4U && std::memcmp(data, "fLaC", 4) == 0) return true;
    if (len >= 7U && data[0] == 0x01U && std::memcmp(data + 1, "vorbis", 6) == 0) return true;
    return false;
}

size_t scan_oggs(const uint8_t *in, size_t len, size_t start)
{
    for (size_t i = start; i + 4U <= len; ++i) {
        if (in[i] == 'O' && in[i + 1] == 'g' && in[i + 2] == 'g' && in[i + 3] == 'S') {
            return i;
        }
    }
    return len;
}

/* Выгружает накопленные int16-фреймы в 24/32-бит int32 PCM (<< 16). */
size_t flush_pending(int32_t *out, size_t out_frames)
{
    if (g_pending_frames == 0U || !out || out_frames == 0U) return 0U;
    const size_t take = (g_pending_frames < out_frames) ? g_pending_frames : out_frames;
    const size_t ch = (g_pending_ch == 1U) ? 1U : 2U;
    const int16_t *src = g_pcm16 + g_pending_off * ch;
    for (size_t i = 0U; i < take * ch; ++i) {
        out[i] = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(src[i])) << 16);
    }
    g_pending_off += take;
    g_pending_frames -= take;
    if (g_pending_frames == 0U) g_pending_off = 0U;
    return take;
}

bool decode_next_packet_frame()
{
    if (g_pkt_pos >= g_pkt_len && OPUSGetFrameCount() == 0U) return false;
    if (!g_header_ready || !g_buffers_ready) {
        g_pkt_pos = g_pkt_len;
        OPUSResetPacketState();
        return false;
    }

    int32_t left = static_cast<int32_t>(g_pkt_len - g_pkt_pos);
    const int32_t before = left;
    const uint32_t seg_len = (OPUSGetFrameCount() > 0U) ? 0U : static_cast<uint32_t>(left);
    if (OPUSGetFrameCount() == 0U && seg_len == 0U) {
        g_pkt_pos = g_pkt_len;
        return false;
    }
    const int32_t ret = opusDecodePage3(g_pkt_buf + g_pkt_pos, &left, seg_len, g_pcm16);
    if (ret < 0 || left < 0 || left > before) {
        /* Повреждённый кадр: терпимо сбрасываем остаток пакета и ждём следующий. */
        OPUSResetPacketState();
        g_pkt_pos = g_pkt_len;
        return false;
    }
    const size_t used = static_cast<size_t>(before - left);
    g_pkt_pos += used;

    uint16_t frames = OPUSGetOutputSamps();
    if (frames > kOpusMaxFrameSamples) frames = static_cast<uint16_t>(kOpusMaxFrameSamples);

    if (OPUSGetFrameCount() == 0U || (used == 0U && frames == 0U)) {
        g_pkt_pos = g_pkt_len;
        OPUSResetPacketState();
    }

    size_t skip = 0U;
    if (g_pre_skip > 0U && frames > 0U) {
        skip = (g_pre_skip < frames) ? g_pre_skip : frames;
        g_pre_skip = static_cast<uint16_t>(g_pre_skip - skip);
    }
    if (frames > skip) {
        g_pending_off = skip;
        g_pending_frames = static_cast<size_t>(frames) - skip;
        g_pending_ch = g_channels;
        return true;
    }
    return false;
}

bool omnia_opus_probe(const uint8_t *data, size_t len)
{
    if (!data || len < 12U) return false;
    if (data[0] != 'O' || data[1] != 'g' || data[2] != 'g' || data[3] != 'S') return false;
    const size_t lim = (len < 512U) ? len : 512U;
    for (size_t i = 4U; i + 8U <= lim; ++i) {
        if (std::memcmp(data + i, "OpusHead", 8) == 0) return true;
    }
    return false;
}

void omnia_opus_reset(void *ctx)
{
    (void)ctx;
    destroy_ogg();
    if (g_buffers_ready) {
        OPUSDecoder_FreeBuffers();
        g_buffers_ready = false;
    }
    g_header_ready = false;
    g_format_sent = false;
    g_channels = 2U;
    g_pre_skip = 0U;
    g_pkt_len = 0U;
    g_pkt_pos = 0U;
    g_pkt_eos = false;
    g_pending_off = 0U;
    g_pending_frames = 0U;
    g_pending_ch = 2U;
    std::memset(&g_format, 0, sizeof(g_format));
}

omnia_decoder_result_t omnia_opus_decode(void *ctx,
                                         const uint8_t *in, size_t in_len,
                                         size_t *consumed,
                                         int32_t *out, size_t out_frames,
                                         size_t *produced,
                                         omnia_decoder_format_t *format)
{
    (void)ctx;
    if (!consumed || !produced || !format) return OMNIA_DECODER_ERROR;
    *consumed = 0U;
    *produced = 0U;
    if (in_len > 0U && !in) return OMNIA_DECODER_ERROR;

    /* 1. Отдаём остаток уже декодированного PCM. */
    if (g_pending_frames > 0U) {
        const size_t got = flush_pending(out, out_frames);
        *produced = got;
        if (got == 0U) return OMNIA_DECODER_NEED_OUTPUT;
        return OMNIA_DECODER_NEED_OUTPUT;
    }

    /* 2. Додекодируем следующий под-кадр multi-frame Opus-пакета (TOC codes 1..3). */
    while (g_pkt_pos < g_pkt_len || OPUSGetFrameCount() > 0U) {
        if (decode_next_packet_frame()) {
            const size_t got = flush_pending(out, out_frames);
            *produced = got;
            return OMNIA_DECODER_NEED_OUTPUT;
        }
    }
    if (g_pkt_eos) {
        soft_reset_logical_stream();
    }

    if (in_len == 0U) return OMNIA_DECODER_NEED_INPUT;

    ensure_ogg();
    if (!ensure_buffers()) return OMNIA_DECODER_ERROR;

    size_t pos = 0U;
    while (pos < in_len) {
        const micro_ogg::OggDemuxState st = ogg_ptr()->get_next_packet(in + pos, in_len - pos);

        if (st.result == micro_ogg::OGG_NEED_MORE_DATA) {
            pos += st.bytes_consumed;
            *consumed = pos;
            return OMNIA_DECODER_NEED_INPUT;
        }
        if (st.result == micro_ogg::OGG_PACKET_SKIPPED) {
            /* Слишком большой пакет (например, OpusTags с обложкой > 64 КиБ). */
            pos += st.bytes_consumed;
            if (st.bytes_consumed == 0U) {
                const size_t next = scan_oggs(in, in_len, pos + 1U);
                pos = (next < in_len) ? next : in_len;
                ogg_ptr()->reset();
            }
            continue;
        }
        if (st.result == micro_ogg::OGG_ALLOCATION_FAILED) {
            *consumed = pos;
            return OMNIA_DECODER_ERROR;
        }
        if (st.result != micro_ogg::OGG_OK) {
            /* Граница сцепленного потока или рассинхрон: ищем следующий OggS. */
            if (st.bytes_consumed > 0U) {
                pos += st.bytes_consumed;
            } else {
                const size_t next = scan_oggs(in, in_len, pos + 1U);
                pos = (next < in_len) ? next : (in_len > pos + 3U ? in_len - 3U : pos);
            }
            ogg_ptr()->reset();
            OPUSResetPacketState();
            if (pos >= in_len || (st.bytes_consumed == 0U && in_len - pos < 4U)) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        const micro_ogg::OggPacket &pkt = st.packet;

        /* Смена кодека внутри Ogg-контейнера на границе BOS: отдаём управление
         * контроллеру без сдвига consumed (только если пакет в начале окна). */
        if ((pkt.is_bos || !g_header_ready) && pkt.data &&
            is_other_ogg_codec_bos(pkt.data, pkt.length)) {
            ogg_ptr()->reset();
            if (pos == 0U) {
                *consumed = 0U;
                return OMNIA_DECODER_EOF;
            }
            *consumed = pos;
            return OMNIA_DECODER_NEED_INPUT;
        }

        pos += st.bytes_consumed;
        *consumed = pos;

        if (!pkt.data || pkt.length == 0U) {
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        /* Идентификационный заголовок OpusHead (RFC 7845 §5.1). */
        if (pkt.length >= 19U && std::memcmp(pkt.data, "OpusHead", 8) == 0) {
            const uint8_t version = pkt.data[8];
            const uint8_t ch = pkt.data[9];
            const uint8_t map = pkt.data[18];
            if ((version & 0xF0U) != 0U || ch < 1U || ch > 2U || map > 1U) {
                return OMNIA_DECODER_ERROR;
            }
            const size_t copy_n = (pkt.length <= kOpusMaxPacketBytes) ? pkt.length : kOpusMaxPacketBytes;
            std::memcpy(g_pkt_buf, pkt.data, copy_n);
            OPUSResetPacketState();
            if (parseOpusHead(g_pkt_buf, static_cast<int32_t>(copy_n)) != 1) {
                return OMNIA_DECODER_ERROR;
            }
            g_channels = ch;
            g_pre_skip = static_cast<uint16_t>(pkt.data[10] | (static_cast<uint16_t>(pkt.data[11]) << 8));
            g_header_ready = true;
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            if (!g_format_sent || format->sample_rate_hz != kOpusOutputRateHz ||
                format->channels != ch || format->valid_bits != 16U) {
                format->sample_rate_hz = kOpusOutputRateHz;
                format->channels = ch;
                format->valid_bits = 16U;
                format->layout = OMNIA_DECODER_PCM_S32_16;
                format->max_output_frames = static_cast<uint32_t>(out_frames);
                g_format = *format;
                g_format_sent = true;
                return OMNIA_DECODER_FORMAT_CHANGED;
            }
            continue;
        }

        /* Комментарии OpusTags — пропускаем без разбора обложек. */
        if (pkt.length >= 8U && std::memcmp(pkt.data, "OpusTags", 8) == 0) {
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        /* Неизвестный BOS-пакет: ждём корректный OpusHead. */
        if (pkt.is_bos) {
            g_header_ready = false;
            OPUSResetPacketState();
            continue;
        }

        if (!g_header_ready || pkt.length > kOpusMaxPacketBytes) {
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        std::memcpy(g_pkt_buf, pkt.data, pkt.length);
        g_pkt_len = pkt.length;
        g_pkt_pos = 0U;
        g_pkt_eos = pkt.is_eos;
        OPUSResetPacketState();

        while (g_pkt_pos < g_pkt_len || OPUSGetFrameCount() > 0U) {
            if (decode_next_packet_frame()) {
                const size_t got = flush_pending(out, out_frames);
                *produced = got;
                return OMNIA_DECODER_NEED_OUTPUT;
            }
        }
        if (g_pkt_eos) {
            soft_reset_logical_stream();
            return OMNIA_DECODER_NEED_INPUT;
        }
    }

    *consumed = pos;
    return OMNIA_DECODER_NEED_INPUT;
}

void omnia_opus_get_info(const void *ctx, omnia_decoder_format_t *format,
                         const char **codec_name)
{
    (void)ctx;
    if (format) *format = g_format;
    if (codec_name) *codec_name = "OPUS";
}

const omnia_decoder_ops_t kOpusOps = {
    OMNIA_DECODER_ABI_VERSION,
    "OPUS",
    omnia_opus_probe,
    omnia_opus_decode,
    omnia_opus_reset,
    omnia_opus_get_info
};

} /* namespace */

extern "C" const omnia_decoder_ops_t *omnia_opus_ops(void)
{
    return &kOpusOps;
}
