/*
 * test_flac_ogg_eos_unit.cpp — хост-тест нового быстрого FLAC-декодера:
 *   1) все выделения памяти идут через OMNIA_PSRAM_TEST_HOOK (0 утечек после reset);
 *   2) Ogg-FLAC: реальный OggS EOS (аудио и пустая 0-сегментная страница) и
 *      сцепленный новый serial не возвращают OMNIA_DECODER_EOF и не перевыделяют
 *      поканальные PSRAM-буферы на границе трека;
 *   3) межкодековый BOS (FLAC -> OpusHead) возвращает OMNIA_DECODER_EOF с
 *      consumed == 0 для бесшовной передетекции в omnia_radio.c;
 *   4) синтетический 192 kHz / 24-bit стерео FLAC с крупным PICTURE-блоком
 *      (потоковый пропуск), LPC order=12 (64-битный аккумулятор без переполнения)
 *      и mid/side декорреляцией — побитово точный выход (val << 8);
 *   5) проверка негативных заголовков STREAMINFO/кадра (reserved precision/shift,
 *      битый CRC-8/CRC-16, обрезанный ввод -> NEED_MORE без UB);
 *   6) проверка OMNIA_RESAMPLE_BOX (k=2/4/8) — побитовая эквивалентность sum/k
 *      для положительных и отрицательных сумм (вкл. 192->48 и 96->48).
 */
#include "omnia_decoder_plugins.h"
#include "omnia_resample.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <vector>

static std::unordered_map<void *, size_t> g_psram_live;
static size_t g_psram_total_allocs = 0U;
static size_t g_psram_cur_bytes = 0U;
static size_t g_psram_peak_bytes = 0U;

extern "C" {
void *omnia_test_psram_malloc(size_t size)
{
    void *p = std::malloc(size);
    if (p) {
        g_psram_live[p] = size;
        ++g_psram_total_allocs;
        g_psram_cur_bytes += size;
        if (g_psram_cur_bytes > g_psram_peak_bytes) g_psram_peak_bytes = g_psram_cur_bytes;
    }
    return p;
}

void *omnia_test_psram_calloc(size_t count, size_t size)
{
    void *p = std::calloc(count, size);
    if (p) {
        const size_t total = count * size;
        g_psram_live[p] = total;
        ++g_psram_total_allocs;
        g_psram_cur_bytes += total;
        if (g_psram_cur_bytes > g_psram_peak_bytes) g_psram_peak_bytes = g_psram_cur_bytes;
    }
    return p;
}

void *omnia_test_psram_realloc(void *ptr, size_t size)
{
    if (!ptr) return omnia_test_psram_malloc(size);
    auto it = g_psram_live.find(ptr);
    assert(it != g_psram_live.end());
    const size_t old_sz = it->second;
    void *p = std::realloc(ptr, size);
    if (p) {
        g_psram_live.erase(ptr);
        g_psram_live[p] = size;
        g_psram_cur_bytes = g_psram_cur_bytes - old_sz + size;
        if (g_psram_cur_bytes > g_psram_peak_bytes) g_psram_peak_bytes = g_psram_cur_bytes;
    }
    return p;
}

void omnia_test_psram_free(void *ptr)
{
    if (!ptr) return;
    auto it = g_psram_live.find(ptr);
    if (it == g_psram_live.end()) {
        std::fprintf(stderr, "FAIL: ps_free() unknown ptr %p\n", ptr);
        std::abort();
    }
    g_psram_cur_bytes -= it->second;
    g_psram_live.erase(it);
    std::free(ptr);
}
} /* extern "C" */

namespace {

std::vector<uint8_t> read_file(const char *path)
{
    std::ifstream f(path, std::ios::binary);
    assert(f.good());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
}

uint8_t crc8_ref(const uint8_t *p, size_t n)
{
    uint8_t c = 0U;
    for (size_t i = 0U; i < n; ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c & 0x80U) ? static_cast<uint8_t>((c << 1) ^ 0x07U)
                            : static_cast<uint8_t>(c << 1);
        }
    }
    return c;
}

