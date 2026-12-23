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
                                    /* ASC: object(5) freq(5) channel(4)… */
                                    const uint8_t obj =
                                        (uint8_t)((a[0] >> 3) & 0x1FU);
                                    const uint8_t freq = (uint8_t)(
                                        ((a[0] & 0x07U) << 2) |
                                        ((a[1] & 0xC0U) >> 6));
                                    const uint8_t cfg =
                                        (uint8_t)((a[1] >> 2) & 0x0FU);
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
static void hls_adts_header(const omnia_hls_mp4_session_t *session,
                            uint8_t out[7], uint32_t frame_len)
{
    if (frame_len > 8191U) frame_len = 8191U;
    out[0] = 0xFFu;
    out[1] = 0xF1u;   /* sync, MPEG-4, layer 0, protection absent */
    out[2] = (uint8_t)((session->adts_profile << 6) |
                       (session->adts_freq << 2) |
                       ((session->adts_ch >> 2) & 0x01u));
    out[3] = (uint8_t)(((session->adts_ch & 0x03u) << 6) |
                       ((frame_len >> 11) & 0x03u));
    out[4] = (uint8_t)((frame_len >> 3) & 0xFFu);
    out[5] = (uint8_t)(((frame_len & 0x07u) << 5) | 0x1Fu);
    out[6] = 0xFCu;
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
