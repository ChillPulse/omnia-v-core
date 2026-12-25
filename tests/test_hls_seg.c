/* test_hls_seg.c — извлечение аудио из HLS/mp4-сегментов (боевой код
 * src/esp32/web/omnia_hls_seg.c):
 *   - три формы размера ISO BMFF: size>=8, size==1 (uint64 largesize),
 *     size==0 (mdat до конца ответа);
 *   - pass-through сырого потока (fLaC / OggS / ADTS 0xFFF) без потери
 *     уже прочитанных байт;
 *   - ADTS-wrapping сэмплов по trun/stsz перед каждым сэмплом;
 *   - split-мач "mdat" между чанками (carry) и неполный mdat-заголовок
 *     (pend, 8/16 байт);
 *   - moof > 8 КиБ: pass-through всего сегмента без потери/дубликатов. */
#include "omnia_hls_seg.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- collector: байты, ушедшие в "сжатое кольцо" ---- */
static uint8_t g_out[65536];
static size_t g_out_len;

static bool ring_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    assert(g_out_len + len <= sizeof(g_out));
    memcpy(g_out + g_out_len, data, len);
    g_out_len += len;
    return true;
}

static void ring_reset(void) { g_out_len = 0U; }

/* ---- фикстуры ---- */
static size_t put_box(uint8_t *o, const char *type,
                      const uint8_t *payload, size_t n)
{
    const uint32_t sz = (uint32_t)(8U + n);
    o[0] = (uint8_t)(sz >> 24); o[1] = (uint8_t)(sz >> 16);
    o[2] = (uint8_t)(sz >> 8);  o[3] = (uint8_t)sz;
    memcpy(o + 4, type, 4);
    if (n > 0U) memcpy(o + 8, payload, n);
    return 8U + n;
}

/* init: ftyp + moov{stbl{stsd[mp4a+esds AAC LC 44.1 stereo], stsz}} */
static size_t make_init(uint8_t *o)
{
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t n = put_box(o, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    /* Запись mp4a целиком: size + "mp4a" + AudioSampleEntry(28) + esds. */
    uint8_t entry[96];
    memset(entry, 0, sizeof(entry));
    memcpy(entry + 4, "mp4a", 4);
    entry[14] = 0; entry[15] = 1;           /* data_reference_index = 1 */
    entry[24] = 0; entry[25] = 2;           /* channelcount = 2 */
    entry[26] = 0; entry[27] = 16;          /* samplesize = 16 */
    entry[32] = 0xAC; entry[33] = 0x44;     /* samplerate Q16.16 = 44100 */
    /* esds: fullbox + tag0x05 len2 + ASC {obj=2, freq=4, ch=2} = 0x12 0x10 */
    uint8_t esds_pl[8] = { 0,0,0,0, 0x05, 0x02, 0x12, 0x10 };
    const size_t esds_n = put_box(entry + 36, "esds", esds_pl, sizeof(esds_pl));
    const size_t entry_n = 36U + esds_n;
    entry[0] = (uint8_t)(entry_n >> 24); entry[1] = (uint8_t)(entry_n >> 16);
    entry[2] = (uint8_t)(entry_n >> 8);  entry[3] = (uint8_t)entry_n;

    uint8_t stsd_pl[8 + 96];
    memset(stsd_pl, 0, 8);
    stsd_pl[7] = 1;                          /* entry_count = 1 */
    memcpy(stsd_pl + 8, entry, entry_n);
    uint8_t stsd_box[8 + 8 + 96];
    const size_t stsd_n = put_box(stsd_box, "stsd", stsd_pl, 8U + entry_n);

    uint8_t stsz_pl[24] = { 0 };
    stsz_pl[11] = 3;                         /* sample_count = 3 (sizes ниже) */
    stsz_pl[12] = 0; stsz_pl[13] = 0; stsz_pl[14] = 0; stsz_pl[15] = 100;
    stsz_pl[16] = 0; stsz_pl[17] = 0; stsz_pl[18] = 0; stsz_pl[19] = 50;
    stsz_pl[20] = 0; stsz_pl[21] = 0; stsz_pl[22] = 0; stsz_pl[23] = 30;
    uint8_t stsz_box[8 + 24];
    const size_t stsz_n = put_box(stsz_box, "stsz", stsz_pl, sizeof(stsz_pl));

    uint8_t stbl_pl[8 + 8 + 64 + 8 + 24];
    memcpy(stbl_pl, stsd_box, stsd_n);
    memcpy(stbl_pl + stsd_n, stsz_box, stsz_n);
    uint8_t stbl_box[8 + sizeof(stbl_pl)];
    const size_t stbl_n = put_box(stbl_box, "stbl", stbl_pl,
                                  stsd_n + stsz_n);
    uint8_t moov_box[8 + 8 + sizeof(stbl_pl)];
    const size_t moov_n = put_box(moov_box, "moov", stbl_box, stbl_n);
    memcpy(o + n, moov_box, moov_n);
    return n + moov_n;
}

/* media: ftyp + moof{traf{trun[sizes 100,50,30]}} + mdat{pattern} */
static size_t make_media(uint8_t *o)
{
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t n = put_box(o, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    uint8_t trun_pl[20] = { 0 };
    trun_pl[2] = 0x02;                      /* flags = 0x000200 (sizes) */
    trun_pl[7] = 3;                         /* sample_count = 3 */
    trun_pl[11] = 100; trun_pl[15] = 50; trun_pl[19] = 30;
    uint8_t trun_box[8 + 20];
    const size_t trun_n = put_box(trun_box, "trun", trun_pl, sizeof(trun_pl));
    uint8_t traf_pl[8 + 20];
    memcpy(traf_pl, trun_box, trun_n);
    uint8_t traf_box[8 + 8 + 20];
    const size_t traf_n = put_box(traf_box, "traf", traf_pl, trun_n);
    uint8_t moof_pl[8 + 8 + 20];
    memcpy(moof_pl, traf_box, traf_n);
    uint8_t moof_box[8 + sizeof(moof_pl)];
    const size_t moof_n = put_box(moof_box, "moof", moof_pl, traf_n);
    memcpy(o + n, moof_box, moof_n);
    n += moof_n;

    uint8_t payload[180];
    for (size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)(0xA0U + (i % 16U));
    }
    n += put_box(o + n, "mdat", payload, sizeof(payload));
    return n;
}

/* Ожидаемый ADTS-заголовок (LC/44100/stereo) — считаем отдельно от кода. */
static void expect_adts(size_t at, uint32_t frame_len)
{
    assert(g_out_len >= at + 7U);
    const uint8_t *h = g_out + at;
    assert(h[0] == 0xFF && (h[1] & 0xF6) == 0xF0);      /* sync + MPEG-4 */
    assert(((h[1] >> 1) & 0x03) == 0x00);               /* layer 0 */
    assert((h[1] & 0x01) == 0x01);                      /* protection absent */
    assert(((h[2] >> 6) & 0x03) == 1);                  /* profile AAC LC */
    assert(((h[2] >> 2) & 0x0F) == 4);                  /* 44100 */
    assert((((h[2] & 0x01) << 2) | ((h[3] >> 6) & 0x03)) == 2); /* stereo */
    const uint32_t got = (uint32_t)(((h[3] & 0x03) << 11) | (h[4] << 3) |
                                    ((h[5] >> 5) & 0x07));
    assert(got == frame_len);
    assert((h[6] & 0xFC) == 0xFC);                      /* buffer fullness */
}

static void feed_all(omnia_hls_seg_ctx_t *ctx, const uint8_t *buf, size_t n,
                     omnia_hls_mp4_session_t *ss)
{
    assert(omnia_hls_seg_feed(ctx, buf, n, ss, ring_write, NULL));
}

/* ---- тесты ---- */

static void test_box_payload_forms(void)
{
    uint8_t hdr[16];
    uint64_t left = 0;
    size_t used = 0;

    /* size >= 8: payload = size - 8 */
    memset(hdr, 0, sizeof(hdr));
    hdr[3] = 100;
    assert(omnia_hls_box_payload(hdr, 8, &left, &used));
    assert(left == 92 && used == 8);

    /* size == 1: uint64 largesize в следующих 8 байтах */
    memset(hdr, 0, sizeof(hdr));
    hdr[3] = 1;
    hdr[15] = 64;                       /* largesize = 64 → payload 48 */
    assert(omnia_hls_box_payload(hdr, 16, &left, &used));
    assert(left == 48 && used == 16);

    /* size == 0: mdat до конца HTTP-ответа */
    memset(hdr, 0, sizeof(hdr));
    assert(omnia_hls_box_payload(hdr, 8, &left, &used));
    assert(left == UINT64_MAX && used == 8);

    /* неполный заголовок */
    assert(!omnia_hls_box_payload(hdr, 4, &left, &used));
}

static void test_raw_passthrough(void)
{
    /* fLaC-сигнатура: весь сегмент уходит в кольцо байт-в-байт. */
    uint8_t raw[300];
    raw[0] = 'f'; raw[1] = 'L'; raw[2] = 'a'; raw[3] = 'C';
    for (size_t i = 4; i < sizeof(raw); ++i) raw[i] = (uint8_t)i;

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;

    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, raw, sizeof(raw), &ss);
    assert(g_out_len == sizeof(raw));
    assert(memcmp(g_out, raw, sizeof(raw)) == 0);
    assert(ctx.bytes_to_ring == sizeof(raw));
    assert((ctx.boxes_seen & OMNIA_HLS_BOX_RAW) != 0U);

    /* OggS */
    raw[0] = 'O'; raw[1] = 'g'; raw[2] = 'g'; raw[3] = 'S';
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, raw, sizeof(raw), &ss);
    assert(g_out_len == sizeof(raw) && memcmp(g_out, raw, sizeof(raw)) == 0);

    /* ADTS-MP3 sync 0xFFF? */
    raw[0] = 0xFF; raw[1] = 0xFB;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, raw, sizeof(raw), &ss);
    assert(g_out_len == sizeof(raw) && memcmp(g_out, raw, sizeof(raw)) == 0);

    /* не-mp4 сегмент (сырой URL) — пишется напрямую всегда */
    ring_reset();
    omnia_hls_seg_begin(&ctx, false, false);
    feed_all(&ctx, raw, 50, &ss);
    assert(g_out_len == 50 && memcmp(g_out, raw, 50) == 0);
}