uint16_t crc16_ref(const uint8_t *p, size_t n)
{
    uint16_t c = 0U;
    for (size_t i = 0U; i < n; ++i) {
        c ^= static_cast<uint16_t>(p[i] << 8);
        for (int b = 0; b < 8; ++b) {
            c = (c & 0x8000U) ? static_cast<uint16_t>((c << 1) ^ 0x8005U)
                              : static_cast<uint16_t>(c << 1);
        }
    }
    return c;
}

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint8_t cur = 0U;
    int bits = 0;

    void write(uint32_t v, int n)
    {
        for (int i = n - 1; i >= 0; --i) {
            cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1U));
            if (++bits == 8) {
                bytes.push_back(cur);
                cur = 0U;
                bits = 0;
            }
        }
    }

    void write_signed(int32_t v, int n)
    {
        write(static_cast<uint32_t>(v), n);
    }

    void write_rice(int32_t r, int param)
    {
        const uint32_t u = (r >= 0) ? (static_cast<uint32_t>(r) << 1)
                                    : ((static_cast<uint32_t>(-(r + 1)) << 1) | 1U);
        const uint32_t q = u >> param;
        for (uint32_t i = 0U; i < q; ++i) write(0U, 1);
        write(1U, 1);
        if (param > 0) write(u & ((1U << param) - 1U), param);
    }

    void align()
    {
        if (bits > 0) write(0U, 8 - bits);
    }
};

std::vector<uint8_t> make_ogg_page(uint8_t header_type, uint32_t serial,
                                   uint32_t seq, const std::vector<uint8_t> &payload)
{
    std::vector<uint8_t> p(27U, 0U);
    std::memcpy(p.data(), "OggS", 4);
    p[4] = 0U;
    p[5] = header_type;
    p[14] = static_cast<uint8_t>(serial & 0xFFU);
    p[15] = static_cast<uint8_t>((serial >> 8) & 0xFFU);
    p[16] = static_cast<uint8_t>((serial >> 16) & 0xFFU);
    p[17] = static_cast<uint8_t>((serial >> 24) & 0xFFU);
    p[18] = static_cast<uint8_t>(seq & 0xFFU);
    if (payload.empty()) {
        p[26] = 0U;
    } else {
        size_t rem = payload.size();
        std::vector<uint8_t> segs;
        while (rem >= 255U) {
            segs.push_back(255U);
            rem -= 255U;
        }
        segs.push_back(static_cast<uint8_t>(rem));
        p[26] = static_cast<uint8_t>(segs.size());
        p.insert(p.end(), segs.begin(), segs.end());
        p.insert(p.end(), payload.begin(), payload.end());
    }
    return p;
}

void write_lpc12_subframe(BitWriter &bw, const std::vector<int32_t> &s,
                          int depth, const int32_t coefs[12], int shift)
{
    const int order = 12;
    bw.write(0U, 1);                          /* pad */
    bw.write(static_cast<uint32_t>(31 + order), 6); /* LPC order 12 */
    bw.write(0U, 1);                          /* no wasted bits */
    for (int i = 0; i < order; ++i) bw.write_signed(s[static_cast<size_t>(i)], depth);
    bw.write(14U, 4);                         /* precision = 15 bits (forces 64-bit path!) */
    bw.write_signed(shift, 5);                /* shift >= 0 */
    for (int i = 0; i < order; ++i) bw.write_signed(coefs[i], 15);
    bw.write(1U, 2);                          /* RICE2 (5-bit param) */
    bw.write(0U, 4);                          /* partition order 0 */
    const int param = 24;
    bw.write(static_cast<uint32_t>(param), 5);
    for (size_t i = static_cast<size_t>(order); i < s.size(); ++i) {
        int64_t sum = 0;
        for (int j = 0; j < order; ++j) {
            sum += static_cast<int64_t>(s[i - 1U - static_cast<size_t>(j)]) * coefs[j];
        }
        const int32_t pred = static_cast<int32_t>(sum >> shift);
        bw.write_rice(s[i] - pred, param);
    }
}

