/* omnia_hls_seg.c — извлечение аудио из HLS-сегментов (см. omnia_hls_seg.h).
 * Код вынесен из omnia_radio.c, чтобы хост-тесты гоняли ровно боевую
 * логику: три формы размера ISO BMFF, ADTS-wrapping и pass-through
 * сырого потока.
 *
 * Ключевое решение: пока mdat не найден, ВСЕ байты сегмента копируются
 * в pre (полный префикс потока, ≤8 КиБ) и боксы ищутся инкрементальным
 * обходом по границам боксов — любые разрезы чанками HTTP обрабатываются
 * автоматически (pend/carry не нужны). Найденный mdat-бокс может быть
 * не дочитан — begin() дожидается доращивания пре. После конца mdat пре
 * сбрасывается, и следующий mdat ищется так же. */

#include "omnia_hls_seg.h"

#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#else
#include <stdlib.h>
#endif

static uint32_t hls_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t hls_be64(const uint8_t *p)
{
    return ((uint64_t)hls_be32(p) << 32) | (uint64_t)hls_be32(p + 4);
}

/* Частотный индекс ADTS из Hz (0xF = escape, не используется). */
static uint8_t hls_freq_index(uint32_t hz)
{
    static const uint32_t table[13] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
        16000, 12000, 11025, 8000, 7350
    };
    for (uint8_t i = 0; i < 13U; ++i) {
        if (hz == table[i]) return i;
    }
    return 4U;   /* 44100 по умолчанию */
}

bool omnia_hls_box_payload(const uint8_t *hdr, size_t hdr_len,
                           uint64_t *payload_left, size_t *consumed)
{
    if (!hdr || !payload_left || !consumed || hdr_len < 8U) return false;
    /* hdr = [size(4)][type(4)] — начало ISO BMFF-бокса. */
    const uint32_t sz = hls_be32(hdr);
    if (sz == 1U) {
        /* 64-битный largesize: uint64_t в следующих 8 байтах. */
        if (hdr_len < 16U) return false;
        const uint64_t ls = hls_be64(hdr + 8);
        *payload_left = (ls > 16U) ? (ls - 16U) : 0U;
        *consumed = 16U;
    } else if (sz == 0U) {
        /* mdat до конца HTTP-ответа сегмента. */
        *payload_left = UINT64_MAX;
        *consumed = 8U;
    } else if (sz > 8U) {
        *payload_left = (uint64_t)sz - 8U;
        *consumed = 8U;
    } else {
        *payload_left = 0U;   /* вырожденный заголовок */
        *consumed = 8U;
    }
    return true;
}

void omnia_hls_mp4_session_init(omnia_hls_mp4_session_t *session)
{
    if (!session) return;
    memset(session, 0, sizeof(*session));
    session->codec = OMNIA_HLS_MP4_NONE;
    session->adts_profile = 1U;   /* AAC LC */
    session->adts_freq = 4U;      /* 44100 */
    session->adts_ch = 2U;        /* stereo */
}

/* Разбор 34-байтового STREAMINFO (RFC 9639 §8.2) с проверкой полей: блоки
 * ≥ 16 и min ≤ max, частота > 0, 4..32 бит. false — это не STREAMINFO. */
static bool hls_streaminfo_parse(const uint8_t *si, uint32_t *rate_hz,
                                 uint8_t *bits, uint8_t *channels)
{
    const uint32_t block_min = ((uint32_t)si[0] << 8) | si[1];
    const uint32_t block_max = ((uint32_t)si[2] << 8) | si[3];
    const uint32_t hz = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) |
                        ((uint32_t)si[12] >> 4);
    const uint8_t bps =
        (uint8_t)((((si[12] & 0x01U) << 4) | (si[13] >> 4)) + 1U);
    if (block_min < 16U || block_max < block_min || hz == 0U || bps < 4U) {
        return false;
    }
    if (rate_hz) *rate_hz = hz;
    if (bits) *bits = bps;
    if (channels) *channels = (uint8_t)(((si[12] >> 1) & 0x07U) + 1U);
    return true;
}

/* STREAMINFO внутри полезной нагрузки dfLa (без 8 байт size+type).
 * По спецификации «FLAC in ISOBMFF» dfLa — FullBox:
 *   version(1) + flags(3) + { заголовок метаблока(4) + тело } × N,
 * первым всегда идёт STREAMINFO: 0x80 (последний блок) либо 0x00 (дальше
 * есть VORBIS_COMMENT и т.п.) + 24-битная длина 0x000022. То есть сами
 * 34 байта начинаются с +8, а не с +1 (дефект SomaFM Groove Salad: сдвиг на
 * version давал мусорный STREAMINFO, и декодер вставал на первом кадре).
 * Нестандартные упаковки (без version/flags, version(1) + STREAMINFO,
 * «голые» 34 байта) остаются запасными вариантами — каждый кандидат обязан
 * пройти проверку полей, иначе dfLa считается неразобранным. */
static const uint8_t *hls_dfla_streaminfo(const uint8_t *d, size_t n)
{
    /* С заголовком метаблока: FullBox (+4) и упаковка без version/flags (0). */
    static const uint8_t block_at[] = { 4U, 0U };
    for (size_t i = 0U; i < sizeof(block_at); ++i) {
        if (n < block_at[i] + 4U + OMNIA_HLS_STREAMINFO_BYTES) continue;
        const uint8_t *b = d + block_at[i];
        if ((b[0] & 0x7FU) == 0U && b[1] == 0U && b[2] == 0U &&
            b[3] == OMNIA_HLS_STREAMINFO_BYTES &&
            hls_streaminfo_parse(b + 4U, NULL, NULL, NULL)) return b + 4U;
    }
    /* Без заголовка метаблока: version(1) + STREAMINFO и «голые» 34 байта. */
    static const uint8_t bare_at[] = { 1U, 0U };
    for (size_t i = 0U; i < sizeof(bare_at); ++i) {
        if (n >= bare_at[i] + OMNIA_HLS_STREAMINFO_BYTES &&
            hls_streaminfo_parse(d + bare_at[i], NULL, NULL, NULL))
            return d + bare_at[i];
    }
    return NULL;
}

/* Рекурсивный обход mp4-боксов (глубина ≤8: moov→trak→mdia→minf→stbl). */
static void hls_mp4_walk(const uint8_t *p, size_t start, size_t end,
                         int depth, omnia_hls_mp4_session_t *session)
{
    if (depth > 8) return;
    size_t off = start;
    while (off + 8U <= end) {
        uint32_t sz = hls_be32(p + off);
        const uint8_t *t = p + off + 4U;
        if (sz < 8U || (uint64_t)off + sz > (uint64_t)end) return;
        const size_t body = off + 8U;
        const size_t next = off + sz;
        const bool container =
            memcmp(t, "moov", 4) == 0 || memcmp(t, "trak", 4) == 0 ||
            memcmp(t, "mdia", 4) == 0 || memcmp(t, "minf", 4) == 0 ||
            memcmp(t, "stbl", 4) == 0;
        if (container) {
            hls_mp4_walk(p, body, next, depth + 1, session);
        } else if (memcmp(t, "stsd", 4) == 0 && body + 8U <= next) {
            /* version/flags(4) + entry_count(4) → entries */
            uint32_t count = hls_be32(p + body + 4U);
            size_t eo = body + 8U;
            for (uint32_t i = 0; i < count && eo + 8U <= next; ++i) {
                const uint32_t esz = hls_be32(p + eo);
                if (esz < 8U || eo + esz > next) break;
                const uint8_t *fmt = p + eo + 4U;
                if (memcmp(fmt, "mp4a", 4) == 0) {
                    session->codec = OMNIA_HLS_MP4_AAC;
                    /* AudioSampleEntry: channelcount @+24, samplerate Q16.16 @+32 */
                    if (esz >= 36U) {
                        const uint32_t ch =
                            ((uint32_t)p[eo + 24U] << 8) | p[eo + 25U];
                        const uint32_t hz =
                            ((uint32_t)p[eo + 32U] << 8) | p[eo + 33U];
                        if (ch >= 1U && ch <= 7U) {
                            session->adts_ch = (uint8_t)ch;
                        }
                        if (hz >= 8000U && hz <= 96000U) {
                            session->adts_freq = hls_freq_index(hz);
                        }
                        /* child boxes: esds → AudioSpecificConfig */
                        size_t co = eo + 36U;
                        if (co > eo + esz) co = eo + esz;
                        while (co + 8U <= eo + esz) {
                            const uint32_t csz = hls_be32(p + co);
                            if (csz < 8U || co + csz > eo + esz) break;
                            if (memcmp(p + co + 4U, "esds", 4) == 0 &&
                                csz > 12U) {
                                /* Скан payload: tag0x05 (DecoderSpecificInfo) */
                                const uint8_t *es = p + co + 12U;
                                const size_t elen = csz - 12U;
                                for (size_t k = 0; k + 2U < elen; ++k) {
                                    if (es[k] != 0x05U) continue;
                                    const size_t alen = es[k + 1U];
                                    if (alen < 2U || alen > 4U ||
                                        k + 2U + alen > elen) {
                                        continue;
                                    }
                                    const uint8_t *a = es + k + 2U;
                                    /* ASC: object(5) freq_idx(4) channel_cfg(3..4)… */
                                    const uint8_t obj =
                                        (uint8_t)((a[0] >> 3) & 0x1FU);
                                    const uint8_t freq = (uint8_t)(
                                        ((a[0] & 0x07U) << 1) |
                                        ((a[1] & 0x80U) >> 7));
                                    const uint8_t cfg =
                                        (uint8_t)((a[1] >> 3) & 0x0FU);
                                    /* ADTS profile = objectType-1; SBR/HE-AAC
                                     * (5/29) сигнализируется как AAC LC (1). */
                                    if (obj == 2U || obj == 5U || obj == 29U) {
                                        session->adts_profile = 1U;
                                    } else if (obj >= 1U && obj <= 4U) {
                                        session->adts_profile =
                                            (uint8_t)(obj - 1U);
                                    }
                                    if (freq > 0U && freq < 12U) {
                                        session->adts_freq = freq;
                                    }
                                    if (cfg >= 1U && cfg <= 7U) {
                                        session->adts_ch = cfg;
                                    }
                                    break;
                                }
                            }
                            co += csz;
                        }
                    }
                } else if (memcmp(fmt, "fLaC", 4) == 0) {
                    session->codec = OMNIA_HLS_MP4_FLAC;
                    /* moov→trak→mdia→minf→stbl→stsd→fLaC→dfLa: разбор
                     * полезной нагрузки dfLa — hls_dfla_streaminfo(). */
                    if (esz >= 36U) {
                        size_t co = eo + 36U;   /* AudioSampleEntry = 36 Б */
                        if (co > eo + esz) co = eo + esz;
                        while (co + 8U <= eo + esz) {
                            const uint32_t csz = hls_be32(p + co);
                            if (csz < 8U || co + csz > eo + esz) break;
                            if (memcmp(p + co + 4U, "dfLa", 4) == 0 &&
                                csz > 8U) {
                                const uint8_t *si = hls_dfla_streaminfo(
                                    p + co + 8U, (size_t)csz - 8U);
                                if (si) {
                                    memcpy(session->streaminfo, si,
                                           OMNIA_HLS_STREAMINFO_BYTES);
                                    session->has_streaminfo = true;
                                }
                            }
                            co += csz;
                        }
                    }
                } else if (memcmp(fmt, "Opus", 4) == 0) {
                    session->codec = OMNIA_HLS_MP4_OPUS;
                }
                eo += esz;
            }
        } else if (memcmp(t, "stsz", 4) == 0 && body + 12U <= next) {
            /* version/flags(4) + sample_size(4) + sample_count(4) + sizes */
            const uint32_t fixed = hls_be32(p + body + 4U);
            uint32_t count = hls_be32(p + body + 8U);
            if (fixed > 0U) {
                session->stsz_fixed = fixed;
                session->stsz_count = count;
            } else if (count > 0U) {
                size_t so = body + 12U;
                const uint32_t take = (count < OMNIA_HLS_MAX_SAMPLES)
                    ? count : OMNIA_HLS_MAX_SAMPLES;
                if ((uint64_t)so + (uint64_t)take * 4U <= (uint64_t)next) {
                    for (uint32_t i = 0; i < take; ++i) {
                        session->stsz_var[i] = hls_be32(p + so + i * 4U);
                    }
                    session->stsz_var_count = take;
                    session->stsz_count = count;
                }
            }
        }
        off = next;
    }
}

void omnia_hls_mp4_parse_init(omnia_hls_mp4_session_t *session,
                              const uint8_t *p, size_t n)
{
    if (!session || !p || n < 8U) return;
    omnia_hls_mp4_session_init(session);
    hls_mp4_walk(p, 0U, n, 0, session);
}