static void test_mdat_size_zero_and_largesize(void)
{
    uint8_t seg[512];
    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;

    /* size == 0: mdat тянется до конца ответа. */
    uint8_t payload[300];
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)(i * 3);
    uint8_t hdr[8] = { 0, 0, 0, 0, 'm', 'd', 'a', 't' };
    memcpy(seg, hdr, 8);
    memcpy(seg + 8, payload, sizeof(payload));
    const size_t seg_n = 8 + sizeof(payload);

    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    /* два чанка — заголовок и тело разрезаны */
    feed_all(&ctx, seg, 5, &ss);
    feed_all(&ctx, seg + 5, seg_n - 5, &ss);
    assert(g_out_len == sizeof(payload));
    assert(memcmp(g_out, payload, sizeof(payload)) == 0);

    /* size == 1: uint64 largesize = 16 + payload. */
    const uint64_t ls = 16U + sizeof(payload);
    uint8_t hdr16[16] = { 0, 0, 0, 1, 'm', 'd', 'a', 't',
                          (uint8_t)(ls >> 56), (uint8_t)(ls >> 48),
                          (uint8_t)(ls >> 40), (uint8_t)(ls >> 32),
                          (uint8_t)(ls >> 24), (uint8_t)(ls >> 16),
                          (uint8_t)(ls >> 8), (uint8_t)ls };
    memcpy(seg, hdr16, 16);
    memcpy(seg + 16, payload, sizeof(payload));
    const size_t seg16 = 16 + sizeof(payload);

    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    /* обрезанный largesize-заголовок (pend) + продолжение */
    feed_all(&ctx, seg, 10, &ss);
    feed_all(&ctx, seg + 10, seg16 - 10, &ss);
    assert(g_out_len == sizeof(payload));
    assert(memcmp(g_out, payload, sizeof(payload)) == 0);
}

static void test_split_mdat_name(void)
{
    /* "mdat" разрезан на k байт в конце чанка и (4-k) в следующем. */
    uint8_t seg[512];
    const size_t seg_n = make_media(seg);
    const size_t mdat_at = seg_n - 8U - 180U;   /* позиция заголовка mdat */
    assert(memcmp(seg + mdat_at + 4, "mdat", 4) == 0);

    for (size_t k = 1; k <= 3; ++k) {
        const size_t cut = mdat_at + 4U + k;     /* внутри "mdat" */
        omnia_hls_mp4_session_t ss;
        omnia_hls_mp4_session_init(&ss);
        ss.codec = OMNIA_HLS_MP4_AAC;   /* ADTS-wrapping, как после init */
        omnia_hls_seg_ctx_t ctx;
        ring_reset();
        omnia_hls_seg_begin(&ctx, true, false);
        feed_all(&ctx, seg, cut, &ss);
        feed_all(&ctx, seg + cut, seg_n - cut, &ss);
        /* Ровно ADTS-обёрнутые сэмплы, байт-в-байт. */
        const uint8_t *payload = seg + mdat_at + 8U;
        assert(g_out_len == (7U + 100U) + (7U + 50U) + (7U + 30U));
        expect_adts(0, 107);
        expect_adts(107, 57);
        expect_adts(164, 37);
        assert(memcmp(g_out + 7, payload, 100) == 0);
        assert(memcmp(g_out + 114, payload + 100, 50) == 0);
        assert(memcmp(g_out + 171, payload + 150, 30) == 0);
    }
}

