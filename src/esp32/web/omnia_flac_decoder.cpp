/*
 * omnia_flac_decoder.cpp — push-ABI плагин FLAC (native fLaC и Ogg-FLAC,
 * 16/24 бит, lossless) поверх быстрого целочисленного декодера flac_decoder
 * (из эталона Youradio_Omnia_ESP32S3) и потокового micro_ogg::OggDemuxer.
 *
 * Память:
 *  - рабочие поканальные буферы FLAC, состояние STREAMINFO/FrameHeader и
 *    сборщик пакетов OggDemuxer размещаются СТРОГО в Octal PSRAM (ps_malloc /
 *    ps_ptr -> MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, EXT_RAM_BSS_ATTR), без
 *    выделений во внутренней SRAM;
 *  - на reset() (смена станции / Stop) PSRAM-буферы освобождаются полностью;
 *  - на границе логического сегмента OggS (EOS / mid-stream BOS) выполняется
 *    мягкий сброс без освобождения PSRAM-буферов и без возврата
 *    OMNIA_DECODER_EOF, чтобы смена трека в живом Icecast-потоке (например,
 *    SECTOR 24-bit) шла бесшовно в том же HTTP-соединении.
 */
#include "omnia_decoder_plugins.h"

#include <cstring>
#include <new>

#include "../third_party/psram_compat.hpp"
#include "../third_party/flac_decoder/flac_decoder.h"
#include "../third_party/micro_flac/micro_ogg/ogg_demuxer.h"