bool omnia_hls_flac_prefix(const omnia_hls_mp4_session_t *session,
                           uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES])
{
    if (!session || !hdr || session->codec != OMNIA_HLS_MP4_FLAC ||
        !session->has_streaminfo) {
        return false;
    }
    memcpy(hdr, "fLaC", 4U);
    hdr[4] = 0x80U;                 /* last-metadata-block | STREAMINFO */
    hdr[5] = 0x00U;                 /* длина метадата-block: 0x000022 */
    hdr[6] = 0x00U;
    hdr[7] = 0x22U;                 /* = 34 Б */
    memcpy(hdr + 8U, session->streaminfo, OMNIA_HLS_STREAMINFO_BYTES);
    return true;
}

bool omnia_hls_flac_format(const omnia_hls_mp4_session_t *session,
                           uint32_t *rate_hz, uint8_t *bits, uint8_t *channels)
{
    if (!session || session->codec != OMNIA_HLS_MP4_FLAC ||
        !session->has_streaminfo) {
        return false;
    }
    return hls_streaminfo_parse(session->streaminfo, rate_hz, bits, channels);
}

void omnia_hls_seg_begin(omnia_hls_seg_ctx_t *ctx, bool mp4, bool is_init)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->mp4 = mp4;
    ctx->init_segment = is_init;
    ctx->mdat_left = UINT64_MAX;
}

void omnia_hls_seg_begin_ts(omnia_hls_seg_ctx_t *ctx)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->ts = true;
    ctx->boxes_seen |= OMNIA_HLS_BOX_RAW;  /* лог владельца: «сырой» вход */
}

/* media-сегмент: moof→traf→trun → размеры сэмплов для ADTS-wrapping. */
static void hls_mp4_parse_fragment(omnia_hls_seg_ctx_t *ctx,
                                   const omnia_hls_mp4_session_t *session,
                                   const uint8_t *p, size_t n)
{
    ctx->trun_count = 0U;
    if (!p) return;
    /* Верхнеуровневые боксы сегмента: ftyp/moof/mdat. */
    size_t off = 0U;
    while (off + 8U <= n) {
        const uint32_t sz = hls_be32(p + off);
        if (sz < 8U || (uint64_t)off + sz > (uint64_t)n) return;
        if (memcmp(p + off + 4U, "moof", 4) == 0) {
            size_t fo = off + 8U;
            const size_t fnext = off + sz;
            while (fo + 8U <= fnext) {
                const uint32_t fsz = hls_be32(p + fo);
                if (fsz < 8U || fo + fsz > fnext) break;
                if (memcmp(p + fo + 4U, "traf", 4) == 0) {
                    size_t to = fo + 8U;
                    const size_t tnext = fo + fsz;
                    while (to + 8U <= tnext) {
                        const uint32_t tsz = hls_be32(p + to);
                        if (tsz < 8U || to + tsz > tnext) break;
                        if (memcmp(p + to + 4U, "trun", 4) == 0 &&
                            tsz >= 16U) {
                            /* 24-битные flags: 0x100/0x200 в байте to+10 */
                            const uint32_t flags =
                                ((uint32_t)p[to + 9U] << 16) |
                                ((uint32_t)p[to + 10U] << 8) | p[to + 11U];
                            const uint32_t scnt = hls_be32(p + to + 12U);
                            size_t ro = to + 16U;
                            if ((flags & 0x01U) != 0U) ro += 4U;  /* data_offset */
                            if ((flags & 0x02U) != 0U) ro += 4U;  /* first flags */
                            if (scnt == 0U || scnt > OMNIA_HLS_MAX_SAMPLES) {
                                /* больше лимита — без ADTS (пишем как есть) */
                            } else if ((flags & 0x200U) != 0U) {
                                /* sample_size_present: sizes прямо в trun.
                                 * Порядок: duration(0x100), size(0x200),
                                 * flags(0x400), ctso(0x800). */
                                bool valid = true;
                                size_t so = ro;
                                for (uint32_t i = 0; i < scnt; ++i) {
                                    const size_t size_off =
                                        so + ((flags & 0x100U) ? 4U : 0U);
                                    if (size_off + 4U > to + tsz) {
                                        valid = false;
                                        break;
                                    }
                                    ctx->trun_sizes[i] =
                                        hls_be32(p + size_off);
                                    so = size_off + 4U +
                                        ((flags & 0x400U) ? 4U : 0U) +
                                        ((flags & 0x800U) ? 4U : 0U);
                                }
                                if (valid) ctx->trun_count = scnt;
                            } else if (session && session->stsz_count > 0U) {
                                /* trun без sizes → размеры из stsz (init) */
                                for (uint32_t i = 0; i < scnt; ++i) {
                                    if (session->stsz_var_count > 0U) {
                                        const uint32_t vi =
                                            (i < session->stsz_var_count)
                                                ? i : 0U;
                                        ctx->trun_sizes[i] =
                                            session->stsz_var[vi];
                                    } else {
                                        ctx->trun_sizes[i] =
                                            session->stsz_fixed;
                                    }
                                }
                                ctx->trun_count = scnt;
                            }
                        }
                        to += tsz;
                    }
                }
                fo += fsz;
            }
            return;   /* первый moof — единственный в сегменте */
        }
        off += sz;
    }
}

/* 7-байтовый ADTS-заголовок (без CRC) для сэмпла длиной frame_len. */
static void hls_adts_header_raw(uint8_t profile, uint8_t freq, uint8_t ch,
                                uint8_t out[7], uint32_t frame_len)
{
    if (frame_len > 8191U) frame_len = 8191U;
    out[0] = 0xFFu;
    out[1] = 0xF1u;   /* sync, MPEG-4, layer 0, protection absent */
    out[2] = (uint8_t)((profile << 6) | (freq << 2) | ((ch >> 2) & 0x01u));
    out[3] = (uint8_t)(((ch & 0x03u) << 6) | ((frame_len >> 11) & 0x03u));
    out[4] = (uint8_t)((frame_len >> 3) & 0xFFu);
    out[5] = (uint8_t)(((frame_len & 0x07u) << 5) | 0x1Fu);
    out[6] = 0xFCu;
}

static void hls_adts_header(const omnia_hls_mp4_session_t *session,
                            uint8_t out[7], uint32_t frame_len)
{
    hls_adts_header_raw(session->adts_profile, session->adts_freq,
                        session->adts_ch, out, frame_len);
}

/* Сырая сигнатура аудио без moof/mdat: fLaC / OggS / ADTS-MP3 sync 0xFFF?. */
static bool hls_raw_signature(const uint8_t *d, size_t n)
{
    if (n >= 4U && memcmp(d, "fLaC", 4) == 0) return true;
    if (n >= 4U && memcmp(d, "OggS", 4) == 0) return true;
    if (n >= 2U && d[0] == 0xFFU && (d[1] & 0xF0U) == 0xF0U) return true;
    return false;
}

/* Инкрементальный обход top-level боксов пре: ставит биты boxes_seen
 * (для одного лога) и возвращает позицию бокса mdat (SIZE_MAX — нет).
 * Обход по ГРАНИЦАМ боксов не ловит ложные "mdat" внутри полезных данных. */
static size_t hls_scan_find_mdat(omnia_hls_seg_ctx_t *ctx)
{
    while (ctx->box_scan_off + 8U <= ctx->pre_len) {
        const uint8_t *p = ctx->pre + ctx->box_scan_off;
        const uint32_t sz = hls_be32(p);
        const uint8_t *t = p + 4U;
        uint32_t bit = 0U;
        if (memcmp(t, "ftyp", 4) == 0) bit = OMNIA_HLS_BOX_FTYP;
        else if (memcmp(t, "moov", 4) == 0) bit = OMNIA_HLS_BOX_MOOV;
        else if (memcmp(t, "moof", 4) == 0) bit = OMNIA_HLS_BOX_MOOF;
        else if (memcmp(t, "mdat", 4) == 0) bit = OMNIA_HLS_BOX_MDAT;
        if (bit) ctx->boxes_seen |= bit;
        if (memcmp(t, "mdat", 4) == 0) return ctx->box_scan_off;
        if (sz == 0U) {
            /* size == 0: бокс тянется до конца сегмента — дальше не листаем. */
            return SIZE_MAX;
        }
        if (sz == 1U) {
            if (ctx->box_scan_off + 16U > ctx->pre_len) {
                return SIZE_MAX;   /* ждём largesize */
            }
            const uint64_t ls = hls_be64(p + 8);
            if (ls < 16U) return SIZE_MAX;
            if (ls >= (uint64_t)(ctx->pre_len - ctx->box_scan_off)) {
                return SIZE_MAX;   /* бокс не дочитан */
            }
            ctx->box_scan_off += (size_t)ls;
            continue;
        }
        if (sz < 8U) return SIZE_MAX;             /* битый размер */
        if ((uint64_t)ctx->box_scan_off + sz > (uint64_t)ctx->pre_len) {
            return SIZE_MAX;                       /* бокс не дочитан */
        }
        ctx->box_scan_off += sz;
    }
    return SIZE_MAX;
}

/* Начало mdat (hdr = начало бокса [size][type]): три формы размера +
 * (для медиасегмента) парсинг trun из пре. false → заголовок ещё не
 * дочитан, ждём доращивания пре. */
static bool hls_mdat_begin(omnia_hls_seg_ctx_t *ctx,
                           const omnia_hls_mp4_session_t *session,
                           const uint8_t *hdr, size_t hdr_len, size_t *consumed)
{
    uint64_t left = 0U;
    if (!omnia_hls_box_payload(hdr, hdr_len, &left, consumed)) return false;
    ctx->mdat_left = left;
    ctx->in_mdat = true;
    if (ctx->init_segment) return true;
    if (!ctx->adts_started) {
        /* Первый mdat сегмента: размеры сэмплов — из moof/trun в pre. */
        hls_mp4_parse_fragment(ctx, session, ctx->pre, ctx->pre_len);
        ctx->adts_started = true;
        if (session && session->codec == OMNIA_HLS_MP4_AAC &&
            ctx->trun_count > 0U) {
            ctx->wrap_adts = true;
            ctx->sample_idx = 0U;
            ctx->sample_pos = 0U;
        } else if (session && session->codec == OMNIA_HLS_MP4_AAC &&
                   session->stsz_fixed > 0U && left != UINT64_MAX &&
                   left >= (uint64_t)session->stsz_fixed) {
            const uint64_t cnt64 = left / (uint64_t)session->stsz_fixed;
            const size_t cnt = (cnt64 > OMNIA_HLS_MAX_SAMPLES)
                ? OMNIA_HLS_MAX_SAMPLES : (size_t)cnt64;
            for (size_t i = 0U; i < cnt; ++i) {
                ctx->trun_sizes[i] = session->stsz_fixed;
            }
            ctx->trun_count = cnt;
            ctx->wrap_adts = cnt > 0U;
            ctx->sample_idx = 0U;
            ctx->sample_pos = 0U;
        }
    }
    return true;
}

static bool hls_ring_write(omnia_hls_seg_write_fn write, void *user,
                           omnia_hls_seg_ctx_t *ctx,
                           const uint8_t *data, size_t len)
{
    if (len == 0U) return true;
    if (!write(user, data, len)) return false;
    ctx->bytes_to_ring += (uint32_t)len;
    return true;
}

/* Запись payload mdat (≤ mdat_left) с ADTS-wrapping по trun/stsz:
 * границы сэмплов известны — перед КАЖДЫМ сэмплом 7-байтовый ADTS.
 * Для fMP4 FLAC ПЕРЕД первым медиасегментом (один раз на сессию, после
 * DISCONTINUITY сессия переинициализируется) уходит 42-байтовый заголовок
 * "fLaC" + метадата-block (0x80, длина 0x000022) + STREAMINFO. */
static bool hls_write_payload(omnia_hls_seg_ctx_t *ctx,
                              omnia_hls_mp4_session_t *session,
                              omnia_hls_seg_write_fn write, void *user,
                              const uint8_t *bytes, size_t len)
{
    uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES];
    if (session && !session->flac_header_sent &&
        omnia_hls_flac_prefix(session, hdr)) {
        if (!hls_ring_write(write, user, ctx, hdr, sizeof(hdr))) {
            return false;
        }
        session->flac_header_sent = true;
    }
    while (len > 0U) {
        size_t chunk = len;
        if (ctx->mdat_left != UINT64_MAX && (uint64_t)chunk > ctx->mdat_left) {
            chunk = (size_t)ctx->mdat_left;
        }
        if (chunk == 0U) break;
        if (ctx->wrap_adts && ctx->sample_idx < ctx->trun_count) {
            const uint32_t slen = ctx->trun_sizes[ctx->sample_idx];
            if (slen == 0U) {
                ctx->wrap_adts = false;   /* битые sizes — пишем как есть */
                continue;
            }
            if (ctx->sample_pos == 0U) {
                uint8_t adts[7];
                hls_adts_header(session, adts, slen + 7U);
                if (!hls_ring_write(write, user, ctx,
                                    adts, sizeof(adts))) {
                    return false;
                }
            }
            const size_t need = (size_t)slen - ctx->sample_pos;
            const size_t take = (chunk < need) ? chunk : need;
            if (take > 0U) {
                if (!hls_ring_write(write, user, ctx,
                                    bytes, take)) {
                    return false;
                }
                if (ctx->mdat_left != UINT64_MAX) ctx->mdat_left -= take;
                ctx->sample_pos += take;
                bytes += take;
                len -= take;
                chunk -= take;
            }
            if (ctx->sample_pos >= (size_t)slen) {
                ++ctx->sample_idx;
                ctx->sample_pos = 0U;
                if (ctx->sample_idx >= ctx->trun_count) {
                    ctx->wrap_adts = false;  /* sizes кончились — хвост как есть */
                }
            }
            continue;
        }
        if (!hls_ring_write(write, user, ctx, bytes, chunk)) {
            return false;
        }
        if (ctx->mdat_left != UINT64_MAX) ctx->mdat_left -= chunk;
        bytes += chunk;
        len -= chunk;
    }
    return true;
}