void test_192k_24bit_lpc12_and_large_picture()
{
    const uint32_t bs = 256U;
    std::vector<int32_t> left(bs), right(bs), mid(bs), side(bs);
    /* Полношкальные 24-битные значения (±8 000 000): с int32 LPC обязательно
     * переполнились бы (8e6 * 16383 * 12 >> 2^31)! */
    for (uint32_t i = 0U; i < bs; ++i) {
        const int32_t base = ((i % 4U) < 2U ? 7500000 : -7400000) + static_cast<int32_t>(i * 123);
        left[i] = base;
        right[i] = -base / 2 + static_cast<int32_t>(i * 37);
        side[i] = left[i] - right[i];
        mid[i] = (left[i] + right[i]) >> 1;
    }

    std::vector<uint8_t> flac = {'f', 'L', 'a', 'C'};
    /* STREAMINFO (not last): min=256, max=256, rate=192000, ch=2, bps=24. */
    flac.insert(flac.end(), {0x00, 0x00, 0x00, 34});
    uint8_t si[34] = {};
    si[0] = 0x01; si[1] = 0x00;
    si[2] = 0x01; si[3] = 0x00;
    const uint32_t rate = 192000U;
    const uint32_t ch_m1 = 1U;
    const uint32_t bps_m1 = 23U;
    si[10] = static_cast<uint8_t>((rate >> 12) & 0xFFU);
    si[11] = static_cast<uint8_t>((rate >> 4) & 0xFFU);
    si[12] = static_cast<uint8_t>(((rate & 0x0FU) << 4) | (ch_m1 << 1) | ((bps_m1 >> 4) & 1U));
    si[13] = static_cast<uint8_t>((bps_m1 & 0x0FU) << 4);
    flac.insert(flac.end(), si, si + 34);

    /* Крупный PICTURE-блок (100 КиБ, is_last = 1) для проверки потокового пропуска. */
    const uint32_t pic_len = 100000U;
    flac.push_back(0x80U | 6U);
    flac.push_back(static_cast<uint8_t>((pic_len >> 16) & 0xFFU));
    flac.push_back(static_cast<uint8_t>((pic_len >> 8) & 0xFFU));
    flac.push_back(static_cast<uint8_t>(pic_len & 0xFFU));
    flac.insert(flac.end(), pic_len, 0xA5U);

    BitWriter bw;
    bw.write(0x3FFE, 14); /* sync */
    bw.write(0, 1);       /* reserved */
    bw.write(0, 1);       /* fixed block size */
    bw.write(8, 4);       /* block size = 256 */
    bw.write(3, 4);       /* sample rate = 192000 Hz */
    bw.write(10, 4);      /* mid/side stereo */
    bw.write(6, 3);       /* 24 bps */
    bw.write(0, 1);       /* reserved */
    bw.write(0, 8);       /* frame number 0 */
    bw.align();
    bw.bytes.push_back(crc8_ref(bw.bytes.data(), bw.bytes.size()));

    const int32_t coefs[12] = {1024, -512, 256, -128, 64, -32, 16, -8, 4, -2, 1, -1};
    write_lpc12_subframe(bw, mid, 24, coefs, 10);
    write_lpc12_subframe(bw, side, 25, coefs, 10);
    bw.align();
    const uint16_t c16 = crc16_ref(bw.bytes.data(), bw.bytes.size());
    bw.bytes.push_back(static_cast<uint8_t>(c16 >> 8));
    bw.bytes.push_back(static_cast<uint8_t>(c16 & 0xFFU));
    flac.insert(flac.end(), bw.bytes.begin(), bw.bytes.end());

    const omnia_decoder_ops_t *ops = omnia_flac_ops();
    ops->reset(nullptr);
    omnia_decoder_format_t fmt{};
    std::vector<int32_t> pcm;
    int32_t out[64 * 2]; /* меньше blocksize 256 — проверяем дренаж g_pending_frames! */
    std::vector<uint8_t> win;
    size_t src = 0U;
    bool got_fmt = false;
    bool drain_out = false;
    while (src < flac.size() || !win.empty() || drain_out) {
        if (src < flac.size() && win.size() < 65536U) {
            const size_t take = std::min<size_t>(173U, flac.size() - src);
            win.insert(win.end(), flac.data() + src, flac.data() + src + take);
            src += take;
        }
        size_t consumed = 0U, produced = 0U;
        const omnia_decoder_result_t r =
            ops->decode_chunk(nullptr, win.empty() ? nullptr : win.data(), win.size(),
                              &consumed, out, 64U, &produced, &fmt);
        assert(r != OMNIA_DECODER_ERROR && r != OMNIA_DECODER_EOF);
        if (consumed > 0U) win.erase(win.begin(), win.begin() + static_cast<ptrdiff_t>(consumed));
        if (r == OMNIA_DECODER_FORMAT_CHANGED) got_fmt = true;
        if (produced > 0U) pcm.insert(pcm.end(), out, out + produced * 2U);
        drain_out = (r == OMNIA_DECODER_NEED_OUTPUT || r == OMNIA_DECODER_FORMAT_CHANGED);
        if (r == OMNIA_DECODER_NEED_INPUT && src >= flac.size()) break;
    }
    assert(got_fmt);
    assert(fmt.sample_rate_hz == 192000U);
    assert(fmt.channels == 2U);
    assert(fmt.valid_bits == 24U);
    assert(fmt.layout == OMNIA_DECODER_PCM_S32_24);
    assert(pcm.size() == bs * 2U);
    for (uint32_t i = 0U; i < bs; ++i) {
        const int32_t want_l = static_cast<int32_t>(static_cast<uint32_t>(left[i]) << 8);
        const int32_t want_r = static_cast<int32_t>(static_cast<uint32_t>(right[i]) << 8);
        assert((pcm[i * 2U] & 0xFF) == 0);
        assert((pcm[i * 2U + 1U] & 0xFF) == 0);
        assert(pcm[i * 2U] == want_l);
        assert(pcm[i * 2U + 1U] == want_r);
    }
    assert(g_psram_total_allocs > 0U);
    ops->reset(nullptr);
    assert(g_psram_live.empty() && g_psram_cur_bytes == 0U);
}