static void test_adts_wrapping_and_chunking(void)
{
    uint8_t init[512];
    const size_t init_n = make_init(init);
    uint8_t seg[512];
    const size_t seg_n = make_media(seg);

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);

    /* init: в кольцо ничего, но кодек/ADTS-параметры разбираются. */
    omnia_hls_seg_ctx_t ctx;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, true);
    feed_all(&ctx, init, init_n, &ss);
    assert(g_out_len == 0U);
    omnia_hls_mp4_parse_init(&ss, ctx.pre, ctx.pre_len);
    assert(ss.codec == OMNIA_HLS_MP4_AAC);
    assert(ss.adts_profile == 1);       /* AAC LC */
    assert(ss.adts_freq == 4);          /* 44100 */
    assert(ss.adts_ch == 2);            /* stereo */

    /* media одним чанком: ADTS + payload, границы по trun. */
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    const uint8_t *payload = seg + seg_n - 180U;
    assert(g_out_len == 201U);
    expect_adts(0, 107);
    expect_adts(107, 57);
    expect_adts(164, 37);
    assert(memcmp(g_out + 7, payload, 100) == 0);
    assert(memcmp(g_out + 114, payload + 100, 50) == 0);
    assert(memcmp(g_out + 171, payload + 150, 30) == 0);
    assert((ctx.boxes_seen & OMNIA_HLS_BOX_MOOF) != 0U);
    assert((ctx.boxes_seen & OMNIA_HLS_BOX_MDAT) != 0U);

    /* Те же байты при любом дроблении чанками (1..17 байт). */
    for (size_t step = 1; step <= 17; ++step) {
        uint8_t acc[512];
        size_t acc_n = 0;
        ring_reset();
        omnia_hls_seg_begin(&ctx, true, false);
        for (size_t off = 0; off < seg_n; off += step) {
            const size_t n = (seg_n - off < step) ? (seg_n - off) : step;
            assert(omnia_hls_seg_feed(&ctx, seg + off, n, &ss,
                                      ring_write, NULL));
        }
        (void)acc; (void)acc_n;
        assert(g_out_len == 201U);
        expect_adts(0, 107);
        assert(memcmp(g_out + 7, payload, 100) == 0);
        assert(memcmp(g_out + 114, payload + 100, 50) == 0);
        assert(memcmp(g_out + 171, payload + 150, 30) == 0);
    }
}

static void test_moof_overflow_passthrough(void)
{
    /* moof больше 8 КиБ: pass-through всего сегмента без потери байт. */
    uint8_t seg[16384 + 256];
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t n = put_box(seg, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    uint8_t trun_pl[20] = { 0 };
    trun_pl[2] = 0x02;
    trun_pl[7] = 1;
    trun_pl[11] = 10;
    uint8_t trun_box[8 + 20];
    const size_t trun_n = put_box(trun_box, "trun", trun_pl, sizeof(trun_pl));
    uint8_t traf_pl[8 + 20];
    memcpy(traf_pl, trun_box, trun_n);
    uint8_t traf_box[8 + sizeof(traf_pl)];
    const size_t traf_n = put_box(traf_box, "traf", traf_pl, trun_n);
    /* свободный хвост внутри moof раздувает бокс сверх 8 КиБ. */
    uint8_t free_pl[9000];
    memset(free_pl, 0x5A, sizeof(free_pl));
    uint8_t free_box[8 + sizeof(free_pl)];
    const size_t free_n = put_box(free_box, "free", free_pl, sizeof(free_pl));
    uint8_t moof_pl[sizeof(traf_box) + sizeof(free_box)];
    memcpy(moof_pl, traf_box, traf_n);
    memcpy(moof_pl + traf_n, free_box, free_n);
    uint8_t moof_box[8 + sizeof(moof_pl)];
    const size_t moof_n = put_box(moof_box, "moof", moof_pl, traf_n + free_n);
    memcpy(seg + n, moof_box, moof_n);
    n += moof_n;
    uint8_t payload[200];
    memset(payload, 0x3C, sizeof(payload));
    n += put_box(seg + n, "mdat", payload, sizeof(payload));

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, n, &ss);
    /* Ни один байт не потерян и не задвоен (включая уже накопленный пре). */
    assert(g_out_len == n);
    assert(memcmp(g_out, seg, n) == 0);
    assert(ctx.passthrough);
}

static void test_two_mdats_one_chunk(void)
{
    /* mdat кончается посреди чанка — следующий mdat в том же чанке. */
    uint8_t seg[600];
    size_t n = 0;
    uint8_t p1[120], p2[80];
    memset(p1, 0x11, sizeof(p1));
    memset(p2, 0x22, sizeof(p2));
    n += put_box(seg + n, "mdat", p1, sizeof(p1));
    n += put_box(seg + n, "mdat", p2, sizeof(p2));

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, n, &ss);
    assert(g_out_len == sizeof(p1) + sizeof(p2));
    assert(memcmp(g_out, p1, sizeof(p1)) == 0);
    assert(memcmp(g_out + sizeof(p1), p2, sizeof(p2)) == 0);
}

/* ---- Омнивородный HLS (пакет стабилизации эфира) ---- */

/* Инициатник fMP4 FLAC: ftyp + moov{... stsd[fLaC + dfLa(STREAMINFO)],
 * stsz}. STREAMINFO — валидные 34 байта: блок 4096, 44100 Гц, 16 бит,
 * 2 канала, дальше узнаваемый паттерн MD5. */
static const uint8_t g_si[34] = {
    0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x20, 0x00,
    0x0A, 0xC4, 0x42, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x99, 0xAA,
    0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09
};

/* Полезная нагрузка dfLa в разных упаковках (возвращает её длину). */
typedef enum {
    DFLA_FULLBOX_LAST,      /* version/flags(4) + 80 00 00 22 + SI (SomaFM) */
    DFLA_FULLBOX_MORE,      /* то же, но 00 00 00 22 + SI + VORBIS_COMMENT */
    DFLA_NO_VERSION,        /* нестандарт: 80 00 00 22 + SI */
    DFLA_VERSION_ONLY,      /* нестандарт: version(1) + SI */
    DFLA_GARBAGE,           /* 42 байта, не похожие на STREAMINFO */
} dfla_kind_t;

static size_t make_dfla(uint8_t *o, dfla_kind_t kind)
{
    size_t n = 0U;
    switch (kind) {
    case DFLA_FULLBOX_LAST:
    case DFLA_FULLBOX_MORE:
        memset(o, 0, 4U);
        n = 4U;
        /* fallthrough */
    case DFLA_NO_VERSION:
        o[n++] = (kind == DFLA_FULLBOX_MORE) ? 0x00U : 0x80U;
        o[n++] = 0x00U; o[n++] = 0x00U; o[n++] = 0x22U;
        break;
    case DFLA_VERSION_ONLY:
        o[n++] = 0x00U;
        break;
    case DFLA_GARBAGE:
        memset(o, 0, 42U);
        return 42U;
    }
    memcpy(o + n, g_si, sizeof(g_si));
    n += sizeof(g_si);
    if (kind == DFLA_FULLBOX_MORE) {
        static const uint8_t vc[12] = { 0x84, 0x00, 0x00, 0x08 };
        memcpy(o + n, vc, sizeof(vc));
        n += sizeof(vc);
    }
    return n;
}