/* ---------------- MPEG-TS (.ts): лёгкий демуксер ----------------
 * Синхробайт 0x47 с шагом 188, PAT → PMT, поиск аудио-PID
 * (AAC ADTS stream_type 0x0F / MP3 0x03, 0x04), вывод PES payload
 * в сжатое кольцо. Патчи/дескрипторы не разбираем — достаточно
 * однопрограммного манифеста (типичные Live-потоки). */

/* PAT (только на payload_unit_start, таблица целиком в пакете). */
static void hls_ts_parse_pat(omnia_hls_seg_ctx_t *ctx,
                             const uint8_t *pl, size_t plen)
{
    if (plen < 9U) return;
    const size_t off = 1U + pl[0];              /* pointer_field */
    if (off + 8U > plen || pl[off] != 0x00U) return;
    const uint16_t slen =
        (uint16_t)(((pl[off + 1U] & 0x0FU) << 8) | pl[off + 2U]);
    size_t end = off + 3U + (size_t)slen;
    if (end > plen) end = plen;
    size_t e = off + 8U;                        /* заголовок таблицы */
    while (e + 4U <= end) {
        const uint16_t program = (uint16_t)((pl[e] << 8) | pl[e + 1U]);
        const uint16_t pid =
            (uint16_t)(((pl[e + 2U] & 0x1FU) << 8) | pl[e + 3U]);
        e += 4U;
        if (program != 0U && pid != 0U) {       /* program 0 = network PID */
            ctx->ts_pmt_pid = pid;
            return;
        }
    }
}

/* PMT: первый аудио-элемент AAC ADTS / MP3 → audio PID. */
static void hls_ts_parse_pmt(omnia_hls_seg_ctx_t *ctx,
                             const uint8_t *pl, size_t plen)
{
    if (plen < 13U) return;
    const size_t off = 1U + pl[0];              /* pointer_field */
    if (off + 12U > plen || pl[off] != 0x02U) return;
    const uint16_t slen =
        (uint16_t)(((pl[off + 1U] & 0x0FU) << 8) | pl[off + 2U]);
    size_t end = off + 3U + (size_t)slen;
    if (end > plen) end = plen;
    const uint16_t info_len =
        (uint16_t)(((pl[off + 10U] & 0x0FU) << 8) | pl[off + 11U]);
    size_t e = off + 12U + (size_t)info_len;    /* program_info descriptors */
    while (e + 5U <= end) {
        const uint8_t stream_type = pl[e];
        const uint16_t pid =
            (uint16_t)(((pl[e + 1U] & 0x1FU) << 8) | pl[e + 2U]);
        const uint16_t es_len =
            (uint16_t)(((pl[e + 3U] & 0x0FU) << 8) | pl[e + 4U]);
        e += 5U + (size_t)es_len;
        if (stream_type == 0x0FU || stream_type == 0x03U ||
            stream_type == 0x04U) {             /* AAC ADTS / MP3 / MP2 */
            ctx->ts_audio_pid = pid;
            return;
        }
    }
}

/* Аудио-PES: payload_unit_start → срезаем PES-заголовок (start-code
 * 00 00 01 + флаги + длина заголовка), дальше — чистые ADTS/MP3-кадры. */
static bool hls_ts_audio_payload(omnia_hls_seg_ctx_t *ctx,
                                 omnia_hls_seg_write_fn write, void *user,
                                 const uint8_t *pl, size_t plen, bool pusi)
{
    if (!pusi) {
        /* Продолжение PES — payload идёт как есть. */
        return hls_ring_write(write, user, ctx, pl, plen);
    }
    if (plen >= 9U && pl[0] == 0U && pl[1] == 0U && pl[2] == 1U) {
        const uint16_t pes_len = (uint16_t)((pl[4] << 8) | pl[5]);
        size_t pay_off = 9U + (size_t)pl[8];    /* PES_header_data_length */
        size_t pay_end = plen;
        if (pes_len > 0U && (size_t)(6U + pes_len) < pay_end) {
            pay_end = 6U + (size_t)pes_len;     /* конец PES до набивки */
        }
        if (pay_off >= pay_end) return true;
        return hls_ring_write(write, user, ctx, pl + pay_off,
                              pay_end - pay_off);
    }
    /* pusi без PES-синхры — отдаём как есть (сигнатуру поймает декодер). */
    return hls_ring_write(write, user, ctx, pl, plen);
}

/* Один собранный TS-пакет (188 Б). */
static bool hls_ts_packet(omnia_hls_seg_ctx_t *ctx,
                          omnia_hls_seg_write_fn write, void *user)
{
    const uint8_t *p = ctx->ts_pkt;
    if (p[0] != 0x47U) {
        ctx->ts_synced = false;                 /* потеря синхры → resync */
        return true;
    }
    const bool pusi = (p[1] & 0x40U) != 0U;
    const uint16_t pid = (uint16_t)(((p[1] & 0x1FU) << 8) | p[2]);
    const uint8_t afc = (uint8_t)((p[3] >> 4) & 0x03U);
    size_t pay = 4U;
    if (afc == 2U || afc == 3U) {               /* adaptation field */
        pay = 5U + (size_t)p[4];
        if (pay >= 188U) return true;
    }
    if (afc == 0U || pay >= 188U) return true;  /* payload отсутствует */
    const uint8_t *pl = p + pay;
    const size_t plen = 188U - pay;
    if (pid == 0U) {
        if (pusi) hls_ts_parse_pat(ctx, pl, plen);
        return true;
    }
    if (ctx->ts_pmt_pid != 0U && pid == ctx->ts_pmt_pid) {
        if (pusi) hls_ts_parse_pmt(ctx, pl, plen);
        return true;
    }
    if (ctx->ts_audio_pid != 0U && pid == ctx->ts_audio_pid) {
        return hls_ts_audio_payload(ctx, write, user, pl, plen, pusi);
    }
    return true;                                /* PCR/прочие PID — мимо */
}

/* Поток байтов сегмента → сборка пакетов по188 с инкрементальным resync. */
static bool hls_ts_feed(omnia_hls_seg_ctx_t *ctx, const uint8_t *data,
                        size_t len, omnia_hls_seg_write_fn write, void *user)
{
    size_t off = 0U;
    while (off < len) {
        if (!ctx->ts_synced) {
            /* Поиск синхробайта: кандидат принимаем, если через188 байт
             * (когда оба уже в буфере) тоже 0x47 — ложных срабатываний
             * в аудио-payload почти не бывает. Байты до синхры — мусор
             * (начало сегмента), отбрасываем. */
            size_t i = off;
            for (; i < len; ++i) {
                if (data[i] != 0x47U) continue;
                if (i + 188U < len && data[i + 188U] != 0x47U) continue;
                break;
            }
            if (i >= len) return true;
            off = i;
            ctx->ts_synced = true;
        }
        const size_t need = 188U - ctx->ts_have;
        const size_t take = (len - off < need) ? (len - off) : need;
        memcpy(ctx->ts_pkt + ctx->ts_have, data + off, take);
        ctx->ts_have += take;
        off += take;
        if (ctx->ts_have == 188U) {
            ctx->ts_have = 0U;
            if (!hls_ts_packet(ctx, write, user)) return false;
        }
    }
    return true;
}

/* Приём байтов сегмента. Схема:
 *   init      — накопление moov в pre (≤8 КиБ), разбор снаружи;
 *   media     — фаза 0: полный префикс в pre (сырая сигнатура → raw
 *               pass-through; обход боксов → mdat); найденный mdat:
 *               заголовок из pre (три формы размера), payload из pre и
 *               далее из data с ADTS-wrapping; конец mdat → сброс pre
 *               (следующий mdat ищется так же); пре полон без mdat
 *               (moof > 8 КиБ) → pass-through без потери байт. */
bool omnia_hls_seg_feed(omnia_hls_seg_ctx_t *ctx, const uint8_t *data, size_t len,
                        omnia_hls_mp4_session_t *session,
                        omnia_hls_seg_write_fn write, void *user)
{
    if (!ctx || !write) return false;
    if (len == 0U) return true;
    if (!data) return false;
    if (ctx->ts) {
        /* MPEG-TS (.ts): патч омнивородного HLS — свой демуксер. */
        return hls_ts_feed(ctx, data, len, write, user);
    }
    if (!ctx->mp4 || ctx->passthrough) {
        /* Сырой сегмент (URL без .mp4/.m4s) либо уже переключённый. */
        return hls_ring_write(write, user, ctx, data, len);
    }
    if (ctx->init_segment) {
        /* init (ftyp+moov): mdat не бывает; сверх лимита байты отбрасываем
         * (stsd/stsz — в начале moov), moov декодеру не передаём. */
        if (ctx->pre_len < OMNIA_HLS_PRE_CAP) {
            size_t app = len;
            if (app > OMNIA_HLS_PRE_CAP - ctx->pre_len) {
                app = OMNIA_HLS_PRE_CAP - ctx->pre_len;
            }
            memcpy(ctx->pre + ctx->pre_len, data, app);
            ctx->pre_len += app;
        }
        return true;
    }

    size_t off = 0;
    for (;;) {
        if (ctx->in_mdat) {
            /* Фаза 4: payload → кольцо (ADTS-wrapping по trun/stsz). */
            const size_t remain = len - off;
            size_t take = remain;
            if (ctx->mdat_left != UINT64_MAX &&
                (uint64_t)take > ctx->mdat_left) {
                take = (size_t)ctx->mdat_left;
            }
            if (take > 0U) {
                if (!hls_write_payload(ctx, session, write, user,
                                       data + off, take)) {
                    return false;
                }
                off += take;
            }
            if (ctx->mdat_left == 0U) {
                /* mdat кончился: пре сбрасывается — следующий бокс (в т.ч.
                 * второй mdat) ищется по-новой в полном префиксе. */
                ctx->in_mdat = false;
                ctx->pre_len = 0U;
                ctx->box_scan_off = 0U;
                continue;
            }
            return true;   /* mdat продолжается за чанк */
        }

        /* Фаза 0: накопление пре-байтов (полный префикс сегмента). */
        if (ctx->pre_len < OMNIA_HLS_PRE_CAP) {
            size_t app = len - off;
            if (app > OMNIA_HLS_PRE_CAP - ctx->pre_len) {
                app = OMNIA_HLS_PRE_CAP - ctx->pre_len;
            }
            memcpy(ctx->pre + ctx->pre_len, data + off, app);
            ctx->pre_len += app;
            off += app;
        }

        /* Фаза 0b: сырая сигнатура в начале сегмента (fLaC/OggS/ADTS)
         * → pass-through всего уже прочитанного без потери байт. */
        if (!ctx->raw_checked && ctx->pre_len >= 4U) {
            ctx->raw_checked = true;
            if (hls_raw_signature(ctx->pre, 4U)) {
                ctx->boxes_seen |= OMNIA_HLS_BOX_RAW;
                ctx->passthrough = true;
                if (!hls_ring_write(write, user, ctx, ctx->pre, ctx->pre_len)) {
                    return false;
                }
                ctx->pre_len = 0U;
                return hls_ring_write(write, user, ctx, data + off, len - off);
            }
        }

        /* Фаза 0c: обход боксов — биты boxes_seen (лог) + позиция mdat. */
        const size_t mdat_off = hls_scan_find_mdat(ctx);
        if (mdat_off != SIZE_MAX) {
            size_t used = 0;
            if (hls_mdat_begin(ctx, session, ctx->pre + mdat_off,
                               ctx->pre_len - mdat_off, &used)) {
                const size_t hdr_end = mdat_off + used;
                const uint64_t left_before = ctx->mdat_left;
                if (ctx->pre_len > hdr_end) {
                    /* Часть payload уже лежит в пре (байты прошлых чанков). */
                    if (!hls_write_payload(ctx, session, write, user,
                                           ctx->pre + hdr_end,
                                           ctx->pre_len - hdr_end)) {
                        return false;
                    }
                }
                if (left_before != UINT64_MAX && ctx->mdat_left == 0U) {
                    /* mdat кончился внутри пре: остаток (следующие боксы,
                     * в т.ч. второй mdat) сдвигаем в начало — не теряем. */
                    const size_t written_end =
                        hdr_end + (size_t)left_before;
                    const size_t rest = (ctx->pre_len > written_end)
                        ? (ctx->pre_len - written_end) : 0U;
                    if (rest > 0U) {
                        memmove(ctx->pre, ctx->pre + written_end, rest);
                    }
                    ctx->pre_len = rest;
                    ctx->box_scan_off = 0U;
                    ctx->in_mdat = false;
                    continue;
                }
                continue;   /* in_mdat → фаза 4 из data[off..] */
            }
            /* Заголовок mdat не дочитан: байты уже в пре — ждём чанк.
             * Вырожденный случай (пре полон, дочитать нечем) → raw-выход. */
            if (ctx->pre_len < OMNIA_HLS_PRE_CAP) return true;
            ctx->passthrough = true;
            if (!hls_ring_write(write, user, ctx, ctx->pre, ctx->pre_len)) {
                return false;
            }
            ctx->pre_len = 0U;
            return hls_ring_write(write, user, ctx, data + off, len - off);
        }

        /* Фаза 0d: пре полон без mdat (moof > 8 КиБ) → pass-through:
         * уже накопленный пре + остаток чанка, без потери и дублей. */
        if (ctx->pre_len >= OMNIA_HLS_PRE_CAP &&
            (ctx->boxes_seen & OMNIA_HLS_BOX_MDAT) == 0U) {
            ctx->passthrough = true;
            if (!hls_ring_write(write, user, ctx, ctx->pre, ctx->pre_len)) {
                return false;
            }
            ctx->pre_len = 0U;
            return hls_ring_write(write, user, ctx, data + off, len - off);
        }

        if (off >= len) return true;
        /* off < len и pre не полон → следующая итерация скопирует ещё. */
        if (ctx->pre_len >= OMNIA_HLS_PRE_CAP) return true;  /* защита */
    }
}