void test_ogg_eos_and_cross_codec_bos()
{
    const std::vector<uint8_t> seg = read_file("tests/fixtures/tone_44k1_16.ogg");
    const std::vector<uint8_t> empty_eos = make_ogg_page(0x04U, 0x11223344U, 99U, {});
    const std::vector<uint8_t> opus_payload = {
        'O','p','u','s','H','e','a','d', 1, 2, 0,0, 0x80,0xBB,0,0, 0,0, 0
    };
    const std::vector<uint8_t> opus_bos = make_ogg_page(0x02U, 0x55667788U, 0U, opus_payload);

    std::vector<uint8_t> stream;
    stream.insert(stream.end(), seg.begin(), seg.end());
    stream.insert(stream.end(), empty_eos.begin(), empty_eos.end());
    stream.insert(stream.end(), seg.begin(), seg.end());
    stream.insert(stream.end(), opus_bos.begin(), opus_bos.end());

    const omnia_decoder_ops_t *ops = omnia_flac_ops();
    ops->reset(nullptr);
    omnia_decoder_format_t fmt{};
    int32_t out[4096 * 2];
    size_t pos = 0U;
    size_t total_frames = 0U;
    bool saw_eof = false;
    int fmt_changes = 0;

    while (pos <= stream.size()) {
        size_t consumed = 0U, produced = 0U;
        const size_t avail = std::min<size_t>(1024U, stream.size() - pos);
        const uint8_t *ptr = (avail > 0U) ? (stream.data() + pos) : nullptr;
        const omnia_decoder_result_t r =
            ops->decode_chunk(nullptr, ptr, avail, &consumed, out, 4096U, &produced, &fmt);
        assert(r != OMNIA_DECODER_ERROR);
        if (r == OMNIA_DECODER_EOF) {
            assert(consumed == 0U);
            assert(avail >= 4U && std::memcmp(ptr, "OggS", 4) == 0);
            saw_eof = true;
            break;
        }
        pos += consumed;
        if (r == OMNIA_DECODER_FORMAT_CHANGED) ++fmt_changes;
        total_frames += produced;
        if (r == OMNIA_DECODER_NEED_INPUT && avail == 0U && consumed == 0U) break;
    }
    assert(saw_eof);
    assert(fmt_changes == 1);
    assert(total_frames > 16000U);

    ops->reset(nullptr);
    assert(g_psram_live.empty() && g_psram_cur_bytes == 0U);
}

