/*
 * omnia_vorbis_decoder.cpp — push-ABI плагин Ogg Vorbis (Vorbis I) поверх
 * потокового micro_ogg::OggDemuxer и фиксированно-точечного вендора
 * vorbis_decoder (Tremor, BSD-3-Clause).
 *
 * Память:
 *  - кодовые книги, DSP-состояние, сборщик пакетов OggDemuxer, копия пакета
 *    и выходной int16 PCM размещаются СТРОГО в Octal PSRAM (ps_malloc /
 *    EXT_RAM_BSS_ATTR), без выделений во внутренней SRAM;
 *  - на reset() (смена станции / Stop) PSRAM-буферы освобождаются;
 *  - на границе логического сегмента OggS (EOS / mid-stream BOS) выполняется
 *    мягкий сброс заголовков (новые \x01/\x03/\x05vorbis) без возврата
 *    OMNIA_DECODER_EOF, чтобы смена трека в Icecast шла бесшовно.
 */
#include "omnia_decoder_plugins.h"

#include <cstring>
#include <new>

#include "../third_party/psram_compat.hpp"
#include "../third_party/micro_flac/micro_ogg/ogg_demuxer.h"
#include "../third_party/vorbis_decoder/vorbis_decoder.h"

namespace {

/* Максимальный блок Vorbis I: 8192 сэмплов (стерео int16 = 32 КиБ в PSRAM). */
constexpr size_t kVorbisMaxFrameSamples = 8192U;
/* Setup-заголовок с кодовыми книгами обычно 3–12 КиБ; 32 КиБ с запасом. */
constexpr size_t kVorbisMaxPacketBytes = 32768U;
/* Комментарии с обложками > 64 КиБ пропускаются OggDemuxer как SKIPPED. */
constexpr size_t kVorbisMaxOggPacketBytes = 65536U;

enum VorbisPhase : uint8_t {
    PHASE_WAIT_ID = 0,
    PHASE_WAIT_COMMENT = 1,
    PHASE_WAIT_SETUP = 2,
    PHASE_AUDIO = 3
};

EXT_RAM_BSS_ATTR alignas(micro_ogg::OggDemuxer) uint8_t g_ogg_storage[sizeof(micro_ogg::OggDemuxer)];
EXT_RAM_BSS_ATTR int16_t g_pcm16[kVorbisMaxFrameSamples * 2U];
EXT_RAM_BSS_ATTR uint8_t g_pkt_buf[kVorbisMaxPacketBytes];

bool g_ogg_init = false;
bool g_buffers_ready = false;
bool g_format_sent = false;
bool g_eos_pending = false;
VorbisPhase g_phase = PHASE_WAIT_ID;
uint8_t g_channels = 2U;
uint32_t g_sample_rate = 0U;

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
    cfg.max_buffer_size = kVorbisMaxOggPacketBytes;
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
    if (!VORBISDecoder_AllocateBuffers()) {
        VORBISDecoder_FreeBuffers();
        return false;
    }
    g_buffers_ready = true;
    return true;
}

void soft_reset_logical_stream()
{
    if (g_buffers_ready) {
        VORBISsetDefaults();
        VORBISDecoder_ClearBuffers();
    }
    g_phase = PHASE_WAIT_ID;
    g_eos_pending = false;
    if (g_ogg_init) ogg_ptr()->reset();
}