static size_t make_flac_init(uint8_t *o, dfla_kind_t kind)
{
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t n = put_box(o, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    /* Запись fLaC: SampleEntry-36 Б + dfLa (упаковка — по kind). */
    uint8_t entry[128];
    memset(entry, 0, sizeof(entry));
    memcpy(entry + 4, "fLaC", 4);
    entry[14] = 0; entry[15] = 1;            /* data_reference_index = 1 */
    entry[24] = 0; entry[25] = 2;            /* channelcount = 2 */
    entry[26] = 0; entry[27] = 16;           /* samplesize = 16 */
    entry[32] = 0xAC; entry[33] = 0x44;      /* samplerate = 44100 */
    uint8_t dfla_pl[64];
    const size_t dfla_n = make_dfla(dfla_pl, kind);
    const size_t entry_n = 36U + put_box(entry + 36, "dfLa", dfla_pl, dfla_n);
    entry[0] = (uint8_t)(entry_n >> 24); entry[1] = (uint8_t)(entry_n >> 16);
    entry[2] = (uint8_t)(entry_n >> 8);  entry[3] = (uint8_t)entry_n;

    uint8_t stsd_pl[8 + 128];
    memset(stsd_pl, 0, 8);
    stsd_pl[7] = 1;
    memcpy(stsd_pl + 8, entry, entry_n);
    uint8_t stsd_box[8 + 8 + 128];
    const size_t stsd_n = put_box(stsd_box, "stsd", stsd_pl, 8U + entry_n);

    uint8_t stsz_pl[24] = { 0 };
    stsz_pl[11] = 1;                         /* sample_count = 1 */
    stsz_pl[15] = 50;                        /* size = 50 */
    uint8_t stsz_box[8 + 24];
    const size_t stsz_n = put_box(stsz_box, "stsz", stsz_pl, sizeof(stsz_pl));

    uint8_t stbl_pl[8 + 8 + 128 + 8 + 24];
    memcpy(stbl_pl, stsd_box, stsd_n);
    memcpy(stbl_pl + stsd_n, stsz_box, stsz_n);
    uint8_t stbl_box[8 + sizeof(stbl_pl)];
    const size_t stbl_n = put_box(stbl_box, "stbl", stbl_pl,
                                  stsd_n + stsz_n);
    uint8_t moov_box[8 + 8 + sizeof(stbl_pl)];
    const size_t moov_n = put_box(moov_box, "moov", stbl_box, stbl_n);
    memcpy(o + n, moov_box, moov_n);
    return n + moov_n;
}

/* Медиа fMP4 FLAC: ftyp + moof{traf{trun[1 сэмпл50 Б]}} + mdat(pattern) */
static size_t make_flac_media(uint8_t *o)
{
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t n = put_box(o, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    uint8_t trun_pl[16] = { 0 };
    trun_pl[2] = 0x02;                      /* flags = sizes */
    trun_pl[7] = 1;                         /* sample_count = 1 */
    trun_pl[11] = 50;                       /* size = 50 */
    uint8_t trun_box[8 + 16];
    const size_t trun_n = put_box(trun_box, "trun", trun_pl, sizeof(trun_pl));
    uint8_t traf_pl[8 + 16];
    memcpy(traf_pl, trun_box, trun_n);
    uint8_t traf_box[8 + 8 + 16];
    const size_t traf_n = put_box(traf_box, "traf", traf_pl, trun_n);
    uint8_t moof_pl[8 + 8 + 16];
    memcpy(moof_pl, traf_box, traf_n);
    uint8_t moof_box[8 + sizeof(moof_pl)];
    const size_t moof_n = put_box(moof_box, "moof", moof_pl, traf_n);
    memcpy(o + n, moof_box, moof_n);
    n += moof_n;

    uint8_t payload[50];
    for (size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)(0x60U + (i % 16U));
    }
    n += put_box(o + n, "mdat", payload, sizeof(payload));
    return n;
}

static void expect_flac_header(size_t at)
{
    assert(g_out_len >= at + 42U);
    const uint8_t *h = g_out + at;
    assert(memcmp(h, "fLaC", 4) == 0);
    assert(h[4] == 0x80U && h[5] == 0x00U && h[6] == 0x00U && h[7] == 0x22U);
    assert(memcmp(h + 8U, g_si, sizeof(g_si)) == 0);
}

static void test_flac_streaminfo_header(void)
{
    uint8_t init[512], seg[512];
    const size_t init_n = make_flac_init(init, DFLA_FULLBOX_LAST);
    const size_t seg_n = make_flac_media(seg);

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;

    /* init: STREAMINFO извлекается, в кольцо ничего не уходит. */
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, true);
    feed_all(&ctx, init, init_n, &ss);
    assert(g_out_len == 0U);
    omnia_hls_mp4_parse_init(&ss, ctx.pre, ctx.pre_len);
    assert(ss.codec == OMNIA_HLS_MP4_FLAC);
    assert(ss.has_streaminfo);
    assert(memcmp(ss.streaminfo, g_si, sizeof(g_si)) == 0);

    /* Первый медиа-сегмент: РОВНО42-байтовый префикс перед payload. */
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    assert(g_out_len == 42U + 50U);
    expect_flac_header(0);
    assert(memcmp(g_out + 42U, seg + seg_n - 50U, 50) == 0);

    /* Второй медиа-сегмент той же сессии: заголовок НЕ повторяется. */
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    assert(g_out_len == 50U);
    assert(memcmp(g_out, seg + seg_n - 50U, 50) == 0);

    /* DISCONTINUITY: сессия пересобрана (parse_init заново) → префикс
     * уходит перед первой мукой нового потока. */
    omnia_hls_mp4_parse_init(&ss, init, init_n);
    assert(ss.has_streaminfo && !ss.flac_header_sent);
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    assert(g_out_len == 42U + 50U);
    expect_flac_header(0);
}

/* Дефект SomaFM Groove Salad: dfLa — FullBox, STREAMINFO лежит с +8. Прежний
 * разбор брал его с +1 (сразу за version), и в кольцо уходил префикс с
 * мусорным форматом — декодер FLAC вставал сразу после первых байт. */
static void test_dfla_fullbox_offset(void)
{
    static const dfla_kind_t good[] = {
        DFLA_FULLBOX_LAST, DFLA_FULLBOX_MORE, DFLA_NO_VERSION, DFLA_VERSION_ONLY,
    };
    static const uint8_t magic[8] = { 'f','L','a','C', 0x80, 0x00, 0x00, 0x22 };
    uint8_t init[512], seg[512];
    const size_t seg_n = make_flac_media(seg);
    omnia_hls_mp4_session_t ss;
    omnia_hls_seg_ctx_t ctx;

    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); ++i) {
        const size_t init_n = make_flac_init(init, good[i]);
        omnia_hls_mp4_session_init(&ss);
        omnia_hls_mp4_parse_init(&ss, init, init_n);
        assert(ss.codec == OMNIA_HLS_MP4_FLAC && ss.has_streaminfo);
        assert(memcmp(ss.streaminfo, g_si, sizeof(g_si)) == 0);

        /* Формат для лога владельца — из того же STREAMINFO. */
        uint32_t hz = 0U;
        uint8_t bits = 0U, ch = 0U;
        assert(omnia_hls_flac_format(&ss, &hz, &bits, &ch));
        assert(hz == 44100U && bits == 16U && ch == 2U);

        /* Префикс — ровно 42 байта; неважно, был ли блок последним в dfLa:
         * в кольцо уходит один STREAMINFO, поэтому флаг last всегда 0x80. */
        uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES];
        assert(sizeof(hdr) == 42U);
        assert(omnia_hls_flac_prefix(&ss, hdr));
        assert(memcmp(hdr, magic, sizeof(magic)) == 0);
        assert(memcmp(hdr + 8, g_si, sizeof(g_si)) == 0);

        /* В кольце он стоит строго перед первым байтом mdat. */
        ring_reset();
        omnia_hls_seg_begin(&ctx, true, false);
        feed_all(&ctx, seg, seg_n, &ss);
        assert(g_out_len == 42U + 50U);
        assert(memcmp(g_out, hdr, sizeof(hdr)) == 0);
        assert(memcmp(g_out + 42U, seg + seg_n - 50U, 50) == 0);
    }

    /* Мусор вместо STREAMINFO: кодек известен, но ложный префикс не уходит. */
    const size_t bad_n = make_flac_init(init, DFLA_GARBAGE);
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_mp4_parse_init(&ss, init, bad_n);
    assert(ss.codec == OMNIA_HLS_MP4_FLAC && !ss.has_streaminfo);
    uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES];
    assert(!omnia_hls_flac_prefix(&ss, hdr));
    assert(!omnia_hls_flac_format(&ss, NULL, NULL, NULL));
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    assert(g_out_len == 50U);
}