/* ============================================================================
 * Прогрессивный потоковый демуксер ISO BMFF (.m4a / .mp4)
 * (см. omnia_mp4_prog_t в omnia_hls_seg.h).
 * ============================================================================ */

#define MP4_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))
#define MP4_MAX_TABLE_COUNT  262144U
#define MP4_MAX_TABLE_BYTES  (1024U * 1024U)
#define MP4_MAX_SAMPLE_BYTES (16U * 1024U * 1024U)

static uint32_t mp4_fourcc(const uint8_t t[4])
{
    return MP4_FOURCC(t[0], t[1], t[2], t[3]);
}

#if !defined(ESP_PLATFORM) && defined(__GNUC__) && (__GNUC__ >= 11)
__attribute__((malloc, alloc_size(1)))
static void *mp4_table_alloc(size_t bytes);
#else
static void *mp4_table_alloc(size_t bytes);
#endif
static void mp4_table_free(void *p);

static void *mp4_table_alloc(size_t bytes)
{
    if (bytes == 0U || bytes > MP4_MAX_TABLE_BYTES) return NULL;
#ifdef ESP_PLATFORM
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}

static void mp4_table_free(void *p)
{
    if (!p) return;
#ifdef ESP_PLATFORM
    heap_caps_free(p);
#else
    free(p);
#endif
}

static void mp4_trak_free_dyn(omnia_mp4_trak_t *tr)
{
    if (!tr) return;
    if (tr->stsc_dyn) { mp4_table_free(tr->stsc_dyn); tr->stsc_dyn = NULL; }
    if (tr->stsz_dyn) { mp4_table_free(tr->stsz_dyn); tr->stsz_dyn = NULL; }
    if (tr->stco_dyn) { mp4_table_free(tr->stco_dyn); tr->stco_dyn = NULL; }
}

static void mp4_trak_clear(omnia_mp4_trak_t *tr)
{
    if (!tr) return;
    mp4_trak_free_dyn(tr);
    memset(tr, 0, sizeof(*tr));
    tr->codec = OMNIA_HLS_MP4_NONE;
    tr->adts_profile = 1U;
    tr->adts_freq = 4U;
    tr->adts_ch = 2U;
}

void omnia_mp4_prog_reset(omnia_mp4_prog_t *prog)
{
    if (!prog) return;
    mp4_trak_free_dyn(&prog->cur_trak);
    mp4_trak_free_dyn(&prog->audio);
    if (prog->trun_dyn) {
        mp4_table_free(prog->trun_dyn);
        prog->trun_dyn = NULL;
    }
}

void omnia_mp4_prog_begin(omnia_mp4_prog_t *prog)
{
    if (!prog) return;
    omnia_mp4_prog_reset(prog);
    memset(prog, 0, sizeof(*prog));
    prog->top_state = OMNIA_MP4_TOP_HDR;
    mp4_trak_clear(&prog->cur_trak);
    mp4_trak_clear(&prog->audio);
}

omnia_hls_mp4_codec_t omnia_mp4_prog_codec(const omnia_mp4_prog_t *prog)
{
    return prog ? prog->audio.codec : OMNIA_HLS_MP4_NONE;
}

bool omnia_mp4_prog_has_streaminfo(const omnia_mp4_prog_t *prog)
{
    return prog && prog->audio.codec == OMNIA_HLS_MP4_FLAC &&
           prog->audio.has_streaminfo;
}

bool omnia_mp4_prog_unsupported(const omnia_mp4_prog_t *prog)
{
    return prog && prog->unsupported_codec;
}

void omnia_mp4_prog_aac_params(const omnia_mp4_prog_t *prog,
                               uint8_t *profile, uint8_t *freq, uint8_t *ch)
{
    if (profile) *profile = prog ? prog->audio.adts_profile : 1U;
    if (freq)    *freq    = prog ? prog->audio.adts_freq    : 4U;
    if (ch)      *ch      = prog ? prog->audio.adts_ch      : 2U;
}

/* --- расширение таблиц stsc / stsz / stco / trun --- */

static omnia_mp4_stsc_entry_t *mp4_stsc_slot(omnia_mp4_prog_t *prog, bool is_cur,
                                                 uint32_t idx)
{
    if (!prog) return NULL;
    omnia_mp4_trak_t *tr = is_cur ? &prog->cur_trak : &prog->audio;
    if (idx < OMNIA_MP4_STSC_INLINE) return &tr->stsc_inline[idx];
    if (idx >= MP4_MAX_TABLE_COUNT) return NULL;
    const uint32_t need = idx + 1U;
    if (need > tr->stsc_cap) {
        uint32_t new_cap = (tr->stsc_cap == 0U) ? (OMNIA_MP4_STSC_INLINE * 2U) : tr->stsc_cap;
        while (new_cap < need) {
            if (new_cap > MP4_MAX_TABLE_COUNT / 2U) {
                new_cap = need;
                break;
            }
            new_cap *= 2U;
        }
        if ((size_t)new_cap * sizeof(omnia_mp4_stsc_entry_t) > MP4_MAX_TABLE_BYTES) {
            return NULL;
        }
        omnia_mp4_stsc_entry_t *next = (omnia_mp4_stsc_entry_t *)
            mp4_table_alloc((size_t)new_cap * sizeof(omnia_mp4_stsc_entry_t));
        if (!next) return NULL;
        if (tr->stsc_dyn) {
            memcpy(next, tr->stsc_dyn,
                   (size_t)tr->stsc_count * sizeof(omnia_mp4_stsc_entry_t));
            mp4_table_free(tr->stsc_dyn);
        } else {
            memcpy(next, tr->stsc_inline, sizeof(tr->stsc_inline));
        }
        if (is_cur) {
            prog->cur_trak.stsc_dyn = next;
            prog->cur_trak.stsc_cap = new_cap;
        } else {
            prog->audio.stsc_dyn = next;
            prog->audio.stsc_cap = new_cap;
        }
    }
    return &tr->stsc_dyn[idx];
}

static uint32_t mp4_stsc_get(const omnia_mp4_trak_t *tr, uint32_t idx)
{
    if (idx < tr->stsc_count) {
        const omnia_mp4_stsc_entry_t *e = (idx < OMNIA_MP4_STSC_INLINE)
            ? &tr->stsc_inline[idx] : &tr->stsc_dyn[idx];
        return e->samples_per_chunk;
    }
    return 0U;
}

static const omnia_mp4_stsc_entry_t *mp4_stsc_at(const omnia_mp4_trak_t *tr,
                                                 uint32_t idx)
{
    if (!tr || idx >= tr->stsc_count) return NULL;
    return (idx < OMNIA_MP4_STSC_INLINE)
        ? &tr->stsc_inline[idx] : &tr->stsc_dyn[idx];
}

static bool mp4_stsz_push(omnia_mp4_prog_t *prog, bool is_cur, uint32_t sz)
{
    if (!prog) return false;
    omnia_mp4_trak_t *tr = is_cur ? &prog->cur_trak : &prog->audio;
    if (tr->stsz_count >= MP4_MAX_TABLE_COUNT) return false;
    const uint32_t idx = tr->stsz_count;
    if (idx < OMNIA_MP4_STSZ_INLINE) {
        tr->stsz_inline[idx] = sz;
        tr->stsz_count = idx + 1U;
        return true;
    }
    const uint32_t need = idx + 1U;
    if (need > tr->stsz_cap) {
        uint32_t new_cap = (tr->stsz_cap == 0U) ? (OMNIA_MP4_STSZ_INLINE * 2U) : tr->stsz_cap;
        while (new_cap < need) {
            if (new_cap > MP4_MAX_TABLE_COUNT / 2U) {
                new_cap = need;
                break;
            }
            new_cap *= 2U;
        }
        if ((size_t)new_cap * sizeof(uint32_t) > MP4_MAX_TABLE_BYTES) return false;
        uint32_t *next = (uint32_t *)mp4_table_alloc((size_t)new_cap * sizeof(uint32_t));
        if (!next) return false;
        if (tr->stsz_dyn) {
            memcpy(next, tr->stsz_dyn, (size_t)tr->stsz_count * sizeof(uint32_t));
            mp4_table_free(tr->stsz_dyn);
        } else {
            memcpy(next, tr->stsz_inline, sizeof(tr->stsz_inline));
        }
        if (is_cur) {
            prog->cur_trak.stsz_dyn = next;
            prog->cur_trak.stsz_cap = new_cap;
            prog->cur_trak.stsz_dyn[idx] = sz;
            prog->cur_trak.stsz_count = need;
        } else {
            prog->audio.stsz_dyn = next;
            prog->audio.stsz_cap = new_cap;
            prog->audio.stsz_dyn[idx] = sz;
            prog->audio.stsz_count = need;
        }
        return true;
    }
    tr->stsz_dyn[idx] = sz;
    tr->stsz_count = need;
    return true;
}

static uint32_t mp4_stsz_get(const omnia_mp4_trak_t *tr, uint32_t idx)
{
    if (!tr) return 0U;
    if (tr->stsz_fixed > 0U) return tr->stsz_fixed;
    if (idx >= tr->stsz_count) return 0U;
    return (idx < OMNIA_MP4_STSZ_INLINE) ? tr->stsz_inline[idx] : tr->stsz_dyn[idx];
}

static bool mp4_stco_push(omnia_mp4_prog_t *prog, bool is_cur, uint64_t off)
{
    if (!prog) return false;
    omnia_mp4_trak_t *tr = is_cur ? &prog->cur_trak : &prog->audio;
    if (tr->stco_count >= MP4_MAX_TABLE_COUNT) return false;
    const uint32_t idx = tr->stco_count;
    if (!tr->stco_is_64 && idx < OMNIA_MP4_STCO_INLINE) {
        tr->stco32_inline[idx] = (uint32_t)off;
        tr->stco_count = idx + 1U;
        return true;
    }
    /* co64 или >512 чанков: единый uint64_t динамический буфер. */
    const uint32_t need = idx + 1U;
    if (need > tr->stco_cap) {
        uint32_t new_cap = (tr->stco_cap == 0U) ? (OMNIA_MP4_STCO_INLINE * 2U) : tr->stco_cap;
        while (new_cap < need) {
            if (new_cap > MP4_MAX_TABLE_COUNT / 2U) {
                new_cap = need;
                break;
            }
            new_cap *= 2U;
        }
        if ((size_t)new_cap * sizeof(uint64_t) > MP4_MAX_TABLE_BYTES) return false;
        uint64_t *next = (uint64_t *)mp4_table_alloc((size_t)new_cap * sizeof(uint64_t));
        if (!next) return false;
        if (tr->stco_dyn) {
            memcpy(next, tr->stco_dyn, (size_t)tr->stco_count * sizeof(uint64_t));
            mp4_table_free(tr->stco_dyn);
        } else {
            for (uint32_t i = 0U; i < tr->stco_count && i < OMNIA_MP4_STCO_INLINE; ++i) {
                next[i] = (uint64_t)tr->stco32_inline[i];
            }
        }
        if (is_cur) {
            prog->cur_trak.stco_dyn = next;
            prog->cur_trak.stco_cap = new_cap;
            prog->cur_trak.stco_dyn[idx] = off;
            prog->cur_trak.stco_count = need;
        } else {
            prog->audio.stco_dyn = next;
            prog->audio.stco_cap = new_cap;
            prog->audio.stco_dyn[idx] = off;
            prog->audio.stco_count = need;
        }
        return true;
    }
    tr->stco_dyn[idx] = off;
    tr->stco_count = need;
    return true;
}

static uint64_t mp4_stco_get(const omnia_mp4_trak_t *tr, uint32_t idx)
{
    if (!tr || idx >= tr->stco_count) return 0U;
    if (tr->stco_dyn) return tr->stco_dyn[idx];
    return (uint64_t)tr->stco32_inline[idx];
}