bool is_other_ogg_codec_bos(const uint8_t *data, size_t len)
{
    if (len >= 5U && data[0] == 0x7FU && std::memcmp(data + 1, "FLAC", 4) == 0) return true;
    if (len >= 4U && std::memcmp(data, "fLaC", 4) == 0) return true;
    if (len >= 8U && std::memcmp(data, "OpusHead", 8) == 0) return true;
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

bool omnia_vorbis_probe(const uint8_t *data, size_t len)
{
    if (!data || len < 11U) return false;
    if (data[0] != 'O' || data[1] != 'g' || data[2] != 'g' || data[3] != 'S') return false;
    const size_t lim = (len < 512U) ? len : 512U;
    for (size_t i = 4U; i + 7U <= lim; ++i) {
        if (data[i] == 0x01U && std::memcmp(data + i + 1, "vorbis", 6) == 0) return true;
    }
    return false;
}

void omnia_vorbis_reset(void *ctx)
{
    (void)ctx;
    destroy_ogg();
    if (g_buffers_ready) {
        VORBISDecoder_FreeBuffers();
        g_buffers_ready = false;
    }
    g_phase = PHASE_WAIT_ID;
    g_format_sent = false;
    g_eos_pending = false;
    g_channels = 2U;
    g_sample_rate = 0U;
    g_pending_off = 0U;
    g_pending_frames = 0U;
    g_pending_ch = 2U;
    std::memset(&g_format, 0, sizeof(g_format));
}

omnia_decoder_result_t omnia_vorbis_decode(void *ctx,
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

    if (g_pending_frames > 0U) {
        const size_t got = flush_pending(out, out_frames);
        *produced = got;
        return OMNIA_DECODER_NEED_OUTPUT;
    }
    if (g_eos_pending) {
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
            /* Большой пакет комментариев (обложка > 64 КиБ): переходим к setup. */
            pos += st.bytes_consumed;
            if (g_phase == PHASE_WAIT_COMMENT) g_phase = PHASE_WAIT_SETUP;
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
            if (st.bytes_consumed > 0U) {
                pos += st.bytes_consumed;
            } else {
                const size_t next = scan_oggs(in, in_len, pos + 1U);
                pos = (next < in_len) ? next : (in_len > pos + 3U ? in_len - 3U : pos);
            }
            ogg_ptr()->reset();
            if (pos >= in_len || (st.bytes_consumed == 0U && in_len - pos < 4U)) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        const micro_ogg::OggPacket &pkt = st.packet;

        if ((pkt.is_bos || g_phase == PHASE_WAIT_ID) && pkt.data &&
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

        /* 1. Identification header (\x01vorbis) — начало сегмента или BOS. */
        if (pkt.length >= 30U && pkt.data[0] == 0x01U &&
            std::memcmp(pkt.data + 1, "vorbis", 6) == 0) {
            const size_t copy_n = (pkt.length <= kVorbisMaxPacketBytes)
                                      ? pkt.length : kVorbisMaxPacketBytes;
            std::memcpy(g_pkt_buf, pkt.data, copy_n);
            const int32_t r = VORBISDecodeIdPacket(g_pkt_buf, static_cast<uint32_t>(copy_n));
            if (r < 0) return OMNIA_DECODER_ERROR;
            g_channels = VORBISGetChannels();
            g_sample_rate = VORBISGetSampRate();
            if (g_channels < 1U || g_channels > 2U || g_sample_rate == 0U) {
                return OMNIA_DECODER_ERROR;
            }
            g_phase = PHASE_WAIT_COMMENT;
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        /* 2. Comment header (\x03vorbis) — пропускаем. */
        if (pkt.length >= 7U && pkt.data[0] == 0x03U &&
            std::memcmp(pkt.data + 1, "vorbis", 6) == 0) {
            if (g_phase == PHASE_WAIT_COMMENT) g_phase = PHASE_WAIT_SETUP;
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        /* 3. Setup header (\x05vorbis) — распаковка кодовых книг в PSRAM. */
        if (pkt.length >= 8U && pkt.data[0] == 0x05U &&
            std::memcmp(pkt.data + 1, "vorbis", 6) == 0) {
            if (g_phase != PHASE_WAIT_SETUP && g_phase != PHASE_WAIT_COMMENT) {
                continue;
            }
            if (pkt.length > kVorbisMaxPacketBytes) return OMNIA_DECODER_ERROR;
            std::memcpy(g_pkt_buf, pkt.data, pkt.length);
            const int32_t r = VORBISDecodeSetupPacket(g_pkt_buf,
                                                      static_cast<uint32_t>(pkt.length));
            if (r != VORBIS_PARSE_OGG_DONE) return OMNIA_DECODER_ERROR;
            g_phase = PHASE_AUDIO;
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            if (!g_format_sent || format->sample_rate_hz != g_sample_rate ||
                format->channels != g_channels || format->valid_bits != 16U) {
                format->sample_rate_hz = g_sample_rate;
                format->channels = g_channels;
                format->valid_bits = 16U;
                format->layout = OMNIA_DECODER_PCM_S32_16;
                format->max_output_frames = static_cast<uint32_t>(out_frames);
                g_format = *format;
                g_format_sent = true;
                return OMNIA_DECODER_FORMAT_CHANGED;
            }
            continue;
        }

        /* 4. Аудио-пакет (младший бит == 0). */
        if (g_phase != PHASE_AUDIO || (pkt.data[0] & 0x01U) != 0U ||
            pkt.length > kVorbisMaxPacketBytes) {
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        std::memcpy(g_pkt_buf, pkt.data, pkt.length);
        const int32_t frames = VORBISDecodeAudioPacket(
            g_pkt_buf, static_cast<uint32_t>(pkt.length),
            g_pcm16, static_cast<int32_t>(kVorbisMaxFrameSamples));
        if (frames > 0) {
            g_pending_off = 0U;
            g_pending_frames = static_cast<size_t>(frames);
            g_pending_ch = g_channels;
            g_eos_pending = pkt.is_eos;
            const size_t got = flush_pending(out, out_frames);
            *produced = got;
            return OMNIA_DECODER_NEED_OUTPUT;
        }
        if (pkt.is_eos) {
            soft_reset_logical_stream();
            return OMNIA_DECODER_NEED_INPUT;
        }
    }

    *consumed = pos;
    return OMNIA_DECODER_NEED_INPUT;
}

void omnia_vorbis_get_info(const void *ctx, omnia_decoder_format_t *format,
                           const char **codec_name)
{
    (void)ctx;
    if (format) *format = g_format;
    if (codec_name) *codec_name = "VORBIS";
}

const omnia_decoder_ops_t kVorbisOps = {
    OMNIA_DECODER_ABI_VERSION,
    "VORBIS",
    omnia_vorbis_probe,
    omnia_vorbis_decode,
    omnia_vorbis_reset,
    omnia_vorbis_get_info
};

} /* namespace */

extern "C" const omnia_decoder_ops_t *omnia_vorbis_ops(void)
{
    return &kVorbisOps;
}