/* ---- MPEG-TS: патч + PMT + PES → кольцо ---- */

static size_t ts_packet(uint8_t *o, uint16_t pid, bool pusi,
                        const uint8_t *pl, size_t pl_n)
{
    assert(pl_n <= 184U);
    memset(o, 0xFF, 188);
    o[0] = 0x47U;
    o[1] = (uint8_t)((pusi ? 0x40U : 0U) | ((pid >> 8) & 0x1FU));
    o[2] = (uint8_t)(pid & 0xFFU);
    o[3] = 0x10U;                            /* payload only, cc=0 */
    memcpy(o + 4U, pl, pl_n);
    return 188U;
}

static void test_mpeg_ts_demux(void)
{
    uint8_t buf[188 * 6];
    size_t n = 0;

    /* PAT (PID 0): один программ → PMT PID 0x100. */
    uint8_t pat[64];
    memset(pat, 0xFF, sizeof(pat));
    pat[0] = 0x00;                           /* pointer_field */
    pat[1] = 0x00;                           /* table_id = PAT */
    pat[2] = 0xB0; pat[3] = 0x0D;            /* section_length = 13 */
    pat[4] = 0x00; pat[5] = 0x01;            /* transport_stream_id */
    pat[6] = 0xC1;                           /* version 0, current */
    pat[7] = 0x00; pat[8] = 0x00;            /* section/last numbers */
    pat[9] = 0x00; pat[10] = 0x01;           /* program_number = 1 */
    pat[11] = 0xE1; pat[12] = 0x00;          /* PMT PID = 0x100 */
    n += ts_packet(buf + n, 0x0000, true, pat, 17);

    /* PMT (PID 0x100): один аудио-элемент AAC ADTS (0x0F) → PID 0x101. */
    uint8_t pmt[64];
    memset(pmt, 0xFF, sizeof(pmt));
    pmt[0] = 0x00;                           /* pointer_field */
    pmt[1] = 0x02;                           /* table_id = PMT */
    pmt[2] = 0xB0; pmt[3] = 0x12;            /* section_length = 18 */
    pmt[4] = 0x00; pmt[5] = 0x01;            /* program_number */
    pmt[6] = 0xC1;
    pmt[7] = 0x00; pmt[8] = 0x00;
    pmt[9] = 0xE1; pmt[10] = 0x00;           /* PCR PID (не важен) */
    pmt[11] = 0xF0; pmt[12] = 0x00;          /* program_info_length = 0 */
    pmt[13] = 0x0F;                          /* stream_type = AAC ADTS */
    pmt[14] = 0xE1; pmt[15] = 0x01;          /* elementary PID = 0x101 */
    pmt[16] = 0xF0; pmt[17] = 0x00;          /* ES_info_length = 0 */
    n += ts_packet(buf + n, 0x0100, true, pmt, 22);

    /* Чужой PID (PCR/видео) — демуксер обязан пропустить. */
    uint8_t junk[32];
    memset(junk, 0xAB, sizeof(junk));
    n += ts_packet(buf + n, 0x1000, false, junk, sizeof(junk));

    /* Аудио-PES (PID 0x101): ADTS-кадр57 Б (7+50).
     * packet_length = flags(2)+hdrlen(1)+PTS(5)+payload(57) = 65. */
    uint8_t pes[128];
    memset(pes, 0, sizeof(pes));
    pes[0] = 0x00; pes[1] = 0x00; pes[2] = 0x01;   /* start code */
    pes[3] = 0xC0;                                  /* PES audio */
    pes[4] = 0x00; pes[5] = 65;                     /* PES_packet_length */
    pes[6] = 0x80;                                  /* '10' + scramble0 */
    pes[7] = 0x80;                                  /* PTS_DTS_flags = 10 */
    pes[8] = 0x05;                                  /* PES_header_data_length */
    /* pes[9..13] — PTS (фиктивный, нули); payload с индекса 14. */
    const size_t adts_at = 9U + 5U;
    pes[adts_at + 0] = 0xFF; pes[adts_at + 1] = 0xF1;   /* AAC LC, 44100 */
    pes[adts_at + 2] = 0x50;                            /* profile/freq/ch */
    pes[adts_at + 3] = 0x40;                            /* ch=2, len hi */
    pes[adts_at + 4] = 0x00;
    pes[adts_at + 5] = 0x3C;                            /* len = 57 */
    pes[adts_at + 6] = 0xFC;
    memset(pes + adts_at + 7, 0x5A, 50);
    n += ts_packet(buf + n, 0x0101, true, pes, adts_at + 7U + 50U);
    assert(n == 188U * 4U);   /* PAT + PMT + чужой PID + аудио-PES */

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;
    ring_reset();
    omnia_hls_seg_begin_ts(&ctx);
    /* Чанками по100 Б — сборка пакетов не должна рваться. */
    for (size_t off = 0; off < n; off += 100U) {
        const size_t step = (n - off < 100U) ? (n - off) : 100U;
        assert(omnia_hls_seg_feed(&ctx, buf + off, step, &ss,
                                  ring_write, NULL));
    }
    assert(ctx.ts);
    assert(ctx.ts_pmt_pid == 0x0100U);
    assert(ctx.ts_audio_pid == 0x0101U);
    /* В кольцо ушли ТОЛЬКО PES-payload: ADTS-хвост +50 Б данных. */
    assert(g_out_len == 7U + 50U);
    assert(g_out[0] == 0xFF && (g_out[1] & 0xF6) == 0xF0);
    assert(memcmp(g_out + 7, pes + adts_at + 7, 50) == 0);

    /* MP3-ветка: stream_type 0x03 → свой audio PID, payload без ADTS. */
    pmt[13] = 0x03;                          /* stream_type = MP3 */
    n = 0;
    n += ts_packet(buf + n, 0x0000, true, pat, 17);
    n += ts_packet(buf + n, 0x0100, true, pmt, 22);
    uint8_t mp3pes[128];
    memset(mp3pes, 0, sizeof(mp3pes));
    mp3pes[0] = 0x00; mp3pes[1] = 0x00; mp3pes[2] = 0x01;
    mp3pes[3] = 0xC0;
    /* packet_length = flags(2)+hdrlen(1)+payload(32) = 35; без
     * необязательного заголовка payload начинается с индекса 9. */
    mp3pes[4] = 0x00; mp3pes[5] = 35;
    mp3pes[6] = 0x80; mp3pes[7] = 0x00; mp3pes[8] = 0x00;
    const size_t mp3_at = 9U;
    mp3pes[mp3_at + 0] = 0xFF; mp3pes[mp3_at + 1] = 0xFB;  /* MP3 sync */
    memset(mp3pes + mp3_at + 2, 0x33, 30);
    n += ts_packet(buf + n, 0x0101, true, mp3pes, mp3_at + 2U + 30U);

    ring_reset();
    omnia_hls_seg_begin_ts(&ctx);
    feed_all(&ctx, buf, n, &ss);
    assert(ctx.ts_audio_pid == 0x0101U);
    assert(g_out_len == 32U);
    assert(g_out[0] == 0xFF && g_out[1] == 0xFB);
}