static bool mp4_trun_push(omnia_mp4_prog_t *prog, uint32_t sz)
{
    if (!prog || prog->trun_count >= MP4_MAX_TABLE_COUNT) return false;
    const uint32_t idx = prog->trun_count;
    if (idx < OMNIA_MP4_TRUN_INLINE) {
        prog->trun_inline[idx] = sz;
        prog->trun_count = idx + 1U;
        return true;
    }
    const uint32_t need = idx + 1U;
    if (need > prog->trun_cap) {
        uint32_t new_cap = (prog->trun_cap == 0U) ? (OMNIA_MP4_TRUN_INLINE * 2U) : prog->trun_cap;
        while (new_cap < need) {
            if (new_cap > MP4_MAX_TABLE_COUNT / 2U) {
                new_cap = need;
                break;
            }
            new_cap *= 2U;
        }
        if ((size_t)new_cap * sizeof(uint32_t) > MP4_MAX_TABLE_BYTES) return false;
        uint32_t *next = (uint32_t *)mp4_table_alloc((size_t)new_cap * sizeof(uint32_t));
        if (!next) return false;
        if (prog->trun_dyn) {
            memcpy(next, prog->trun_dyn, (size_t)prog->trun_count * sizeof(uint32_t));
            mp4_table_free(prog->trun_dyn);
        } else {
            memcpy(next, prog->trun_inline, sizeof(prog->trun_inline));
        }
        prog->trun_dyn = next;
        prog->trun_cap = new_cap;
    }
    prog->trun_dyn[idx] = sz;
    prog->trun_count = need;
    return true;
}

static uint32_t mp4_trun_get(const omnia_mp4_prog_t *prog, uint32_t idx)
{
    if (!prog || idx >= prog->trun_count) return 0U;
    return (idx < OMNIA_MP4_TRUN_INLINE) ? prog->trun_inline[idx] : prog->trun_dyn[idx];
}

static uint32_t mp4_chunk_sample_count(const omnia_mp4_trak_t *tr, uint32_t chunk_idx)
{
    if (!tr || tr->stsc_count == 0U) return 0U;
    const uint32_t chunk_num = chunk_idx + 1U;
    uint32_t spc = 0U;
    for (uint32_t i = 0U; i < tr->stsc_count; ++i) {
        const omnia_mp4_stsc_entry_t *e = mp4_stsc_at(tr, i);
        if (!e || e->first_chunk > chunk_num) break;
        spc = mp4_stsc_get(tr, i);
    }
    return spc;
}

/* --- разбор esds (AudioSpecificConfig) и dfLa (STREAMINFO) --- */

static size_t mp4_read_descr_len(const uint8_t *p, size_t n, size_t *used)
{
    size_t val = 0U;
    size_t pos = 0U;
    while (pos < n && pos < 4U) {
        const uint8_t b = p[pos++];
        val = (val << 7) | (size_t)(b & 0x7FU);
        if ((b & 0x80U) == 0U) break;
    }
    if (used) *used = pos;
    return val;
}

static void mp4_apply_asc(const uint8_t *asc, size_t alen, omnia_mp4_trak_t *tr)
{
    if (!asc || alen < 2U || !tr) return;
    size_t bit_pos = 0U;
    uint32_t aot = (asc[0] >> 3) & 0x1FU;
    bit_pos = 5U;
    if (aot == 31U && alen >= 2U) {
        aot = 32U + (((uint32_t)(asc[0] & 0x07U) << 3) | ((uint32_t)(asc[1] >> 5) & 0x07U));
        bit_pos = 11U;
    }
    if (aot == 2U || aot == 5U || aot == 29U) {
        tr->adts_profile = 1U;
    } else if (aot >= 1U && aot <= 4U) {
        tr->adts_profile = (uint8_t)(aot - 1U);
    }

    if (bit_pos + 4U > alen * 8U) return;
    const size_t byte_i = bit_pos / 8U;
    const size_t bit_i = bit_pos % 8U;
    uint8_t freq_idx = 4U;
    if (bit_i == 5U) {
        freq_idx = (uint8_t)(((asc[byte_i] & 0x07U) << 1) | ((asc[byte_i + 1U] >> 7) & 0x01U));
    } else if (bit_i == 3U && byte_i + 1U < alen) {
        freq_idx = (uint8_t)(((asc[byte_i] & 0x07U) << 1) | ((asc[byte_i + 1U] >> 7) & 0x01U));
    }
    if (freq_idx < 13U) {
        tr->adts_freq = freq_idx;
    } else if (freq_idx == 15U && byte_i + 4U < alen) {
        const uint32_t hz = ((uint32_t)(asc[byte_i + 1U] & 0x7FU) << 17) |
                            ((uint32_t)asc[byte_i + 2U] << 10) |
                            ((uint32_t)asc[byte_i + 3U] << 3) |
                            ((uint32_t)(asc[byte_i + 4U] >> 5) & 0x07U);
        tr->adts_freq = hls_freq_index(hz);
    }

    /* channelConfiguration: 3..4 бита после 4-битного freq_idx. */
    size_t ch_bit = bit_pos + 4U;
    if (freq_idx == 15U) ch_bit += 24U;
    if (ch_bit + 4U <= alen * 8U) {
        const uint16_t pair = (uint16_t)(((uint16_t)asc[ch_bit / 8U] << 8) |
                                         asc[ch_bit / 8U + 1U]);
        const uint8_t shift = (uint8_t)(12U - (ch_bit % 8U));
        const uint8_t ch_cfg = (uint8_t)((pair >> shift) & 0x0FU);
        if (ch_cfg >= 1U && ch_cfg <= 7U) {
            tr->adts_ch = ch_cfg;
        } else if (tr->mp4a_ch >= 1U && tr->mp4a_ch <= 7U) {
            tr->adts_ch = tr->mp4a_ch;
        }
    } else if (tr->mp4a_ch >= 1U && tr->mp4a_ch <= 7U) {
        tr->adts_ch = tr->mp4a_ch;
    }
}

static void mp4_parse_esds(const uint8_t *p, size_t n, omnia_mp4_trak_t *tr)
{
    if (!p || n < 6U || !tr) return;
    /* Сначала пробуем строгий обход дескрипторов 0x03 -> 0x04 -> 0x05. */
    size_t pos = 4U; /* FullBox version(1) + flags(3) */
    while (pos < n) {
        const uint8_t tag = p[pos++];
        size_t lused = 0U;
        const size_t dlen = mp4_read_descr_len(p + pos, n - pos, &lused);
        pos += lused;
        if (dlen > n - pos) break;
        if (tag == 0x03U) {
            if (dlen < 3U) break;
            const uint8_t flags = p[pos + 2U];
            pos += 3U;
            if (flags & 0x80U) pos += 2U;
            if (flags & 0x40U) {
                if (pos >= n) break;
                const size_t ulen = p[pos++];
                pos += ulen;
            }
            if (flags & 0x20U) pos += 2U;
            continue;
        }
        if (tag == 0x04U) {
            if (dlen < 13U) break;
            pos += 13U;
            continue;
        }
        if (tag == 0x05U) {
            if (dlen >= 2U && pos + dlen <= n) {
                mp4_apply_asc(p + pos, dlen, tr);
                return;
            }
            break;
        }
        pos += dlen;
    }

    /* Запасной скан tag 0x05 (упрощённые заголовки esds без 0x03/0x04). */
    for (size_t k = 4U; k + 2U < n; ++k) {
        if (p[k] != 0x05U) continue;
        const size_t alen = p[k + 1U];
        if (alen >= 2U && alen <= 64U && k + 2U + alen <= n) {
            mp4_apply_asc(p + k + 2U, alen, tr);
            return;
        }
    }
}

/* --- классификация боксов --- */

static bool mp4_is_container_box(const uint8_t t[4])
{
    const uint32_t cc = mp4_fourcc(t);
    return cc == MP4_FOURCC('m','o','o','v') ||
           cc == MP4_FOURCC('t','r','a','k') ||
           cc == MP4_FOURCC('m','d','i','a') ||
           cc == MP4_FOURCC('m','i','n','f') ||
           cc == MP4_FOURCC('s','t','b','l') ||
           cc == MP4_FOURCC('s','t','s','d') ||
           cc == MP4_FOURCC('m','o','o','f') ||
           cc == MP4_FOURCC('t','r','a','f') ||
           cc == MP4_FOURCC('w','a','v','e') ||
           cc == MP4_FOURCC('u','d','t','a') ||
           cc == MP4_FOURCC('e','d','t','s');
}

static bool mp4_is_audio_sample_entry(const uint8_t t[4])
{
    const uint32_t cc = mp4_fourcc(t);
    return cc == MP4_FOURCC('m','p','4','a') ||
           cc == MP4_FOURCC('f','L','a','C') ||
           cc == MP4_FOURCC('O','p','u','s');
}

/* --- RFC 7845 OggS-обёртка для Opus-in-MP4 (dOps -> OpusHead + OpusTags + Ogg) --- */

static uint32_t mp4_ogg_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0U;
    for (size_t i = 0U; i < len; ++i) {
        crc ^= ((uint32_t)data[i] << 24);
        for (unsigned b = 0U; b < 8U; ++b) {
            crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04C11DB7U) : (crc << 1);
        }
    }
    return crc;
}

static bool mp4_prog_write(omnia_mp4_prog_t *prog, omnia_hls_seg_write_fn write,
                           void *user, const uint8_t *data, size_t len);

static void mp4_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void mp4_put_le64(uint8_t *p, uint64_t v)
{
    mp4_put_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    mp4_put_le32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFULL));
}

static bool mp4_ogg_write_single_page(omnia_mp4_prog_t *prog,
                                      omnia_hls_seg_write_fn write, void *user,
                                      uint8_t hdr_type, uint64_t granule,
                                      const uint8_t *payload, size_t len)
{
    if (!payload || len == 0U || len > 255U) return false;
    uint8_t page[28 + 255];
    memcpy(page, "OggS", 4U);
    page[4] = 0U;
    page[5] = hdr_type;
    mp4_put_le64(page + 6, granule);
    mp4_put_le32(page + 14, 0x4F4D4E41U); /* serial 'OMNA' */
    mp4_put_le32(page + 18, prog->opus_ogg_seq++);
    mp4_put_le32(page + 22, 0U);
    page[26] = 1U;
    page[27] = (uint8_t)len;
    memcpy(page + 28, payload, len);
    const uint32_t crc = mp4_ogg_crc32(page, 28U + len);
    mp4_put_le32(page + 22, crc);
    return mp4_prog_write(prog, write, user, page, 28U + len);
}

static bool mp4_opus_write_headers(omnia_mp4_prog_t *prog,
                                   omnia_hls_seg_write_fn write, void *user)
{
    const omnia_mp4_trak_t *a = &prog->audio;
    if (!a->has_opus_head) {
        prog->unsupported_codec = true;
        return false;
    }
    if (a->opus_ogg_hdr_sent) return true;
    uint8_t head[19];
    memcpy(head, "OpusHead", 8U);
    head[8] = 1U;
    head[9] = a->opus_head[1] ? a->opus_head[1] : 2U;
    head[10] = a->opus_head[2];
    head[11] = a->opus_head[3];
    mp4_put_le32(head + 12, 48000U);
    head[16] = a->opus_head[8];
    head[17] = a->opus_head[9];
    head[18] = a->opus_head[10];
    static const uint8_t opus_tags[16] = {
        'O','p','u','s','T','a','g','s',
        0,0,0,0, 0,0,0,0
    };
    if (!mp4_ogg_write_single_page(prog, write, user, 0x02U, 0U, head, sizeof(head))) {
        return false;
    }
    if (!mp4_ogg_write_single_page(prog, write, user, 0x00U, 0U, opus_tags, sizeof(opus_tags))) {
        return false;
    }
    prog->audio.opus_ogg_hdr_sent = true;
    return true;
}

/* Заголовок OggS-страницы + таблица lacing для Opus-пакета длиной slen. */
static size_t mp4_ogg_build_pkt_hdr(omnia_mp4_prog_t *prog, uint8_t *out, uint32_t slen)
{
    uint32_t rem = slen;
    size_t segs = 0U;
    if (rem == 0U) {
        out[27] = 0U;
        segs = 1U;
    } else {
        while (rem >= 255U && segs < 255U) {
            out[27U + segs++] = 255U;
            rem -= 255U;
        }
        if (segs < 255U) {
            out[27U + segs++] = (uint8_t)rem;
        }
    }
    prog->opus_granule += 960U;
    memcpy(out, "OggS", 4U);
    out[4] = 0U;
    out[5] = 0x00U;
    mp4_put_le64(out + 6, prog->opus_granule);
    mp4_put_le32(out + 14, 0x4F4D4E41U);
    mp4_put_le32(out + 18, prog->opus_ogg_seq++);
    mp4_put_le32(out + 22, 0U);
    out[26] = (uint8_t)segs;
    return 27U + segs;
}