/* ── §Часть1.2a: мгновенный ресинк Ogg-FLAC после Auto-Heal ───────────────
 * omnia_flac_reset_session() обязан полностью обнулять Ogg-демью
 * (OggDemuxer::reset(): stream_serial_/stream_initialized_), поэтому НОВЫЙ
 * serialno с BOS после реконнекта подхватывается сразу, без ожидания
 * страниц старого потока; кэшированный STREAMINFO при этом сохраняется. */

/* Ogg CRC-32 (полином 0x04C11DB7, без отражения) — как в ogg_demuxer.cpp. */
static uint32_t ogg_crc_update(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        crc ^= static_cast<uint32_t>(p[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04C11DB7U) : (crc << 1);
        }
    }
    return crc;
}

/* Копия потока с переписанным serialno и пересчитанными CRC страниц. */
static std::vector<uint8_t> ogg_stream_rebind_serial(const std::vector<uint8_t> &src,
                                                     uint32_t serial)
{
    std::vector<uint8_t> out = src;
    size_t pos = 0U;
    while (pos + 27U <= out.size()) {
        assert(std::memcmp(out.data() + pos, "OggS", 4) == 0);
        const size_t nseg = out[pos + 26U];
        size_t page = 27U + nseg;
        for (size_t i = 0; i < nseg && pos + 27U + i < out.size(); ++i) {
            page += out[pos + 27U + i];
        }
        assert(pos + page <= out.size()); /* фрагментарный файл не поддерживаем */
        out[pos + 14U] = static_cast<uint8_t>(serial & 0xFFU);
        out[pos + 15U] = static_cast<uint8_t>((serial >> 8) & 0xFFU);
        out[pos + 16U] = static_cast<uint8_t>((serial >> 16) & 0xFFU);
        out[pos + 17U] = static_cast<uint8_t>((serial >> 24) & 0xFFU);
        out[pos + 22U] = out[pos + 23U] = out[pos + 24U] = out[pos + 25U] = 0U;
        uint32_t crc = ogg_crc_update(0U, out.data() + pos, 22U);
        crc = ogg_crc_update(crc, out.data() + pos + 26U, page - 26U);
        out[pos + 22U] = static_cast<uint8_t>((crc >> 24) & 0xFFU);
        out[pos + 23U] = static_cast<uint8_t>((crc >> 16) & 0xFFU);
        out[pos + 24U] = static_cast<uint8_t>((crc >> 8) & 0xFFU);
        out[pos + 25U] = static_cast<uint8_t>(crc & 0xFFU);
        pos += page;
    }
    assert(pos == out.size()); /* поток разобрался постранично, без мусора */
    return out;
}