/* ADTS: channelConfiguration 6 (5.1) упаковывается в 13 бит кадра. */
static void test_adts_channel_51(void)
{
    uint8_t init[512];
    const size_t init_n = make_init(init);
    uint8_t seg[512];
    const size_t seg_n = make_media(seg);

    omnia_hls_mp4_session_t ss;
    omnia_hls_mp4_session_init(&ss);
    omnia_hls_seg_ctx_t ctx;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, true);
    feed_all(&ctx, init, init_n, &ss);
    omnia_hls_mp4_parse_init(&ss, ctx.pre, ctx.pre_len);
    assert(ss.codec == OMNIA_HLS_MP4_AAC);

    /* Станция объявила 5.1 (channelConfiguration 6). */
    ss.adts_ch = 6U;
    ring_reset();
    omnia_hls_seg_begin(&ctx, true, false);
    feed_all(&ctx, seg, seg_n, &ss);
    assert(g_out_len == 201U);
    const uint8_t *h = g_out;
    assert(h[0] == 0xFF && (h[1] & 0xF6) == 0xF0);
    const uint32_t ch =
        (uint32_t)((((h[2] & 0x01U) << 2) | ((h[3] >> 6) & 0x03U)));
    assert(ch == 6U);   /* channelConfiguration 6 (5.1) в ADTS */
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}

/* hdlr box: FullBox(4) + pre_defined(4) + handler_type(4) + reserved(12) + name(1) */
static size_t make_hdlr(uint8_t *o, const char *htype)
{
    uint8_t pl[25];
    memset(pl, 0, sizeof(pl));
    memcpy(pl + 8, htype, 4);
    return put_box(o, "hdlr", pl, sizeof(pl));
}

/* Полный прогрессивный .m4a с видео-траком (который надо пропустить) и
 * аудио-траком AAC-LC (stsd->mp4a->wave->esds + stsc + stsz + stco + mdat). */
