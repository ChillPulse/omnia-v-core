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
    /* esds: fullbox + tag0x05 len2 + ASC {obj=2, freq=4, ch=2} = 0x11 0x08 */
    uint8_t esds_pl[8] = { 0,0,0,0, 0x05, 0x02, 0x11, 0x08 };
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
                     const omnia_hls_mp4_session_t *ss)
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

int main(void)
{
    test_box_payload_forms();
    test_raw_passthrough();
    test_mdat_size_zero_and_largesize();
    test_split_mdat_name();
    test_adts_wrapping_and_chunking();
    test_moof_overflow_passthrough();
    test_two_mdats_one_chunk();
    printf("test_hls_seg: OK\n");
    return 0;
}