static void mp4_stack_consume_bytes(omnia_mp4_prog_t *prog, uint64_t n)
{
    if (!prog || n == 0U) return;
    for (size_t i = 0U; i < prog->stack_depth; ++i) {
        omnia_mp4_box_frame_t *f = &prog->stack[i];
        if (!f->eof_box) {
            if (f->rem >= n) f->rem -= n;
            else f->rem = 0U;
        }
    }
}

static const char *mp4_parent_type(const omnia_mp4_prog_t *prog)
{
    if (!prog || prog->stack_depth == 0U) return "";
    return prog->stack[prog->stack_depth - 1U].type;
}

static void mp4_commit_trak(omnia_mp4_prog_t *prog)
{
    if (!prog || !prog->in_trak) return;
    prog->in_trak = false;
    omnia_mp4_trak_t *ct = &prog->cur_trak;
    const bool is_soun = (ct->hdlr == MP4_FOURCC('s','o','u','n')) ||
                         (ct->hdlr == 0U && ct->codec != OMNIA_HLS_MP4_NONE);
    if (is_soun && ct->codec != OMNIA_HLS_MP4_NONE) {
        mp4_trak_free_dyn(&prog->audio);
        prog->audio = *ct;
        prog->has_moov = true;
        prog->boxes_seen |= OMNIA_HLS_BOX_MOOV;
        memset(ct, 0, sizeof(*ct));
        ct->codec = OMNIA_HLS_MP4_NONE;
        ct->adts_profile = 1U;
        ct->adts_freq = 4U;
        ct->adts_ch = 2U;
    } else if (is_soun && ct->hdlr == MP4_FOURCC('s','o','u','n')) {
        prog->audio.hdlr = ct->hdlr;
        prog->audio.stsz_fixed = ct->stsz_fixed;
        prog->audio.stsz_expected = ct->stsz_expected;
        if (ct->stsz_count > 0U && prog->audio.stsz_count == 0U) {
            mp4_trak_free_dyn(&prog->audio);
            prog->audio = *ct;
            memset(ct, 0, sizeof(*ct));
            ct->codec = OMNIA_HLS_MP4_NONE;
            ct->adts_profile = 1U;
            ct->adts_freq = 4U;
            ct->adts_ch = 2U;
        }
        prog->has_moov = true;
        prog->boxes_seen |= OMNIA_HLS_BOX_MOOV;
        mp4_trak_clear(ct);
    } else {
        /* Видео/обложка (hdlr='vide' и т.п.) — отбрасываем, не трогая аудио! */
        mp4_trak_clear(ct);
    }
}

static void mp4_finish_leaf(omnia_mp4_prog_t *prog)
{
    const omnia_mp4_leaf_kind_t leaf = prog->leaf;
    const size_t buf_len = prog->box_buf_len;
    prog->leaf = OMNIA_MP4_LEAF_NONE;
    prog->box_skip_need = 0U;
    prog->box_skip_done = 0U;

    omnia_mp4_trak_t *tr = prog->in_trak ? &prog->cur_trak : &prog->audio;
    switch (leaf) {
    case OMNIA_MP4_LEAF_STSD:
        /* stsd сам обработает свои дочерние записи mp4a/fLaC внутри контейнера. */
        break;
    case OMNIA_MP4_LEAF_ESDS:
        mp4_parse_esds(prog->box_buf, buf_len, tr);
        break;
    case OMNIA_MP4_LEAF_DFLA: {
        const uint8_t *si = hls_dfla_streaminfo(prog->box_buf, buf_len);
        if (si) {
            memcpy(tr->streaminfo, si, OMNIA_HLS_STREAMINFO_BYTES);
            tr->has_streaminfo = true;
        }
        break;
    }
    case OMNIA_MP4_LEAF_DOPS:
        if (buf_len >= 11U) {
            memcpy(tr->opus_head, prog->box_buf, 11U);
            tr->has_opus_head = true;
        }
        break;
    case OMNIA_MP4_LEAF_TRUN:
        prog->trun_idx = 0U;
        break;
    default:
        break;
    }
    prog->box_buf_len = 0U;
}

static void mp4_pop_containers(omnia_mp4_prog_t *prog)
{
    while (prog->stack_depth > 0U) {
        omnia_mp4_box_frame_t *top = &prog->stack[prog->stack_depth - 1U];
        if (!top->eof_box && top->rem > 0U) break;
        const uint32_t cc = mp4_fourcc((const uint8_t *)top->type);
        const bool was_moof = (cc == MP4_FOURCC('m','o','o','f'));
        const bool was_moov = (cc == MP4_FOURCC('m','o','o','v'));
        const bool was_mdia = (cc == MP4_FOURCC('m','d','i','a'));
        const bool was_trak = (cc == MP4_FOURCC('t','r','a','k'));
        --prog->stack_depth;
        if (was_moov && prog->audio.codec != OMNIA_HLS_MP4_NONE) {
            prog->has_moov = true;
            prog->boxes_seen |= OMNIA_HLS_BOX_MOOV;
        }
        if (was_mdia && prog->in_trak) prog->cur_trak.in_mdia = false;
        if (was_trak) mp4_commit_trak(prog);
        if (was_moof) {
            prog->in_moof = false;
            if (prog->trun_count > 0U) {
                prog->audio.stsz_fixed = 0U;
                prog->audio.stsz_count = 0U;
            }
        }
    }
    if (prog->stack_depth == 0U && prog->top_state == OMNIA_MP4_TOP_CONTAINER) {
        prog->top_state = OMNIA_MP4_TOP_HDR;
        prog->top_hdr_have = 0U;
        prog->top_box_rem = 0U;
        prog->top_box_eof = false;
    }
}

static bool mp4_enter_child_box(omnia_mp4_prog_t *prog, const uint8_t type[4],
                                uint64_t payload_rem, bool eof_box)
{
    const uint32_t cc = mp4_fourcc(type);
    const char *parent = mp4_parent_type(prog);

    const bool in_sample_entry_parent =
        strcmp(parent, "stsd") == 0 || strcmp(parent, "wave") == 0;
    if (mp4_is_container_box(type) ||
        (mp4_is_audio_sample_entry(type) && in_sample_entry_parent)) {
        if (prog->stack_depth >= OMNIA_MP4_BOX_STACK_MAX) {
            /* Слишком глубокая вложенность — пропускаем как лист. */
            prog->leaf = OMNIA_MP4_LEAF_SKIP;
            prog->leaf_rem = payload_rem;
            prog->leaf_eof = eof_box;
            memcpy(prog->leaf_type, type, 4U);
            return true;
        }
        omnia_mp4_box_frame_t *f = &prog->stack[prog->stack_depth++];
        memcpy(f->type, type, 4U);
        f->rem = payload_rem;
        f->eof_box = eof_box;
        if (cc == MP4_FOURCC('s','t','s','d')) {
            /* FullBox: version/flags(4) + entry_count(4) = 8 Б перед записями. */
            prog->leaf = OMNIA_MP4_LEAF_SKIP;
            prog->leaf_rem = (eof_box || payload_rem >= 8U) ? 8U : payload_rem;
            prog->leaf_eof = false;
            memcpy(prog->leaf_type, type, 4U);
            prog->box_buf_len = 0U;
            prog->box_skip_need = 0U;
            prog->box_skip_done = 0U;
        } else if (cc == MP4_FOURCC('t','r','a','k')) {
            prog->in_trak = true;
            mp4_trak_clear(&prog->cur_trak);
        } else if (cc == MP4_FOURCC('m','d','i','a') && prog->in_trak) {
            prog->cur_trak.in_mdia = true;
        } else if (cc == MP4_FOURCC('m','o','o','f')) {
            prog->in_moof = true;
            prog->boxes_seen |= OMNIA_HLS_BOX_MOOF;
            prog->trun_count = 0U;
            prog->trun_idx = 0U;
        } else if (mp4_is_audio_sample_entry(type) && in_sample_entry_parent) {
            omnia_mp4_trak_t *tr = prog->in_trak ? &prog->cur_trak : &prog->audio;
            if (cc == MP4_FOURCC('m','p','4','a')) {
                tr->codec = OMNIA_HLS_MP4_AAC;
            } else if (cc == MP4_FOURCC('f','L','a','C')) {
                tr->codec = OMNIA_HLS_MP4_FLAC;
            } else if (cc == MP4_FOURCC('O','p','u','s')) {
                tr->codec = OMNIA_HLS_MP4_OPUS;
            }
            tr->mp4a_ver = 0U;
            tr->mp4a_ch = 0U;
            tr->mp4a_hz = 0U;
            tr->mp4a_hdr_need = 28U;
            prog->leaf = (cc == MP4_FOURCC('m','p','4','a'))
                ? OMNIA_MP4_LEAF_MP4A
                : (cc == MP4_FOURCC('f','L','a','C'))
                    ? OMNIA_MP4_LEAF_FLAC : OMNIA_MP4_LEAF_OPUS;
            prog->leaf_rem = (eof_box || payload_rem >= 28U) ? 28U : payload_rem;
            prog->leaf_eof = eof_box;
            memcpy(prog->leaf_type, type, 4U);
            prog->box_buf_len = 0U;
            prog->box_skip_need = 0U;
            prog->box_skip_done = 0U;
        }
        return true;
    }

    /* Листовой бокс: определяем нужен ли он нам или просто пропускаем. */
    prog->leaf = OMNIA_MP4_LEAF_SKIP;
    prog->leaf_rem = payload_rem;
    prog->leaf_eof = eof_box;
    memcpy(prog->leaf_type, type, 4U);
    prog->box_buf_len = 0U;
    prog->box_skip_need = 0U;
    prog->box_skip_done = 0U;

    omnia_mp4_trak_t *tr = prog->in_trak ? &prog->cur_trak : &prog->audio;

    if (cc == MP4_FOURCC('h','d','l','r') && strcmp(parent, "mdia") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_HDLR;
        prog->box_skip_need = 8U; /* version/flags(4) + pre_defined(4) -> 4CC */
    } else if (cc == MP4_FOURCC('s','t','s','c') && strcmp(parent, "stbl") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_STSC;
        tr->stsc_hdr_have = 0U;
        tr->stsc_expected = 0U;
        tr->stsc_parsed = 0U;
        tr->stsc_count = 0U;
    } else if (cc == MP4_FOURCC('s','t','s','z') && strcmp(parent, "stbl") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_STSZ;
        tr->stsz_hdr_have = 0U;
        tr->stsz_fixed = 0U;
        tr->stsz_expected = 0U;
        tr->stsz_parsed = 0U;
        tr->stsz_count = 0U;
    } else if (cc == MP4_FOURCC('s','t','c','o') && strcmp(parent, "stbl") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_STCO;
        tr->stco_is_64 = false;
        tr->stco_hdr_have = 0U;
        tr->stco_entry_have = 0U;
        tr->stco_expected = 0U;
        tr->stco_parsed = 0U;
        tr->stco_count = 0U;
    } else if (cc == MP4_FOURCC('c','o','6','4') && strcmp(parent, "stbl") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_CO64;
        tr->stco_is_64 = true;
        tr->stco_hdr_have = 0U;
        tr->stco_entry_have = 0U;
        tr->stco_expected = 0U;
        tr->stco_parsed = 0U;
        tr->stco_count = 0U;
    } else if (cc == MP4_FOURCC('e','s','d','s') &&
               (strcmp(parent, "mp4a") == 0 || strcmp(parent, "wave") == 0)) {
        prog->leaf = OMNIA_MP4_LEAF_ESDS;
    } else if (cc == MP4_FOURCC('d','f','L','a') && strcmp(parent, "fLaC") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_DFLA;
    } else if (cc == MP4_FOURCC('d','O','p','s') && strcmp(parent, "Opus") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_DOPS;
    } else if (cc == MP4_FOURCC('t','r','u','n') && strcmp(parent, "traf") == 0) {
        prog->leaf = OMNIA_MP4_LEAF_TRUN;
    }
    return true;
}

/* Продвижение по стеку контейнеров: потребляет 1..16 байт заголовка дочернего бокса. */
static void mp4_consume_child_hdr_byte(omnia_mp4_prog_t *prog, uint8_t b)
{
    if (prog->top_hdr_have < sizeof(prog->top_hdr)) {
        prog->top_hdr[prog->top_hdr_have++] = b;
    }
    uint64_t payload_rem = 0U;
    size_t consumed = 0U;
    if (!omnia_hls_box_payload(prog->top_hdr, prog->top_hdr_have,
                               &payload_rem, &consumed)) {
        return; /* ждём 16-й байт largesize */
    }
    prog->top_hdr_have = 0U;
    const uint32_t sz32 = hls_be32(prog->top_hdr);
    const bool eof_box = (sz32 == 0U);
    const uint8_t type[4] = {
        prog->top_hdr[4], prog->top_hdr[5], prog->top_hdr[6], prog->top_hdr[7]
    };
    /* Уменьшаем остаток всех открытых контейнеров на размер заголовка. */
    mp4_stack_consume_bytes(prog, (uint64_t)consumed);
    (void)mp4_enter_child_box(prog, type, payload_rem, eof_box);
    /* Если дочерний бокс пустой (size == 8), сразу завершаем его. */
    if (prog->leaf != OMNIA_MP4_LEAF_NONE && !prog->leaf_eof && prog->leaf_rem == 0U) {
        mp4_finish_leaf(prog);
        mp4_pop_containers(prog);
    } else if (prog->leaf == OMNIA_MP4_LEAF_NONE) {
        mp4_pop_containers(prog);
    }
}