static void test_prog_m4a_aac_interleaved_and_chunked(void)
{
    uint8_t file[2048];
    memset(file, 0, sizeof(file));

    /* ftyp */
    uint8_t ftyp_pl[12] = { 'M','4','A',' ', 0,0,0,0, 'M','4','A',' ' };
    size_t off = put_box(file, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    /* --- видео-трак (hdlr='vide') — демуксер обязан его пропустить --- */
    uint8_t vhdlr[64];
    const size_t vhdlr_n = make_hdlr(vhdlr, "vide");
    uint8_t vmdia_pl[128];
    memcpy(vmdia_pl, vhdlr, vhdlr_n);
    uint8_t vmdia[136];
    const size_t vmdia_n = put_box(vmdia, "mdia", vmdia_pl, vhdlr_n);
    uint8_t vtrak[144];
    const size_t vtrak_n = put_box(vtrak, "trak", vmdia, vmdia_n);

    /* --- аудио-трак (hdlr='soun', mp4a->wave->esds AAC-LC 44.1kHz stereo) --- */
    uint8_t ahdlr[64];
    const size_t ahdlr_n = make_hdlr(ahdlr, "soun");

    uint8_t entry[128];
    memset(entry, 0, sizeof(entry));
    memcpy(entry + 4, "mp4a", 4);
    put_be16(entry + 14, 1U);          /* data_reference_index */
    put_be16(entry + 24, 2U);          /* channelcount = 2 */
    put_be16(entry + 26, 16U);         /* samplesize = 16 */
    put_be16(entry + 32, 0xAC44U);     /* samplerate = 44100 */
    /* QuickTime wave -> frma('mp4a') + esds {ASC: LC(2), freq=4 (44100), ch=2 => 0x11 0x08} */
    uint8_t frma_pl[4] = { 'm','p','4','a' };
    uint8_t frma_box[12];
    const size_t frma_n = put_box(frma_box, "frma", frma_pl, sizeof(frma_pl));
    uint8_t esds_pl[8] = { 0,0,0,0, 0x05, 0x02, 0x12, 0x10 };
    uint8_t esds_box[16];
    const size_t esds_n = put_box(esds_box, "esds", esds_pl, sizeof(esds_pl));
    uint8_t wave_pl[32];
    memcpy(wave_pl, frma_box, frma_n);
    memcpy(wave_pl + frma_n, esds_box, esds_n);
    uint8_t wave_box[44];
    const size_t wave_n = put_box(wave_box, "wave", wave_pl, frma_n + esds_n);
    memcpy(entry + 36, wave_box, wave_n);
    const size_t entry_n = 36U + wave_n;
    put_be32(entry, (uint32_t)entry_n);

    uint8_t stsd_pl[160];
    memset(stsd_pl, 0, 8);
    put_be32(stsd_pl + 4, 1U);
    memcpy(stsd_pl + 8, entry, entry_n);
    uint8_t stsd_box[176];
    const size_t stsd_n = put_box(stsd_box, "stsd", stsd_pl, 8U + entry_n);

    /* stsc: 1 chunk, 3 samples/chunk, desc=1 */
    uint8_t stsc_pl[20];
    memset(stsc_pl, 0, sizeof(stsc_pl));
    put_be32(stsc_pl + 4, 1U);         /* entry_count = 1 */
    put_be32(stsc_pl + 8, 1U);         /* first_chunk = 1 */
    put_be32(stsc_pl + 12, 3U);        /* samples_per_chunk = 3 */
    put_be32(stsc_pl + 16, 1U);        /* sample_desc_idx = 1 */
    uint8_t stsc_box[32];
    const size_t stsc_n = put_box(stsc_box, "stsc", stsc_pl, sizeof(stsc_pl));

    /* stsz: 3 samples (40, 0 [padding], 32) — проверяем и пропуск пустого сэмпла! */
    uint8_t stsz_pl[28];
    memset(stsz_pl, 0, sizeof(stsz_pl));
    put_be32(stsz_pl + 8, 3U);         /* sample_count = 3 */
    put_be32(stsz_pl + 12, 40U);
    put_be32(stsz_pl + 16, 0U);
    put_be32(stsz_pl + 20, 32U);
    uint8_t stsz_box[40];
    const size_t stsz_n = put_box(stsz_box, "stsz", stsz_pl, 12U + 12U);

    /* stco: смещение mdat вычислим сразу после сборки moov */
    uint8_t stco_pl[12];
    memset(stco_pl, 0, sizeof(stco_pl));
    put_be32(stco_pl + 4, 1U);         /* entry_count = 1 */
    uint8_t stco_box[20];
    const size_t stco_n = put_box(stco_box, "stco", stco_pl, sizeof(stco_pl));

    uint8_t stbl_pl[512];
    size_t stbl_pl_n = 0U;
    memcpy(stbl_pl + stbl_pl_n, stsd_box, stsd_n); stbl_pl_n += stsd_n;
    memcpy(stbl_pl + stbl_pl_n, stsc_box, stsc_n); stbl_pl_n += stsc_n;
    memcpy(stbl_pl + stbl_pl_n, stsz_box, stsz_n); stbl_pl_n += stsz_n;
    memcpy(stbl_pl + stbl_pl_n, stco_box, stco_n); stbl_pl_n += stco_n;
    uint8_t stbl_box[528];
    const size_t stbl_n = put_box(stbl_box, "stbl", stbl_pl, stbl_pl_n);

    uint8_t minf_box[544];
    const size_t minf_n = put_box(minf_box, "minf", stbl_box, stbl_n);

    uint8_t mdia_pl[640];
    size_t mdia_pl_n = 0U;
    memcpy(mdia_pl + mdia_pl_n, ahdlr, ahdlr_n);   mdia_pl_n += ahdlr_n;
    memcpy(mdia_pl + mdia_pl_n, minf_box, minf_n); mdia_pl_n += minf_n;
    uint8_t mdia_box[656];
    const size_t mdia_n = put_box(mdia_box, "mdia", mdia_pl, mdia_pl_n);

    uint8_t atrak_pl[672];
    memcpy(atrak_pl, mdia_box, mdia_n);
    uint8_t atrak_box[688];
    const size_t atrak_n = put_box(atrak_box, "trak", atrak_pl, mdia_n);

    uint8_t moov_pl[1024];
    size_t moov_pl_n = 0U;
    memcpy(moov_pl + moov_pl_n, vtrak, vtrak_n);   moov_pl_n += vtrak_n;
    memcpy(moov_pl + moov_pl_n, atrak_box, atrak_n); moov_pl_n += atrak_n;
    uint8_t moov_box[1040];
    const size_t moov_n = put_box(moov_box, "moov", moov_pl, moov_pl_n);

    /* Вычисляем точное смещение начала payload mdat (сразу после ftyp + moov + 8). */
    const uint32_t mdat_payload_off = (uint32_t)(off + moov_n + 8U);
    /* Находим stco внутри moov_box и прописываем mdat_payload_off. */
    size_t patched = 0U;
    for (size_t i = 0; i + 16U <= moov_n; ++i) {
        if (memcmp(moov_box + i, "stco", 4) == 0) {
            put_be32(moov_box + i + 12U, mdat_payload_off);
            patched = 1U;
            break;
        }
    }
    assert(patched == 1U);
    memcpy(file + off, moov_box, moov_n);
    off += moov_n;

    /* mdat payload: 40 байт (sample 0) + 32 байта (sample 2) = 72 байта */
    uint8_t mdat_pl[72];
    for (size_t i = 0; i < sizeof(mdat_pl); ++i) mdat_pl[i] = (uint8_t)(0x10U + i);
    off += put_box(file + off, "mdat", mdat_pl, sizeof(mdat_pl));

    omnia_mp4_prog_t *prog = (omnia_mp4_prog_t *)calloc(1U, sizeof(*prog));
    assert(prog != NULL);
    omnia_mp4_prog_begin(prog);
    ring_reset();

    /* Подаём крошечными чанками по 13 байт (жёсткий стресс границ боксов). */
    for (size_t pos = 0; pos < off; pos += 13U) {
        const size_t step = (off - pos < 13U) ? (off - pos) : 13U;
        assert(omnia_mp4_prog_feed(prog, file + pos, step, ring_write, NULL));
    }

    assert(!omnia_mp4_prog_unsupported(prog));
    assert(omnia_mp4_prog_saw_ftyp(prog));
    assert(omnia_mp4_prog_saw_mdat(prog));
    assert(omnia_mp4_prog_has_audio(prog));
    assert(omnia_mp4_prog_codec(prog) == OMNIA_HLS_MP4_AAC);

    uint8_t prof = 0, freq = 0, ch = 0;
    omnia_mp4_prog_aac_params(prog, &prof, &freq, &ch);
    assert(prof == 1U && freq == 4U && ch == 2U);

    /* 2 непустых сэмпла: (7 + 40) + (7 + 32) = 86 байт ADTS, без пустого сэмпла. */
    assert(g_out_len == 86U);
    expect_adts(0U, 40U + 7U);
    assert(memcmp(g_out + 7U, mdat_pl, 40U) == 0);
    expect_adts(47U, 32U + 7U);
    assert(memcmp(g_out + 54U, mdat_pl + 40U, 32U) == 0);

    /* Повторный begin() и reset() не текут. */
    omnia_mp4_prog_begin(prog);
    omnia_mp4_prog_reset(prog);
    free(prog);
}

/* Прогрессивный .mp4 с FLAC (stsd->fLaC->dfLa STREAMINFO) и сырым mdat. */
static void test_prog_mp4_flac_streaminfo_and_mdat(void)
{
    uint8_t file[1024];
    memset(file, 0, sizeof(file));

    uint8_t ftyp_pl[12] = { 'm','p','4','2', 0,0,0,0, 'i','s','o','m' };
    size_t off = put_box(file, "ftyp", ftyp_pl, sizeof(ftyp_pl));

    /* 34-байтовый STREAMINFO: 96000 Гц (20 бит), 24 бит (-1=23, 5 бит), 2 ch (-1=1, 3 бит) */
    uint8_t si[34];
    memset(si, 0, sizeof(si));
    /* min/max blocksize = 4096 */
    si[0] = 0x10; si[1] = 0x00; si[2] = 0x10; si[3] = 0x00;
    /* bytes 10..17: sample_rate(20)=96000(0x17700), channels(3)=1 (2ch), bps(5)=23 (24bit), total(36) */
    si[10] = 0x17;
    si[11] = 0x70;
    si[12] = 0x03; /* hz low 4 bits=0, ch-1=1 (001 << 1 = 010), bps top bit=1 */
    si[13] = 0x70; /* bps low 4 bits=7 (0111 << 4 = 0x70), bps=23 -> 24 bit */

    /* dfLa FullBox: version/flags(4) + metadata block hdr(4: 0x80 00 00 22) + STREAMINFO(34) */
    uint8_t dfla_pl[4U + 4U + 34U];
    memset(dfla_pl, 0, 4);
    dfla_pl[4] = 0x80; dfla_pl[5] = 0x00; dfla_pl[6] = 0x00; dfla_pl[7] = 0x22;
    memcpy(dfla_pl + 8, si, sizeof(si));
    uint8_t dfla_box[8U + sizeof(dfla_pl)];
    const size_t dfla_n = put_box(dfla_box, "dfLa", dfla_pl, sizeof(dfla_pl));

    /* fLaC AudioSampleEntry: 28 Б + dfLa */
    uint8_t flac_entry[8U + 28U + sizeof(dfla_box)];
    memset(flac_entry, 0, sizeof(flac_entry));
    memcpy(flac_entry + 4, "fLaC", 4);
    put_be16(flac_entry + 24, 2U);
    put_be16(flac_entry + 26, 24U);
    put_be32(flac_entry, (uint32_t)(36U + dfla_n));
    memcpy(flac_entry + 36, dfla_box, dfla_n);
    const size_t flac_entry_n = 36U + dfla_n;

    uint8_t stsd_pl[8U + sizeof(flac_entry)];
    memset(stsd_pl, 0, 8);
    put_be32(stsd_pl + 4, 1U);
    memcpy(stsd_pl + 8, flac_entry, flac_entry_n);
    uint8_t stsd_box[8U + sizeof(stsd_pl)];
    const size_t stsd_n = put_box(stsd_box, "stsd", stsd_pl, 8U + flac_entry_n);

    uint8_t hdlr_box[64];
    const size_t hdlr_n = make_hdlr(hdlr_box, "soun");
    uint8_t stbl_box[128];
    const size_t stbl_n = put_box(stbl_box, "stbl", stsd_box, stsd_n);
    uint8_t minf_box[144];
    const size_t minf_n = put_box(minf_box, "minf", stbl_box, stbl_n);
    uint8_t mdia_pl[256];
    memcpy(mdia_pl, hdlr_box, hdlr_n);
    memcpy(mdia_pl + hdlr_n, minf_box, minf_n);
    uint8_t mdia_box[272];
    const size_t mdia_n = put_box(mdia_box, "mdia", mdia_pl, hdlr_n + minf_n);
    uint8_t trak_box[288];
    const size_t trak_n = put_box(trak_box, "trak", mdia_box, mdia_n);
    uint8_t moov_box[304];
    const size_t moov_n = put_box(moov_box, "moov", trak_box, trak_n);

    memcpy(file + off, moov_box, moov_n);
    off += moov_n;

    uint8_t raw_frames[64];
    for (size_t i = 0; i < sizeof(raw_frames); ++i) raw_frames[i] = (uint8_t)(0x50U + i);
    off += put_box(file + off, "mdat", raw_frames, sizeof(raw_frames));

    omnia_mp4_prog_t *prog = (omnia_mp4_prog_t *)calloc(1U, sizeof(*prog));
    assert(prog != NULL);
    omnia_mp4_prog_begin(prog);
    ring_reset();

    for (size_t pos = 0; pos < off; pos += 11U) {
        const size_t step = (off - pos < 11U) ? (off - pos) : 11U;
        assert(omnia_mp4_prog_feed(prog, file + pos, step, ring_write, NULL));
    }

    assert(omnia_mp4_prog_codec(prog) == OMNIA_HLS_MP4_FLAC);
    assert(omnia_mp4_prog_has_streaminfo(prog));
    uint32_t hz = 0U;
    uint8_t bits = 0U, ch = 0U;
    assert(omnia_mp4_prog_flac_format(prog, &hz, &bits, &ch));
    assert(hz == 96000U && bits == 24U && ch == 2U);
    assert(g_out_len == OMNIA_HLS_FLAC_PREFIX_BYTES + sizeof(raw_frames));
    assert(memcmp(g_out, "fLaC", 4U) == 0);
    assert(g_out[7] == 0x22U);
    assert(memcmp(g_out + 8U, si, 34U) == 0);
    assert(memcmp(g_out + OMNIA_HLS_FLAC_PREFIX_BYTES, raw_frames, sizeof(raw_frames)) == 0);

    omnia_mp4_prog_reset(prog);
    free(prog);
}

/* Фрагментированный прогрессивный .mp4 (ftyp + moov + moof/trun + mdat) и
 * видео-only .mp4 (unsupported_codec == true). */
static void test_prog_mp4_fragmented_and_video_only(void)
{
    uint8_t init[512];
    const size_t init_n = make_init(init);
    uint8_t frag[512];
    const size_t frag_n = make_media(frag);

    omnia_mp4_prog_t *prog = (omnia_mp4_prog_t *)calloc(1U, sizeof(*prog));
    assert(prog != NULL);
    omnia_mp4_prog_begin(prog);
    ring_reset();

    assert(omnia_mp4_prog_feed(prog, init, init_n, ring_write, NULL));
    assert(omnia_mp4_prog_codec(prog) == OMNIA_HLS_MP4_AAC);
    assert(omnia_mp4_prog_feed(prog, frag, frag_n, ring_write, NULL));
    assert(!omnia_mp4_prog_unsupported(prog));
    assert(g_out_len == (100U + 7U) + (50U + 7U) + (30U + 7U));
    expect_adts(0U, 107U);
    expect_adts(107U, 57U);
    expect_adts(164U, 37U);

    /* Видео-only MP4 (только hdlr='vide') -> unsupported_codec = true. */
    uint8_t vfile[256];
    memset(vfile, 0, sizeof(vfile));
    uint8_t ftyp_pl[12] = { 'i','s','o','m', 0,0,0,1, 'i','s','o','m' };
    size_t off = put_box(vfile, "ftyp", ftyp_pl, sizeof(ftyp_pl));
    uint8_t vhdlr[64];
    const size_t vhdlr_n = make_hdlr(vhdlr, "vide");
    uint8_t vmdia[72];
    const size_t vmdia_n = put_box(vmdia, "mdia", vhdlr, vhdlr_n);
    uint8_t vtrak[80];
    const size_t vtrak_n = put_box(vtrak, "trak", vmdia, vmdia_n);
    uint8_t vmoov[96];
    const size_t vmoov_n = put_box(vmoov, "moov", vtrak, vtrak_n);
    memcpy(vfile + off, vmoov, vmoov_n);
    off += vmoov_n;
    uint8_t dummy[16] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    off += put_box(vfile + off, "mdat", dummy, sizeof(dummy));

    omnia_mp4_prog_begin(prog);
    ring_reset();
    assert(omnia_mp4_prog_feed(prog, vfile, off, ring_write, NULL));
    assert(omnia_mp4_prog_unsupported(prog));
    assert(!omnia_mp4_prog_has_audio(prog));
    assert(omnia_mp4_prog_codec(prog) == OMNIA_HLS_MP4_NONE);

    omnia_mp4_prog_reset(prog);
    free(prog);
}

int main(void)
{
    test_box_payload_forms();
    test_raw_passthrough();
    test_mdat_size_zero_and_largesize();
    test_split_mdat_name();
    test_adts_wrapping_and_chunking();
    test_moof_overflow_passthrough();
    test_two_mdats_one_chunk();
    test_flac_streaminfo_header();
    test_dfla_fullbox_offset();
    test_mpeg_ts_demux();
    test_adts_channel_51();
    test_prog_m4a_aac_interleaved_and_chunked();
    test_prog_mp4_flac_streaminfo_and_mdat();
    test_prog_mp4_fragmented_and_video_only();
    printf("test_hls_seg: OK\n");
    return 0;
}