namespace {

constexpr size_t kFlacMaxOggPacketBytes = 65536U;
constexpr size_t kFlacMaxNativeWindow   = 65536U;

enum NativePhase : uint8_t {
    NATIVE_MAGIC = 0,
    NATIVE_MD_HDR,
    NATIVE_MD_BODY,
    NATIVE_FRAMES,
};

EXT_RAM_BSS_ATTR alignas(micro_ogg::OggDemuxer) uint8_t g_ogg_storage[sizeof(micro_ogg::OggDemuxer)];
EXT_RAM_BSS_ATTR FLACMetadataBlock_t g_stream_info;
EXT_RAM_BSS_ATTR uint8_t g_si_buf[34];
/* Хвост Ogg-пакета (в PSRAM): используется только если сервер упаковал
 * несколько FLAC-кадров в один Ogg-пакет; при стандартном 1 пакет = 1 кадр
 * память даже не выделяется. */
ps_ptr<uint8_t> g_ogg_pkt_tail;
size_t g_ogg_pkt_off = 0U;
size_t g_ogg_pkt_len = 0U;

bool g_ogg_init = false;
bool g_buffers_ready = false;
bool g_header_ready = false;
bool g_format_sent = false;
bool g_is_ogg = false;
bool g_last_metadata = false;
bool g_pending_eos = false;

NativePhase g_native_phase = NATIVE_MAGIC;
uint8_t  g_md_hdr[4] = {};
uint8_t  g_md_hdr_fill = 0U;
uint8_t  g_md_type = 0U;
uint32_t g_md_remaining = 0U;
uint8_t  g_si_fill = 0U;

uint32_t g_pending_off = 0U;
uint32_t g_pending_frames = 0U;
uint8_t  g_pending_ch = 2U;
uint8_t  g_pending_bps = 16U;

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
    cfg.max_buffer_size = kFlacMaxOggPacketBytes;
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

bool ensure_buffers(uint32_t max_blocksize)
{
    if (!FLACDecoder_AllocateBuffers(max_blocksize)) {
        g_buffers_ready = false;
        return false;
    }
    g_buffers_ready = true;
    return true;
}

/* Мягкий сброс логического потока: битстрим FLAC, Ogg-демуфер и хвосты
 * пакетов обнуляются, НО STREAMINFO/format текущей сессии СОХРАНЯЮТСЯ —
 * после фонового реконнекта той же станции декодер синхронизируется по
 * первому валидному sync-коду кадра (0xFFF8..0xFFFF), не дожидаясь нового
 * Ogg BOS / STREAMINFO (по логу [DIAG] — до 6.5 с DEC FLAC n=0). Новый
 * заголовок (BOS/fLaC) перезапишет сохранённый через apply_stream_info():
 * смена параметров потока не теряется. Полная зачистка — только в
 * omnia_flac_reset() при смене станции/поколения. */
void soft_reset_logical_stream()
{
    FLACDecoderReset();
    g_last_metadata = false;
    g_pending_eos = false;
    g_pending_off = 0U;
    g_pending_frames = 0U;
    g_ogg_pkt_off = 0U;
    g_ogg_pkt_len = 0U;
    if (g_ogg_init) ogg_ptr()->reset();
}

bool save_ogg_pkt_tail(const uint8_t *data, size_t len)
{
    if (len == 0U) {
        g_ogg_pkt_off = 0U;
        g_ogg_pkt_len = 0U;
        return true;
    }
    if (g_ogg_pkt_tail.size() < len && !g_ogg_pkt_tail.alloc(len)) {
        g_ogg_pkt_off = 0U;
        g_ogg_pkt_len = 0U;
        return false;
    }
    /* memmove: источник может лежать ВНУТРИ самого буфера хвоста (доклейка
     * разрезанного кадра — копия хвоста сам в себя со сдвигом). */
    std::memmove(g_ogg_pkt_tail.get(), data, len);
    g_ogg_pkt_off = 0U;
    g_ogg_pkt_len = len;
    return true;
}

size_t flac_sync_scan(const uint8_t *b, size_t n, size_t start)
{
    if (!b || start >= n) return n;
    const int32_t off = FLACFindSyncWord(b + start, static_cast<int32_t>(n - start));
    return (off >= 0) ? (start + static_cast<size_t>(off)) : n;
}

/* Следующая страница OggS (для resync в Ogg-FLAC без прыжка мимо BOS/EOS). */
size_t ogg_sync_scan(const uint8_t *b, size_t n, size_t start = 0U)
{
    for (size_t i = start; i + 4U <= n; ++i) {
        if (b[i] == 'O' && b[i + 1] == 'g' && b[i + 2] == 'g' && b[i + 3] == 'S') {
            return i;
        }
    }
    return n;
}

bool is_other_ogg_codec_bos(const uint8_t *data, size_t len)
{
    if (len >= 8U && std::memcmp(data, "OpusHead", 8) == 0) return true;
    if (len >= 7U && data[0] == 0x01U && std::memcmp(data + 1, "vorbis", 6) == 0) return true;
    return false;
}

size_t flush_pending(int32_t *out, size_t out_frames)
{
    if (g_pending_frames == 0U || !out || out_frames == 0U) return 0U;
    const uint32_t take = (g_pending_frames < out_frames)
                              ? g_pending_frames
                              : static_cast<uint32_t>(out_frames);
    const size_t got = FLACReadDecodedS32(g_pending_off, take,
                                          g_pending_ch, g_pending_bps, out);
    g_pending_off    += static_cast<uint32_t>(got);
    g_pending_frames -= static_cast<uint32_t>(got);
    if (g_pending_frames == 0U) g_pending_off = 0U;
    return got;
}

bool apply_stream_info(const FLACMetadataBlock_t &si, size_t out_frames,
                       omnia_decoder_format_t *format, bool *changed)
{
    if (changed) *changed = false;
    if (si.sampleRate == 0U || si.numChannels < 1U || si.numChannels > 2U) return false;
    if (si.bitsPerSample != 16U && si.bitsPerSample != 24U) return false;
    if (!ensure_buffers(si.maxblocksize)) return false;

    g_stream_info = si;
    FLACSetStreamInfo(&si);
    g_header_ready = true;

    const omnia_decoder_pcm_layout_t layout =
        (si.bitsPerSample == 24U) ? OMNIA_DECODER_PCM_S32_24
                                  : OMNIA_DECODER_PCM_S32_16;
    const bool diff = !g_format_sent ||
                      format->sample_rate_hz != si.sampleRate ||
                      format->channels != si.numChannels ||
                      format->valid_bits != si.bitsPerSample ||
                      format->layout != layout;
    format->sample_rate_hz = si.sampleRate;
    format->channels = si.numChannels;
    format->valid_bits = si.bitsPerSample;
    format->layout = layout;
    format->max_output_frames = static_cast<uint32_t>(out_frames);
    g_format = *format;
    if (diff) {
        g_format_sent = true;
        if (changed) *changed = true;
    }
    return true;
}

/* Разбирает BOS-пакет Ogg-FLAC (RFC 9639 §10.1: 0x7F "FLAC" + 4 Б + "fLaC" +
 * 4 Б заголовок STREAMINFO + 34 Б STREAMINFO, либо raw "fLaC" + STREAMINFO). */
bool parse_ogg_flac_bos(const uint8_t *pkt, size_t len,
                        FLACMetadataBlock_t *si, bool *last_md)
{
    size_t off = 0U;
    if (len >= 51U && pkt[0] == 0x7FU && std::memcmp(pkt + 1, "FLAC", 4) == 0 &&
        std::memcmp(pkt + 9, "fLaC", 4) == 0) {
        off = 13U;
    } else if (len >= 42U && std::memcmp(pkt, "fLaC", 4) == 0) {
        off = 4U;
    } else {
        return false;
    }
    const uint8_t hdr0 = pkt[off];
    const uint8_t type = hdr0 & 0x7FU;
    const uint32_t md_len = (static_cast<uint32_t>(pkt[off + 1U]) << 16) |
                            (static_cast<uint32_t>(pkt[off + 2U]) << 8) |
                            static_cast<uint32_t>(pkt[off + 3U]);
    if (type != 0U || md_len != 34U || off + 4U + 34U > len) return false;
    if (!FLACParseStreamInfo(pkt + off + 4U, 34U, si)) return false;
    if (last_md) *last_md = (hdr0 & 0x80U) != 0U;
    return true;
}

omnia_decoder_result_t decode_ogg(const uint8_t *in, size_t in_len,
                                  size_t *consumed,
                                  int32_t *out, size_t out_frames,
                                  size_t *produced,
                                  omnia_decoder_format_t *format)
{
    if (in_len == 0U && !g_ogg_init) return OMNIA_DECODER_NEED_INPUT;
    ensure_ogg();

    size_t pos = 0U;
    do {
        const micro_ogg::OggDemuxState st =
            ogg_ptr()->get_next_packet(in ? (in + pos) : nullptr, in_len - pos);

        if (st.result == micro_ogg::OGG_NEED_MORE_DATA) {
            pos += st.bytes_consumed;
            *consumed = pos;
            return OMNIA_DECODER_NEED_INPUT;
        }
        if (st.result == micro_ogg::OGG_PACKET_SKIPPED) {
            pos += st.bytes_consumed;
            if (st.bytes_consumed == 0U && in && pos < in_len) {
                const size_t next = ogg_sync_scan(in, in_len, pos + 1U);
                pos = (next < in_len) ? next : in_len;
                ogg_ptr()->reset();
            } else if (st.bytes_consumed == 0U) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }
        if (st.result == micro_ogg::OGG_ALLOCATION_FAILED) {
            *consumed = pos;
            return OMNIA_DECODER_ERROR;
        }
        if (st.result != micro_ogg::OGG_OK) {
            /* Рассинхрон или мусор между страницами: ищем следующий OggS. */
            if (st.bytes_consumed > 0U) {
                pos += st.bytes_consumed;
            } else if (in && pos < in_len) {
                const size_t next = ogg_sync_scan(in, in_len, pos + 1U);
                pos = (next < in_len) ? next : ((in_len > pos + 3U) ? (in_len - 3U) : pos);
            }
            ogg_ptr()->reset();
            if (!in || pos >= in_len || (st.bytes_consumed == 0U && in_len - pos < 4U)) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        const micro_ogg::OggPacket &pkt = st.packet;

        /* Смена кодека внутри Ogg-контейнера (напр. FLAC -> Opus/Vorbis). */
        if ((pkt.is_bos || !g_header_ready) && pkt.data &&
            is_other_ogg_codec_bos(pkt.data, pkt.length)) {
            ogg_ptr()->reset();
            g_ogg_pkt_off = 0U;   /* хвост чужого потока не доклеиваем */
            g_ogg_pkt_len = 0U;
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

        /* Идентификационный BOS-пакет Ogg-FLAC (в т.ч. mid-stream BOS без EOS). */
        FLACMetadataBlock_t si{};
        bool last_md = false;
        if ((pkt.is_bos || !g_header_ready) &&
            parse_ogg_flac_bos(pkt.data, pkt.length, &si, &last_md)) {
            if (g_header_ready) {
                FLACDecoderReset();
                g_pending_off = 0U;
                g_pending_frames = 0U;
            }
            /* Новый логический поток: хвост разрезанного кадра прежнего
             * потока к его первому пакету не доклеивается. */
            g_ogg_pkt_off = 0U;
            g_ogg_pkt_len = 0U;
            bool changed = false;
            if (!apply_stream_info(si, out_frames, format, &changed)) {
                return g_format_sent ? OMNIA_DECODER_NEED_INPUT : OMNIA_DECODER_ERROR;
            }
            g_last_metadata = last_md;
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return changed ? OMNIA_DECODER_FORMAT_CHANGED : OMNIA_DECODER_NEED_INPUT;
            }
            if (changed) return OMNIA_DECODER_FORMAT_CHANGED;
            continue;
        }

        if (pkt.is_bos) {
            /* Неизвестный BOS (нестандартный заголовок не распознан):
             *  - на уже активной сессии (g_header_ready == true) прежний
             *    STREAMINFO (g_stream_info) остаётся fallback'ом и
             *    g_header_ready НЕ сбрасывается — иначе поток замирает
             *    в ожидании «идеального» BOS (по логу [DIAG] — до 6.5 с
             *    DEC n=0 на живом эфире);
             *  - заголовка ещё нет — ждём корректный BOS Ogg-FLAC.
             * Хвост разрезанного кадра чужого логического потока — в мусор. */
            g_ogg_pkt_off = 0U;
            g_ogg_pkt_len = 0U;
            g_last_metadata = false;
            continue;
        }

        if (!g_header_ready) {
            if (pkt.is_eos) {
                soft_reset_logical_stream();
                return OMNIA_DECODER_NEED_INPUT;
            }
            continue;
        }

        /* Последующие пакеты метаданных (VORBIS_COMMENT, PADDING, PICTURE). */
        if (!g_last_metadata) {
            const bool looks_like_frame =
                pkt.length >= 6U && pkt.data[0] == 0xFFU && (pkt.data[1] & 0xFEU) == 0xF8U;
            if (!looks_like_frame) {
                g_last_metadata = (pkt.data[0] & 0x80U) != 0U;
                if (pkt.is_eos) {
                    soft_reset_logical_stream();
                    return OMNIA_DECODER_NEED_INPUT;
                }
                continue;
            }
            g_last_metadata = true;
        }

        /* Аудиопакет Ogg-FLAC: обычно 1 пакет = 1 FLAC-кадр, но при упаковке
         * нескольких кадров в один пакет сохраняем хвост в PSRAM.
         * Разрезанный на границе ПАКЕТА кадр (FLAC_NEED_MORE на валидном
         * sync 0xFFF8..0xFFFF) сохраняется в g_ogg_pkt_tail и доклеивается
         * к началу следующего Ogg-пакета перед FLACDecodeFrame — остаток
         * кадра больше не выбрасывается молча. */
        const uint8_t *buf = pkt.data;
        size_t buf_len = pkt.length;
        if (g_ogg_pkt_off < g_ogg_pkt_len) {
            uint8_t *tb = g_ogg_pkt_tail.get();
            const size_t tlen = g_ogg_pkt_len - g_ogg_pkt_off;
            if (!tb) {
                g_ogg_pkt_off = 0U;
                g_ogg_pkt_len = 0U;
            } else if (g_ogg_pkt_tail.size() >= tlen + pkt.length) {
                /* Буфер вмещает хвост + пакет: сдвигаем хвост в начало.
                 * ps_ptr::alloc() НЕ сохраняет содержимое — не перераспределяем. */
                std::memmove(tb, tb + g_ogg_pkt_off, tlen);
                std::memcpy(tb + tlen, pkt.data, pkt.length);
                buf = tb;
                buf_len = tlen + pkt.length;
                g_ogg_pkt_off = 0U;
                g_ogg_pkt_len = buf_len;
            } else {
                /* Мал буфер: склейку собираем во временном PSRAM-буфере. */
                uint8_t *tmp = static_cast<uint8_t *>(ps_malloc(tlen + pkt.length));
                if (!tmp) return OMNIA_DECODER_ERROR;
                std::memcpy(tmp, tb + g_ogg_pkt_off, tlen);
                std::memcpy(tmp + tlen, pkt.data, pkt.length);
                const bool grown = g_ogg_pkt_tail.alloc(tlen + pkt.length);
                if (grown) {
                    std::memcpy(g_ogg_pkt_tail.get(), tmp, tlen + pkt.length);
                }
                ps_free(tmp);
                if (!grown) {
                    g_ogg_pkt_off = 0U;
                    g_ogg_pkt_len = 0U;
                    return OMNIA_DECODER_ERROR;
                }
                buf = g_ogg_pkt_tail.get();
                buf_len = tlen + pkt.length;
                g_ogg_pkt_off = 0U;
                g_ogg_pkt_len = buf_len;
            }
        }

        /* Причина выхода из цикла кадров: 0 — конец пакета (окно < 6 Б),
         * 1 — FLAC_NEED_MORE на валидном sync (кадр разрезан),
         * 2 — sync не найден (мусор), 3 — битый кадр без продолжения. */
        int tail_exit = 0;
        size_t pkt_off = 0U;
        while (pkt_off + 6U <= buf_len) {
            if (buf[pkt_off] != 0xFFU || (buf[pkt_off + 1U] & 0xFEU) != 0xF8U) {
                const size_t next = flac_sync_scan(buf, buf_len, pkt_off + 1U);
                if (next >= buf_len) { tail_exit = 2; break; }
                pkt_off = next;
                continue;
            }
            size_t frame_used = 0U;
            uint32_t blocksize = 0U;
            FLACFrameHeader_t hdr{};
            const int8_t r = FLACDecodeFrame(buf + pkt_off, buf_len - pkt_off,
                                             &frame_used, &g_stream_info, &hdr, &blocksize);
            if (r == FLAC_STOP) return OMNIA_DECODER_ERROR;
            if (r == FLAC_NONE && blocksize > 0U) {
                const size_t tail_off = pkt_off + frame_used;
                /* len == 0 корректно чистит хвост (склейка потреблена целиком). */
                if (!save_ogg_pkt_tail(buf + tail_off, buf_len - tail_off)) {
                    return OMNIA_DECODER_ERROR;
                }
                g_pending_off = 0U;
                g_pending_frames = blocksize;
                g_pending_ch = hdr.numChannels;
                g_pending_bps = hdr.bitsPerSample;
                g_pending_eos = pkt.is_eos;
                *produced = flush_pending(out, out_frames);
                if (g_pending_frames == 0U && g_ogg_pkt_off >= g_ogg_pkt_len && g_pending_eos) {
                    soft_reset_logical_stream();
                }
                return OMNIA_DECODER_NEED_OUTPUT;
            }
            if (r == FLAC_NEED_MORE) { tail_exit = 1; break; }
            const size_t next = flac_sync_scan(buf, buf_len, pkt_off + 1U);
            if (next >= buf_len) { tail_exit = 3; break; }
            pkt_off = next;
        }

        /* Повреждённый/пустой пакет: терпимо пропускаем (как в Opus/Vorbis). */
        if (pkt.is_eos) {
            /* Недокрученный кадр на EOS не доживёт — хвост бесполезен. */
            soft_reset_logical_stream();
            return OMNIA_DECODER_NEED_INPUT;
        }
        if (tail_exit == 1) {
            /* Валидный sync, кадр не влез в пакет: сохраняем остаток. */
            if (!save_ogg_pkt_tail(buf + pkt_off, buf_len - pkt_off)) {
                return OMNIA_DECODER_ERROR;
            }
        } else if (tail_exit == 0 && pkt_off < buf_len && buf[pkt_off] == 0xFFU &&
                   (buf_len - pkt_off < 2U ||
                    (buf[pkt_off + 1U] & 0xFEU) == 0xF8U)) {
            /* sync-начало кадра короче 6 Б (граница пакета) — держим. */
            if (!save_ogg_pkt_tail(buf + pkt_off, buf_len - pkt_off)) {
                return OMNIA_DECODER_ERROR;
            }
        } else if (tail_exit == 2 && buf_len > 0U && buf[buf_len - 1U] == 0xFFU &&
                   buf_len - 1U >= pkt_off) {
            /* Возможный sync, разрезанный границей пакета: 1 байт. */
            if (!save_ogg_pkt_tail(buf + buf_len - 1U, 1U)) {
                return OMNIA_DECODER_ERROR;
            }
        } else if (g_ogg_pkt_len > 0U) {
            /* Мусор/битый кадр без продолжения — хвоста нет. */
            g_ogg_pkt_off = 0U;
            g_ogg_pkt_len = 0U;
        }
    } while (pos < in_len);

    *consumed = pos;
    return OMNIA_DECODER_NEED_INPUT;
}

omnia_decoder_result_t decode_native(const uint8_t *in, size_t in_len,
                                     size_t *consumed,
                                     int32_t *out, size_t out_frames,
                                     size_t *produced,
                                     omnia_decoder_format_t *format)
{
    size_t pos = 0U;
    while (pos < in_len) {
        if (g_native_phase == NATIVE_MAGIC) {
            if (in_len - pos < 4U) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            if (std::memcmp(in + pos, "OggS", 4) == 0) {
                g_is_ogg = true;
                size_t ogg_used = 0U;
                const omnia_decoder_result_t r =
                    decode_ogg(in + pos, in_len - pos, &ogg_used, out, out_frames,
                               produced, format);
                *consumed = pos + ogg_used;
                return r;
            }
            if (std::memcmp(in + pos, "fLaC", 4) != 0) {
                *consumed = pos;
                return OMNIA_DECODER_ERROR;
            }
            pos += 4U;
            g_native_phase = NATIVE_MD_HDR;
            g_md_hdr_fill = 0U;
            g_last_metadata = false;
            continue;
        }

        if (g_native_phase == NATIVE_MD_HDR) {
            while (g_md_hdr_fill < 4U && pos < in_len) {
                g_md_hdr[g_md_hdr_fill++] = in[pos++];
            }
            if (g_md_hdr_fill < 4U) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            g_md_hdr_fill = 0U;
            g_last_metadata = (g_md_hdr[0] & 0x80U) != 0U;
            g_md_type = g_md_hdr[0] & 0x7FU;
            g_md_remaining = (static_cast<uint32_t>(g_md_hdr[1]) << 16) |
                             (static_cast<uint32_t>(g_md_hdr[2]) << 8) |
                             static_cast<uint32_t>(g_md_hdr[3]);
            if (g_md_type == 127U || (g_md_type == 0U && g_md_remaining != 34U)) {
                *consumed = pos;
                return OMNIA_DECODER_ERROR;
            }
            g_si_fill = 0U;
            if (g_md_remaining == 0U) {
                g_native_phase = g_last_metadata ? NATIVE_FRAMES : NATIVE_MD_HDR;
                if (g_native_phase == NATIVE_FRAMES && !g_header_ready) {
                    *consumed = pos;
                    return OMNIA_DECODER_ERROR;
                }
            } else {
                g_native_phase = NATIVE_MD_BODY;
            }
            continue;
        }

        if (g_native_phase == NATIVE_MD_BODY) {
            const size_t avail = in_len - pos;
            const size_t take = (avail < g_md_remaining) ? avail : g_md_remaining;
            if (g_md_type == 0U) {
                std::memcpy(g_si_buf + g_si_fill, in + pos, take);
                g_si_fill = static_cast<uint8_t>(g_si_fill + take);
            }
            pos += take;
            g_md_remaining -= static_cast<uint32_t>(take);
            if (g_md_remaining > 0U) {
                *consumed = pos;
                return OMNIA_DECODER_NEED_INPUT;
            }
            g_native_phase = g_last_metadata ? NATIVE_FRAMES : NATIVE_MD_HDR;
            if (g_md_type == 0U) {
                FLACMetadataBlock_t si{};
                bool changed = false;
                if (!FLACParseStreamInfo(g_si_buf, 34U, &si) ||
                    !apply_stream_info(si, out_frames, format, &changed)) {
                    *consumed = pos;
                    return OMNIA_DECODER_ERROR;
                }
                if (changed) {
                    *consumed = pos;
                    return OMNIA_DECODER_FORMAT_CHANGED;
                }
            } else if (g_native_phase == NATIVE_FRAMES && !g_header_ready) {
                *consumed = pos;
                return OMNIA_DECODER_ERROR;
            }
            continue;
        }

        /* NATIVE_FRAMES: ровно ОДИН FLAC-кадр за вызов decode_chunk —
         * управление возвращается после каждого декодированного кадра.
         * Пакетный декод до 4 кадров за вызов создавал ~200 КБ burst-
         * трафика по шине PSRAM (рабочие массивы в Octal PSRAM) и глушить
         * I2S feeder — «барабанная дробь» на 1Zwolle/Czech Radio. Остаток
         * кадров остаётся в сжатом кольце и будет пикаен следующим окном
         * (16 КиБ, расширение до 64 КиБ только по NEED_INPUT). */
        while (pos < in_len) {
            const size_t rem = in_len - pos;
            if (rem < 6U) break;
            if (in[pos] != 0xFFU || (in[pos + 1U] & 0xFEU) != 0xF8U) {
                const size_t next = flac_sync_scan(in, in_len, pos + 1U);
                if (next < in_len) {
                    pos = next;
                    continue;
                }
                pos = (in_len > 1U && in[in_len - 1U] == 0xFFU) ? (in_len - 1U) : in_len;
                break;
            }

            size_t frame_used = 0U;
            uint32_t blocksize = 0U;
            FLACFrameHeader_t hdr{};
            const int8_t r = FLACDecodeFrame(in + pos, rem, &frame_used,
                                             &g_stream_info, &hdr, &blocksize);
            if (r == FLAC_STOP) {
                *consumed = pos;
                return OMNIA_DECODER_ERROR;
            }
            if (r == FLAC_NONE && blocksize > 0U) {
                pos += frame_used;
                *consumed = pos;
                g_pending_off = 0U;
                g_pending_frames = blocksize;
                g_pending_ch = hdr.numChannels;
                g_pending_bps = hdr.bitsPerSample;
                *produced = flush_pending(out, out_frames);
                return OMNIA_DECODER_NEED_OUTPUT;
            }
            if (r == FLAC_NEED_MORE) {
                if (rem >= kFlacMaxNativeWindow) {
                    /* Полное окно не хватило: сдвигаемся за ложный sync. */
                    const size_t next = flac_sync_scan(in, in_len, pos + 1U);
                    pos = (next < in_len) ? next : (in_len - 1U);
                    continue;
                }
                break;
            }
            /* FLAC_ERR: CRC-8/CRC-16 или повреждённый кадр — ищем следующий sync. */
            const size_t next = flac_sync_scan(in, in_len, pos + 1U);
            if (next < in_len) {
                pos = next;
                continue;
            }
            pos = (in[in_len - 1U] == 0xFFU) ? (in_len - 1U) : in_len;
            break;
        }
        *consumed = pos;
        return OMNIA_DECODER_NEED_INPUT;
    }

    *consumed = pos;
    return OMNIA_DECODER_NEED_INPUT;
}

} /* namespace */

extern "C" {

static bool omnia_flac_probe(const uint8_t *data, size_t len)
{
    if (!data || len < 4U) return false;
    if (std::memcmp(data, "fLaC", 4) == 0) return true;
    if (std::memcmp(data, "OggS", 4) == 0) return true;
    return false;
}

static void omnia_flac_reset(void *ctx)
{
    (void)ctx;
    destroy_ogg();
    g_ogg_pkt_tail.reset();
    g_ogg_pkt_off = 0U;
    g_ogg_pkt_len = 0U;
    if (g_buffers_ready) {
        FLACDecoder_FreeBuffers();
        g_buffers_ready = false;
    } else {
        FLACDecoderReset();
    }
    std::memset(&g_stream_info, 0, sizeof(g_stream_info));
    std::memset(g_si_buf, 0, sizeof(g_si_buf));
    std::memset(g_md_hdr, 0, sizeof(g_md_hdr));
    std::memset(&g_format, 0, sizeof(g_format));
    g_header_ready = false;
    g_format_sent = false;
    g_is_ogg = false;
    g_last_metadata = false;
    g_pending_eos = false;
    g_native_phase = NATIVE_MAGIC;
    g_md_hdr_fill = 0U;
    g_md_type = 0U;
    g_md_remaining = 0U;
    g_si_fill = 0U;
    g_pending_off = 0U;
    g_pending_frames = 0U;
    g_pending_ch = 2U;
    g_pending_bps = 16U;
}

/* Мягкий сброс сессии ТОЙ ЖЕ станции (фоновый реконнект, EOF сокета):
 * битстрим и Ogg-демуфер сбрасываются, STREAMINFO/format/признак заголовка
 * сохраняются (см. soft_reset_logical_stream). После переподключения парсер
 * ловит первый sync-кадр 0xFFF8..0xFFFF без ожидания нового BOS/STREAMINFO.
 * Вызывается из omnia_radio.c только при EOF той же сессии; смена станции
 * (новый generation) идёт через полный omnia_flac_reset(). */
/* Полный сброс сессии после Auto-Heal / реконнекта (§Часть1.2a): Ogg-демью
 * целиком обнуляется (OggDemuxer::reset() через soft_reset_logical_stream —
 * stream_serial_/stream_initialized_ стёрты, поэтому НОВЫЙ serialno и BOS
 * после переподключения подхватываются мгновенно, без ожидания старого
 * потока), недокрученный пакет хвоста и накопленные заголовки чистятся.
 * Кэшированный STREAMINFO (g_stream_info / g_header_ready / g_format) НЕ
 * трогаем — он переживает ресинк и остаётся авторитетным для станции. */
void omnia_flac_reset_session(void)
{
    soft_reset_logical_stream();
    g_ogg_pkt_tail.reset();
    g_ogg_pkt_off = 0U;
    g_ogg_pkt_len = 0U;
    std::memset(g_si_buf, 0, sizeof(g_si_buf));
    std::memset(g_md_hdr, 0, sizeof(g_md_hdr));
    g_md_hdr_fill = 0U;
    g_md_type = 0U;
    g_md_remaining = 0U;
    g_si_fill = 0U;
    if (!g_is_ogg) {
        /* Нативный FLAC: недокрученный заголовок обрывается, дальше кадры
         * ищутся sync-кодом; заголовка ещё не было — ждём fLaC заново. */
        g_native_phase = g_header_ready ? NATIVE_FRAMES : NATIVE_MAGIC;
    }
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
    if (!consumed || !produced || !format) return OMNIA_DECODER_ERROR;
    *consumed = 0U;
    *produced = 0U;
    if (in_len > 0U && !in) return OMNIA_DECODER_ERROR;

    /* 1. Отдаём остаток уже декодированного кадра (если blocksize > out_frames). */
    if (g_pending_frames > 0U) {
        *produced = flush_pending(out, out_frames);
        if (g_pending_frames == 0U && g_ogg_pkt_off >= g_ogg_pkt_len && g_pending_eos) {
            soft_reset_logical_stream();
        }
        return OMNIA_DECODER_NEED_OUTPUT;
    }

    /* 2. Додекодируем оставшиеся FLAC-кадры из многокадрового Ogg-пакета.
     * Кадр, разрезанный концом пакета (FLAC_NEED_MORE на валидном sync),
     * НЕ выбрасывается: хвост остаётся в g_ogg_pkt_tail и доклеивается
     * decode_ogg() к следующему Ogg-пакету. */
    while (g_ogg_pkt_off < g_ogg_pkt_len) {
        const uint8_t *base = g_ogg_pkt_tail.get();
        const size_t rem = g_ogg_pkt_len - g_ogg_pkt_off;
        if (!base) {
            g_ogg_pkt_off = g_ogg_pkt_len = 0U;
            break;
        }
        if (rem < 6U) {
            break;   /* хвост короче заголовка кадра — ждём продолжения пакета */
        }
        if (base[g_ogg_pkt_off] != 0xFFU || (base[g_ogg_pkt_off + 1U] & 0xFEU) != 0xF8U) {
            const size_t next = flac_sync_scan(base, g_ogg_pkt_len, g_ogg_pkt_off + 1U);
            if (next >= g_ogg_pkt_len) {
                /* sync не найден: potential split-0xFF в хвосте держим,
                 * остальное — мусор. */
                if (base[g_ogg_pkt_len - 1U] == 0xFFU) {
                    g_ogg_pkt_off = g_ogg_pkt_len - 1U;
                } else {
                    g_ogg_pkt_off = g_ogg_pkt_len = 0U;
                }
                break;
            }
            g_ogg_pkt_off = next;
            continue;
        }
        size_t frame_used = 0U;
        uint32_t blocksize = 0U;
        FLACFrameHeader_t hdr{};
        const int8_t r = FLACDecodeFrame(base + g_ogg_pkt_off, rem,
                                         &frame_used, &g_stream_info, &hdr, &blocksize);
        if (r == FLAC_STOP) {
            g_ogg_pkt_off = g_ogg_pkt_len = 0U;
            return OMNIA_DECODER_ERROR;
        }
        if (r == FLAC_NONE && blocksize > 0U) {
            g_ogg_pkt_off += frame_used;
            if (g_ogg_pkt_off >= g_ogg_pkt_len) g_ogg_pkt_off = g_ogg_pkt_len = 0U;
            g_pending_off = 0U;
            g_pending_frames = blocksize;
            g_pending_ch = hdr.numChannels;
            g_pending_bps = hdr.bitsPerSample;
            *produced = flush_pending(out, out_frames);
            if (g_pending_frames == 0U && g_ogg_pkt_off >= g_ogg_pkt_len && g_pending_eos) {
                soft_reset_logical_stream();
            }
            return OMNIA_DECODER_NEED_OUTPUT;
        }
        if (r == FLAC_NEED_MORE) {
            break;   /* кадр разрезан — хвост сохраняем для доклейки */
        }
        /* FLAC_ERR: CRC/повреждение — ищем следующий sync в хвосте. */
        const size_t next = flac_sync_scan(base, g_ogg_pkt_len, g_ogg_pkt_off + 1U);
        if (next >= g_ogg_pkt_len) {
            if (base[g_ogg_pkt_len - 1U] == 0xFFU) {
                g_ogg_pkt_off = g_ogg_pkt_len - 1U;
            } else {
                g_ogg_pkt_off = g_ogg_pkt_len = 0U;
            }
            break;
        }
        g_ogg_pkt_off = next;
    }

    if (g_pending_eos) {
        soft_reset_logical_stream();
    }

    if (in_len == 0U) {
        if (g_is_ogg && g_ogg_init) {
            return decode_ogg(nullptr, 0U, consumed, out, out_frames, produced, format);
        }
        return OMNIA_DECODER_NEED_INPUT;
    }

    if (!g_header_ready && !g_is_ogg && g_native_phase == NATIVE_MAGIC &&
        in_len >= 4U && std::memcmp(in, "OggS", 4) == 0) {
        g_is_ogg = true;
    }

    if (g_is_ogg) {
        return decode_ogg(in, in_len, consumed, out, out_frames, produced, format);
    }
    return decode_native(in, in_len, consumed, out, out_frames, produced, format);
}

static void omnia_flac_get_info(const void *ctx, omnia_decoder_format_t *format,
                                const char **codec_name)
{
    (void)ctx;
    if (format) *format = g_format;
    if (codec_name) *codec_name = "FLAC";
}

static const omnia_decoder_ops_t g_flac_ops_table = {
    OMNIA_DECODER_ABI_VERSION,
    "FLAC",
    omnia_flac_probe,
    omnia_flac_decode_chunk,
    omnia_flac_reset,
    omnia_flac_get_info,
};

} /* extern "C" */

extern "C" const omnia_decoder_ops_t *omnia_flac_ops(void)
{
    return &g_flac_ops_table;
}