/* Обработка одного байта полезной нагрузки листового бокса. */
static void mp4_feed_leaf_byte(omnia_mp4_prog_t *prog, uint8_t b)
{
    omnia_mp4_trak_t *tr = prog->in_trak ? &prog->cur_trak : &prog->audio;
    const omnia_mp4_leaf_kind_t leaf = prog->leaf;
    const size_t pos = prog->box_skip_done;

    switch (leaf) {
    case OMNIA_MP4_LEAF_SKIP:
        break;
    case OMNIA_MP4_LEAF_HDLR:
        if (pos >= prog->box_skip_need && prog->box_buf_len < 4U) {
            prog->box_buf[prog->box_buf_len++] = b;
            if (prog->box_buf_len == 4U) {
                tr->hdlr = mp4_fourcc(prog->box_buf);
            }
        }
        break;
    case OMNIA_MP4_LEAF_MP4A:
    case OMNIA_MP4_LEAF_FLAC:
    case OMNIA_MP4_LEAF_OPUS:
        if (prog->box_buf_len < 36U) {
            prog->box_buf[prog->box_buf_len++] = b;
        }
        if (leaf == OMNIA_MP4_LEAF_MP4A) {
            if (prog->box_buf_len == 10U) {
                tr->mp4a_ver = (uint8_t)(((uint16_t)prog->box_buf[8] << 8) | prog->box_buf[9]);
                if (tr->mp4a_ver == 1U) tr->mp4a_hdr_need = 44U;
                else if (tr->mp4a_ver == 2U) tr->mp4a_hdr_need = 64U;
                else tr->mp4a_hdr_need = 28U;
            } else if (prog->box_buf_len == 18U) {
                const uint32_t ch = ((uint32_t)prog->box_buf[16] << 8) | prog->box_buf[17];
                if (ch >= 1U && ch <= 7U) {
                    tr->mp4a_ch = (uint8_t)ch;
                    tr->adts_ch = (uint8_t)ch;
                }
            } else if (prog->box_buf_len == 26U) {
                const uint32_t hz = ((uint32_t)prog->box_buf[24] << 8) | prog->box_buf[25];
                if (hz >= 8000U && hz <= 96000U) {
                    tr->mp4a_hz = hz;
                    tr->adts_freq = hls_freq_index(hz);
                }
            }
        }
        break;
    case OMNIA_MP4_LEAF_ESDS:
    case OMNIA_MP4_LEAF_DFLA:
    case OMNIA_MP4_LEAF_DOPS:
        if (prog->box_buf_len < sizeof(prog->box_buf)) {
            prog->box_buf[prog->box_buf_len++] = b;
        }
        break;
    case OMNIA_MP4_LEAF_STSC:
        if (tr->stsc_hdr_have < 8U) {
            tr->stsc_hdr[tr->stsc_hdr_have++] = b;
            if (tr->stsc_hdr_have == 8U) {
                tr->stsc_expected = hls_be32(tr->stsc_hdr + 4U);
            }
        } else {
            const size_t rem_in_entry = (size_t)(tr->stsc_parsed % 12U);
            tr->stsc_hdr[rem_in_entry] = b;
            ++tr->stsc_parsed;
            if (rem_in_entry == 11U && tr->stsc_count < tr->stsc_expected) {
                omnia_mp4_stsc_entry_t *slot = mp4_stsc_slot(prog, prog->in_trak, tr->stsc_count);
                if (slot) {
                    slot->first_chunk = hls_be32(tr->stsc_hdr);
                    slot->samples_per_chunk = hls_be32(tr->stsc_hdr + 4U);
                    slot->sample_desc_idx = hls_be32(tr->stsc_hdr + 8U);
                    ++tr->stsc_count;
                }
            }
        }
        break;
    case OMNIA_MP4_LEAF_STSZ:
        if (tr->stsz_hdr_have < 12U) {
            tr->stsz_hdr[tr->stsz_hdr_have++] = b;
            if (tr->stsz_hdr_have == 12U) {
                tr->stsz_fixed = hls_be32(tr->stsz_hdr + 4U);
                tr->stsz_expected = hls_be32(tr->stsz_hdr + 8U);
                if (tr->stsz_fixed > 0U) {
                    tr->stsz_count = tr->stsz_expected;
                }
            }
        } else if (tr->stsz_fixed == 0U) {
            const size_t rem_in_u32 = (size_t)(tr->stsz_parsed % 4U);
            tr->stsz_hdr[rem_in_u32] = b;
            ++tr->stsz_parsed;
            if (rem_in_u32 == 3U && tr->stsz_count < tr->stsz_expected) {
                (void)mp4_stsz_push(prog, prog->in_trak, hls_be32(tr->stsz_hdr));
            }
        }
        break;
    case OMNIA_MP4_LEAF_STCO:
    case OMNIA_MP4_LEAF_CO64: {
        const size_t entry_sz = (leaf == OMNIA_MP4_LEAF_CO64) ? 8U : 4U;
        if (tr->stco_hdr_have < 8U) {
            tr->stco_hdr[tr->stco_hdr_have++] = b;
            if (tr->stco_hdr_have == 8U) {
                tr->stco_expected = hls_be32(tr->stco_hdr + 4U);
            }
        } else {
            tr->stco_entry_buf[tr->stco_entry_have++] = b;
            if (tr->stco_entry_have == entry_sz) {
                tr->stco_entry_have = 0U;
                if (tr->stco_count < tr->stco_expected) {
                    const uint64_t off = (entry_sz == 8U)
                        ? hls_be64(tr->stco_entry_buf) : (uint64_t)hls_be32(tr->stco_entry_buf);
                    (void)mp4_stco_push(prog, prog->in_trak, off);
                }
                ++tr->stco_parsed;
            }
        }
        break;
    }
    case OMNIA_MP4_LEAF_TRUN:
        if (prog->box_buf_len < sizeof(prog->box_buf)) {
            prog->box_buf[prog->box_buf_len++] = b;
        }
        break;
    default:
        break;
    }

    ++prog->box_skip_done;
    if (!prog->leaf_eof && prog->leaf_rem > 0U) --prog->leaf_rem;
    mp4_stack_consume_bytes(prog, 1U);

    /* Внутри mp4a/fLaC/Opus sample entry: как только дочитали фиксированный
     * AudioSampleEntry header (28/44/64 Б), переходим к дочерним боксам esds/dfLa/dOps. */
    if ((leaf == OMNIA_MP4_LEAF_MP4A || leaf == OMNIA_MP4_LEAF_FLAC ||
         leaf == OMNIA_MP4_LEAF_OPUS) &&
        pos + 1U >= tr->mp4a_hdr_need) {
        prog->leaf = OMNIA_MP4_LEAF_NONE;
        prog->box_buf_len = 0U;
        mp4_pop_containers(prog);
        return;
    }

    /* trun разбираем целиком при завершении листового бокса. */
    if (!prog->leaf_eof && prog->leaf_rem == 0U) {
        if (leaf == OMNIA_MP4_LEAF_TRUN && prog->box_buf_len >= 8U) {
            const uint32_t flags = ((uint32_t)prog->box_buf[1] << 16) |
                                   ((uint32_t)prog->box_buf[2] << 8) |
                                    (uint32_t)prog->box_buf[3];
            const uint32_t scnt = hls_be32(prog->box_buf + 4U);
            size_t ro = 8U;
            if (flags & 0x01U) ro += 4U;
            if (flags & 0x02U) ro += 4U;
            if (flags & 0x200U) {
                prog->trun_count = 0U;
                for (uint32_t i = 0U; i < scnt; ++i) {
                    const size_t sz_off = ro + ((flags & 0x100U) ? 4U : 0U);
                    if (sz_off + 4U > prog->box_buf_len) break;
                    if (!mp4_trun_push(prog, hls_be32(prog->box_buf + sz_off))) break;
                    ro = sz_off + 4U + ((flags & 0x400U) ? 4U : 0U) +
                         ((flags & 0x800U) ? 4U : 0U);
                }
            }
        }
        mp4_finish_leaf(prog);
        mp4_pop_containers(prog);
    }
}

/* --- выдача сэмплов из mdat в сжатое кольцо --- */

static bool mp4_prog_write(omnia_mp4_prog_t *prog, omnia_hls_seg_write_fn write,
                           void *user, const uint8_t *data, size_t len)
{
    if (len == 0U) return true;
    if (!write(user, data, len)) return false;
    prog->bytes_to_ring += (uint32_t)len;
    return true;
}

static bool mp4_begin_sample(omnia_mp4_prog_t *prog, uint32_t slen)
{
    if (slen > MP4_MAX_SAMPLE_BYTES) {
        prog->unsupported_codec = true;
        return false;
    }
    if (slen == 0U) {
        /* Пустой сэмпл-заполнитель в stsz — просто пропускаем, не ломая поток. */
        return false;
    }
    const omnia_mp4_trak_t *a = &prog->audio;
    if (a->codec == OMNIA_HLS_MP4_AAC) {
        uint8_t hdr[7];
        hls_adts_header_raw(a->adts_profile, a->adts_freq, a->adts_ch, hdr, slen + 7U);
        memcpy(prog->sample_hdr, hdr, 7U);
        prog->sample_hdr_len = 7U;
        prog->sample_hdr_sent = 0U;
        prog->sample_header_pending = true;
    } else if (a->codec == OMNIA_HLS_MP4_FLAC) {
        if (!a->has_streaminfo) {
            prog->unsupported_codec = true;
            return false;
        }
        if (!prog->audio.flac_header_sent) {
            memcpy(prog->sample_hdr, "fLaC", 4U);
            prog->sample_hdr[4] = 0x80U;
            prog->sample_hdr[5] = 0x00U;
            prog->sample_hdr[6] = 0x00U;
            prog->sample_hdr[7] = 0x22U;
            memcpy(prog->sample_hdr + 8U, a->streaminfo, OMNIA_HLS_STREAMINFO_BYTES);
            prog->sample_hdr_len = OMNIA_HLS_FLAC_PREFIX_BYTES;
            prog->sample_hdr_sent = 0U;
            prog->sample_header_pending = true;
            prog->audio.flac_header_sent = true;
        } else {
            prog->sample_header_pending = false;
            prog->sample_hdr_len = 0U;
            prog->sample_hdr_sent = 0U;
        }
    } else if (a->codec == OMNIA_HLS_MP4_OPUS) {
        if (!a->has_opus_head) {
            prog->unsupported_codec = true;
            return false;
        }
        /* Ogg-заголовки (OpusHead + OpusTags) пишутся при первом сэмпле. */
        const size_t hlen = mp4_ogg_build_pkt_hdr(prog, prog->sample_hdr, slen);
        prog->sample_hdr_len = hlen;
        prog->sample_hdr_sent = 0U;
        prog->sample_header_pending = true;
    } else {
        prog->unsupported_codec = true;
        return false;
    }
    prog->sample_rem = slen;
    prog->in_audio_sample = true;
    return true;
}

static void mp4_enter_mdat(omnia_mp4_prog_t *prog, uint64_t payload_rem, bool eof_box)
{
    prog->in_mdat = true;
    prog->mdat_rem = payload_rem;
    prog->mdat_eof = eof_box;
    prog->mdat_payload_start = prog->file_pos;
    prog->boxes_seen |= OMNIA_HLS_BOX_MDAT;
    prog->adts_passthrough_checked = false;
    prog->adts_sniff_len = 0U;

    const bool has_table =
        (prog->audio.stsz_fixed > 0U && prog->audio.stsz_count > 0U) ||
        (prog->audio.stsz_count > 0U && prog->audio.stco_count > 0U) ||
        (prog->audio.stsz_count > 0U && prog->audio.stsz_fixed == 0U && prog->audio.stco_count == 0U);

    if (prog->trun_count > 0U) {
        prog->mdat_mode = OMNIA_MP4_MDAT_FRAGMENT;
    } else if (has_table) {
        if (prog->audio.codec == OMNIA_HLS_MP4_NONE) {
            prog->unsupported_codec = true;
        }
        prog->mdat_mode = OMNIA_MP4_MDAT_TABLE;
        if (!prog->table_aligned && prog->audio.stco_count > 0U) {
            const uint64_t raw0 = mp4_stco_get(&prog->audio, 0U);
            if (raw0 < prog->mdat_payload_start && prog->cur_chunk_idx == 0U &&
                prog->cur_sample_idx == 0U) {
                prog->table_offset_delta =
                    (int64_t)prog->mdat_payload_start - (int64_t)raw0;
            } else {
                prog->table_offset_delta = 0;
            }
            prog->table_aligned = true;
            prog->next_audio_offset =
                (uint64_t)((int64_t)raw0 + prog->table_offset_delta);
            prog->chunk_pos_initialized = false;
            prog->chunk_samples_rem = 0U;
        }
    } else {
        prog->mdat_mode = OMNIA_MP4_MDAT_RAW;
    }
}