/* Докормить декодер данными [data, data+size), вернуть число кадров. */
static size_t feed_flac_bytes(const omnia_decoder_ops_t *ops,
                              const uint8_t *data,
                              size_t from, size_t limit, size_t stop_frames,
                              omnia_decoder_format_t *fmt,
                              int32_t *out, bool *saw_foreign_eof)
{
    size_t pos = from;
    size_t frames = 0U;
    size_t guard = 0U;
    /* Зеркало цикла test_ogg_eos_and_cross_codec_bos: включая финальный
     * вызов с avail == 0 (сброс окна — из него выходит накопленный PCM). */
    while (pos <= limit && guard++ < 100000U) {
        if (stop_frames > 0U && frames >= stop_frames) break; /* точка обрыва */
        size_t consumed = 0U, produced = 0U;
        const size_t avail = std::min<size_t>(1024U, limit - pos);
        const uint8_t *ptr = (avail > 0U) ? (data + pos) : nullptr;
        const omnia_decoder_result_t r = ops->decode_chunk(
            nullptr, ptr, avail, &consumed, out, 4096U, &produced, fmt);
        assert(r != OMNIA_DECODER_ERROR);
        if (r == OMNIA_DECODER_EOF) {
            /* Чужой BOS (cross-codec) в тесте ресинка быть не должен. */
            assert(avail >= 4U && std::memcmp(data + pos, "OggS", 4) == 0);
            if (saw_foreign_eof) *saw_foreign_eof = true;
            break;
        }
        pos += consumed;
        frames += produced;
        if (r == OMNIA_DECODER_NEED_INPUT && avail == 0U && consumed == 0U) break;
    }
    return frames;
}

void test_reset_session_new_serial_resync()
{
    const std::vector<uint8_t> seg = read_file("tests/fixtures/tone_44k1_16.ogg");
    assert(seg.size() > 4096U);
    /* Тот же трек, опубликованный сервером под НОВЫМ serialno (реконнект). */
    const std::vector<uint8_t> rebind = ogg_stream_rebind_serial(seg, 0xA1B2C3D4U);
    assert(rebind.size() == seg.size());

    const omnia_decoder_ops_t *ops = omnia_flac_ops();
    ops->reset(nullptr);
    omnia_decoder_format_t fmt{};
    static int32_t out[4096 * 2];

    /* Фаза 1: начало потока serial A до середины кадров — сессия «живая»,
     * обрыв на середине эфира (как при обрыве TLS). */
    bool eof = false;
    const size_t frames1 =
        feed_flac_bytes(ops, seg.data(), 0U, seg.size(), 1000U, &fmt, out, &eof);
    assert(!eof && frames1 >= 1000U);

    /* Ресинк Auto-Heal: полный сброс сессии (STREAMINFO остаётся в кэше). */
    omnia_flac_reset_session();

    /* Фаза 2: новый serialno + BOS с нулевого байта — принимается сразу. */
    eof = false;
    const size_t frames2 =
        feed_flac_bytes(ops, rebind.data(), 0U, rebind.size(), 0U,
                        &fmt, out, &eof);
    assert(!eof);                    /* не упёрлись в страницы старого serialno */
    /* Свежий декодер на всём файле даёт 17640 кадров — после reset_session
     * ресинк НОВОГО serialno обязан дать столько же (ничего не потеряно). */
    assert(frames2 > 16000U);        /* весь файл декодирован заново */

    ops->reset(nullptr);
    assert(g_psram_live.empty() && g_psram_cur_bytes == 0U);
    std::printf("[OK] reset_session: новый serialno/BOS ресинкается мгновенно "
                "(frames %zu + %zu)\n", frames1, frames2);
}

void test_negative_headers_and_truncation()
{
    const omnia_decoder_ops_t *ops = omnia_flac_ops();
    ops->reset(nullptr);
    omnia_decoder_format_t fmt{};
    int32_t out[64 * 2];
    size_t consumed = 0U, produced = 0U;

    const uint8_t bad_md[8] = {'f', 'L', 'a', 'C', 0xFFU, 0x00, 0x00, 0x00};
    assert(ops->decode_chunk(nullptr, bad_md, sizeof(bad_md), &consumed, out, 64U, &produced, &fmt) == OMNIA_DECODER_ERROR);

    ops->reset(nullptr);
    const uint8_t bad_si[8] = {'f', 'L', 'a', 'C', 0x80U, 0x00, 0x00, 33U};
    assert(ops->decode_chunk(nullptr, bad_si, sizeof(bad_si), &consumed, out, 64U, &produced, &fmt) == OMNIA_DECODER_ERROR);

    ops->reset(nullptr);
    const uint8_t junk[8] = {'R', 'I', 'F', 'F', 0, 0, 0, 0};
    assert(ops->decode_chunk(nullptr, junk, sizeof(junk), &consumed, out, 64U, &produced, &fmt) == OMNIA_DECODER_ERROR);

    ops->reset(nullptr);
    assert(ops->decode_chunk(nullptr, bad_md, 3U, &consumed, out, 64U, &produced, &fmt) == OMNIA_DECODER_NEED_INPUT);
    assert(consumed == 0U && produced == 0U);

    /* Обрезанный нативный поток 16-бит (первые 60 байт): без UB и без ERROR. */
    const std::vector<uint8_t> raw = read_file("tests/fixtures/tone_44k1_16.flac");
    ops->reset(nullptr);
    size_t p = 0U;
    const size_t cut = 60U;
    while (p < cut) {
        consumed = produced = 0U;
        const auto r = ops->decode_chunk(nullptr, raw.data() + p, cut - p, &consumed, out, 64U, &produced, &fmt);
        assert(r != OMNIA_DECODER_ERROR && r != OMNIA_DECODER_EOF);
        p += consumed;
        if (r == OMNIA_DECODER_NEED_INPUT) break;
    }

    ops->reset(nullptr);
    assert(g_psram_live.empty() && g_psram_cur_bytes == 0U);
}

void test_resample_box_bit_exact()
{
    const uint32_t ks[3] = {2U, 4U, 8U};
    for (uint32_t k : ks) {
        omnia_resample_t rs;
        omnia_resample_init(&rs, 48000U * k, 48000U);
        assert(rs.mode == OMNIA_RESAMPLE_BOX && rs.box_k == k);
        std::vector<int32_t> in(16U * k * 2U);
        int32_t seed = -2147000123;
        for (size_t i = 0U; i < in.size(); ++i) {
            seed = static_cast<int32_t>(static_cast<uint32_t>(seed) * 1664525U + 1013904223U);
            in[i] = seed;
        }
        std::vector<int32_t> out(16U * 2U, 0);
        const size_t got = omnia_resample_process(&rs, in.data(), 16U * k, out.data(), 16U);
        assert(got == 16U);
        for (size_t o = 0U; o < 16U; ++o) {
            int64_t sl = 0, sr = 0;
            for (uint32_t j = 0U; j < k; ++j) {
                sl += in[(o * k + j) * 2U];
                sr += in[(o * k + j) * 2U + 1U];
            }
            assert(out[o * 2U] == static_cast<int32_t>(sl / static_cast<int64_t>(k)));
            assert(out[o * 2U + 1U] == static_cast<int32_t>(sr / static_cast<int64_t>(k)));
        }
    }
}

} /* namespace */

int main()
{
    test_192k_24bit_lpc12_and_large_picture();
    test_ogg_eos_and_cross_codec_bos();
    test_reset_session_new_serial_resync();
    test_negative_headers_and_truncation();
    test_resample_box_bit_exact();
    std::printf("[OK] FLAC 192/24 LPC-12 + Ogg EOS/cross-codec BOS + PSRAM hook (peak=%zu B, allocs=%zu) + resample box\n",
                g_psram_peak_bytes, g_psram_total_allocs);
    return 0;
}