static bool mp4_feed_mdat(omnia_mp4_prog_t *prog, const uint8_t *data, size_t len,
                          size_t *consumed_out,
                          omnia_hls_seg_write_fn write, void *user)
{
    size_t off = 0U;
    while (off < len && prog->in_mdat) {
        if (!prog->mdat_eof && prog->mdat_rem == 0U) {
            prog->in_mdat = false;
            prog->top_state = OMNIA_MP4_TOP_HDR;
            prog->top_hdr_have = 0U;
            break;
        }
        size_t avail = len - off;
        if (!prog->mdat_eof && (uint64_t)avail > prog->mdat_rem) {
            avail = (size_t)prog->mdat_rem;
        }
        if (avail == 0U) break;

        if (prog->unsupported_codec) {
            off += avail;
            prog->file_pos += (uint64_t)avail;
            if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
            continue;
        }

        /* 1) Уже начатый аудио-сэмпл: досылаем заголовок + payload. */
        if (prog->in_audio_sample) {
            if (prog->audio.codec == OMNIA_HLS_MP4_OPUS &&
                !prog->audio.opus_ogg_hdr_sent) {
                if (!mp4_opus_write_headers(prog, write, user)) {
                    return false;
                }
            }
            if (prog->sample_header_pending) {
                const size_t left = prog->sample_hdr_len - prog->sample_hdr_sent;
                if (!mp4_prog_write(prog, write, user,
                                    prog->sample_hdr + prog->sample_hdr_sent, left)) {
                    if (consumed_out) *consumed_out = off;
                    return false;
                }
                prog->sample_hdr_sent += left;
                prog->sample_header_pending = false;
            }
            size_t take = avail;
            if ((uint64_t)take > (uint64_t)prog->sample_rem) {
                take = (size_t)prog->sample_rem;
            }
            if (!mp4_prog_write(prog, write, user, data + off, take)) {
                if (consumed_out) *consumed_out = off;
                return false;
            }
            off += take;
            prog->file_pos += (uint64_t)take;
            if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)take;
            prog->sample_rem -= (uint32_t)take;
            if (prog->sample_rem == 0U) {
                prog->in_audio_sample = false;
                ++prog->samples_emitted;
            }
            continue;
        }

        /* 2) Фрагментированный MP4 (moof/trun). */
        if (prog->mdat_mode == OMNIA_MP4_MDAT_FRAGMENT) {
            uint32_t slen = 0U;
            if (prog->trun_idx < prog->trun_count) {
                slen = mp4_trun_get(prog, prog->trun_idx++);
            } else if (prog->audio.stsz_fixed > 0U) {
                slen = prog->audio.stsz_fixed;
            } else {
                /* Хвост фрагмента после всех trun-сэмплов — пропускаем. */
                off += avail;
                prog->file_pos += (uint64_t)avail;
                if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
                continue;
            }
            if (!mp4_begin_sample(prog, slen)) continue;
            continue;
        }

        /* 3) Обычный прогрессивный MP4 с таблицей stsc/stsz/stco. */
        if (prog->mdat_mode == OMNIA_MP4_MDAT_TABLE) {
            const omnia_mp4_trak_t *a = &prog->audio;
            const bool have_more_samples =
                (a->stco_count > 0U)
                    ? ((a->stsz_fixed > 0U)
                        ? (prog->cur_chunk_idx < a->stco_count)
                        : (prog->cur_sample_idx < a->stsz_count))
                    : (prog->cur_sample_idx < a->stsz_count);
            if (!have_more_samples) {
                /* Все аудиосэмплы уже выданы — пропускаем хвост mdat. */
                off += avail;
                prog->file_pos += (uint64_t)avail;
                if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
                continue;
            }
            if (a->stco_count > 0U) {
                if (!prog->chunk_pos_initialized) {
                    if (prog->file_pos < prog->next_audio_offset) {
                        /* Пропуск не-аудио байт (обложка/видео) до начала чанка. */
                        const uint64_t gap = prog->next_audio_offset - prog->file_pos;
                        const size_t skip = ((uint64_t)avail > gap) ? (size_t)gap : avail;
                        off += skip;
                        prog->file_pos += (uint64_t)skip;
                        if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)skip;
                        continue;
                    }
                    prog->chunk_pos_initialized = true;
                    prog->chunk_samples_rem =
                        mp4_chunk_sample_count(a, prog->cur_chunk_idx);
                    if (prog->chunk_samples_rem == 0U) {
                        /* Битый/пустой чанк — пропускаем к следующему. */
                        prog->chunk_pos_initialized = false;
                        ++prog->cur_chunk_idx;
                        if (prog->cur_chunk_idx < a->stco_count) {
                            const uint64_t raw = mp4_stco_get(a, prog->cur_chunk_idx);
                            prog->next_audio_offset =
                                (uint64_t)((int64_t)raw + prog->table_offset_delta);
                        }
                        continue;
                    }
                } else if (prog->chunk_samples_rem == 0U) {
                    prog->chunk_pos_initialized = false;
                    ++prog->cur_chunk_idx;
                    if (prog->cur_chunk_idx < a->stco_count) {
                        const uint64_t raw = mp4_stco_get(a, prog->cur_chunk_idx);
                        prog->next_audio_offset =
                            (uint64_t)((int64_t)raw + prog->table_offset_delta);
                    } else {
                        prog->cur_sample_idx = a->stsz_count;
                    }
                    continue;
                } else {
                    --prog->chunk_samples_rem;
                }
            }
            const uint32_t slen = mp4_stsz_get(a, prog->cur_sample_idx);
            ++prog->cur_sample_idx;
            if (!mp4_begin_sample(prog, slen)) continue;
            continue;
        }

        /* 4) MDAT без таблицы сэмплов (RAW): FLAC / Opus / фиксированный AAC / ADTS. */
        if (prog->audio.codec == OMNIA_HLS_MP4_FLAC) {
            if (!prog->audio.has_streaminfo) {
                prog->unsupported_codec = true;
                continue;
            }
            if (!prog->audio.flac_header_sent) {
                uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES];
                memcpy(hdr, "fLaC", 4U);
                hdr[4] = 0x80U; hdr[5] = 0x00U; hdr[6] = 0x00U; hdr[7] = 0x22U;
                memcpy(hdr + 8U, prog->audio.streaminfo, OMNIA_HLS_STREAMINFO_BYTES);
                if (!mp4_prog_write(prog, write, user, hdr, sizeof(hdr))) {
                    if (consumed_out) *consumed_out = off;
                    return false;
                }
                prog->audio.flac_header_sent = true;
            }
            if (!mp4_prog_write(prog, write, user, data + off, avail)) {
                if (consumed_out) *consumed_out = off;
                return false;
            }
            off += avail;
            prog->file_pos += (uint64_t)avail;
            if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
            continue;
        }
        if (prog->audio.codec == OMNIA_HLS_MP4_OPUS) {
            if (!mp4_prog_write(prog, write, user, data + off, avail)) {
                if (consumed_out) *consumed_out = off;
                return false;
            }
            off += avail;
            prog->file_pos += (uint64_t)avail;
            if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
            continue;
        }
        if (prog->audio.codec == OMNIA_HLS_MP4_AAC && prog->audio.stsz_fixed > 0U) {
            if (!mp4_begin_sample(prog, prog->audio.stsz_fixed)) continue;
            continue;
        }
        if (prog->audio.codec == OMNIA_HLS_MP4_AAC) {
            if (!prog->adts_passthrough_checked) {
                const size_t need = 2U - prog->adts_sniff_len;
                const size_t take = (avail < need) ? avail : need;
                memcpy(prog->adts_sniff + prog->adts_sniff_len, data + off, take);
                prog->adts_sniff_len += take;
                if (prog->adts_sniff_len < 2U) {
                    off += take;
                    prog->file_pos += (uint64_t)take;
                    if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)take;
                    continue;
                }
                prog->adts_passthrough_checked = true;
                if (!(prog->adts_sniff[0] == 0xFFU &&
                      (prog->adts_sniff[1] & 0xF0U) == 0xF0U)) {
                    prog->unsupported_codec = true;
                    continue;
                }
                if (!mp4_prog_write(prog, write, user, prog->adts_sniff, 2U)) {
                    if (consumed_out) *consumed_out = off;
                    return false;
                }
            } else {
                if (!mp4_prog_write(prog, write, user, data + off, avail)) {
                    if (consumed_out) *consumed_out = off;
                    return false;
                }
            }
            off += avail;
            prog->file_pos += (uint64_t)avail;
            if (!prog->mdat_eof) prog->mdat_rem -= (uint64_t)avail;
            continue;
        }
        prog->unsupported_codec = true;
    }
    if (consumed_out) *consumed_out = off;
    return true;
}

bool omnia_mp4_prog_feed(omnia_mp4_prog_t *prog, const uint8_t *data, size_t len,
                         omnia_hls_seg_write_fn write, void *user)
{
    if (!prog) return false;
    if (len == 0U) return true;
    if (!data || !write) return false;

    size_t off = 0U;
    while (off < len) {
        if (prog->in_mdat) {
            size_t used = 0U;
            if (!mp4_feed_mdat(prog, data + off, len - off, &used, write, user)) {
                return false;
            }
            off += used;
            continue;
        }

        const uint8_t b = data[off++];
        ++prog->file_pos;

        if (prog->top_state == OMNIA_MP4_TOP_HDR) {
            if (prog->top_hdr_have < sizeof(prog->top_hdr)) {
                prog->top_hdr[prog->top_hdr_have++] = b;
            }
            uint64_t payload_rem = 0U;
            size_t consumed = 0U;
            if (!omnia_hls_box_payload(prog->top_hdr, prog->top_hdr_have,
                                       &payload_rem, &consumed)) {
                continue;
            }
            prog->top_hdr_have = 0U;
            memcpy(prog->top_box_type, prog->top_hdr + 4U, 4U);
            const uint32_t cc = mp4_fourcc((const uint8_t *)prog->top_box_type);
            const uint32_t sz32 = hls_be32(prog->top_hdr);
            const bool eof_box = (sz32 == 0U);
            if (cc == MP4_FOURCC('m','o','o','v') || cc == MP4_FOURCC('m','o','o','f')) {
                prog->top_state = OMNIA_MP4_TOP_CONTAINER;
                prog->stack_depth = 1U;
                memcpy(prog->stack[0].type, prog->top_box_type, 4U);
                prog->stack[0].rem = payload_rem;
                prog->stack[0].eof_box = eof_box;
                prog->in_trak = false;
                prog->in_moof = (cc == MP4_FOURCC('m','o','o','f'));
                if (prog->in_moof) {
                    prog->boxes_seen |= OMNIA_HLS_BOX_MOOF;
                    prog->trun_count = 0U;
                    prog->trun_idx = 0U;
                }
            } else if (cc == MP4_FOURCC('m','d','a','t')) {
                mp4_enter_mdat(prog, payload_rem, eof_box);
            } else {
                if (cc == MP4_FOURCC('f','t','y','p')) prog->boxes_seen |= OMNIA_HLS_BOX_FTYP;
                prog->top_box_rem = payload_rem;
                prog->top_box_eof = eof_box;
                if (!eof_box && payload_rem == 0U) {
                    prog->top_state = OMNIA_MP4_TOP_HDR;
                } else {
                    prog->top_state = OMNIA_MP4_TOP_SKIP;
                }
            }
        } else if (prog->top_state == OMNIA_MP4_TOP_SKIP) {
            if (!prog->top_box_eof && prog->top_box_rem > 0U) --prog->top_box_rem;
            if (!prog->top_box_eof && prog->top_box_rem == 0U) {
                prog->top_state = OMNIA_MP4_TOP_HDR;
                prog->top_hdr_have = 0U;
            }
        } else if (prog->top_state == OMNIA_MP4_TOP_CONTAINER) {
            if (prog->leaf != OMNIA_MP4_LEAF_NONE) {
                mp4_feed_leaf_byte(prog, b);
            } else {
                mp4_consume_child_hdr_byte(prog, b);
            }
        }
    }
    return true;
}

bool omnia_mp4_prog_flac_format(const omnia_mp4_prog_t *prog,
                                uint32_t *sample_rate_hz,
                                uint8_t *bits_per_sample,
                                uint8_t *channels)
{
    if (!prog || prog->audio.codec != OMNIA_HLS_MP4_FLAC ||
        !prog->audio.has_streaminfo) {
        return false;
    }
    return hls_streaminfo_parse(prog->audio.streaminfo,
                                sample_rate_hz, bits_per_sample, channels);
}

bool omnia_mp4_prog_saw_mdat(const omnia_mp4_prog_t *prog)
{
    return prog != NULL && (prog->boxes_seen & OMNIA_HLS_BOX_MDAT) != 0U;
}

bool omnia_mp4_prog_saw_ftyp(const omnia_mp4_prog_t *prog)
{
    return prog != NULL && (prog->boxes_seen & OMNIA_HLS_BOX_FTYP) != 0U;
}

bool omnia_mp4_prog_has_audio(const omnia_mp4_prog_t *prog)
{
    return prog != NULL && prog->bytes_to_ring > 0U;
}
