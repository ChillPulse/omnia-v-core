/*
 * test_flac_decoder.cpp — хост-тест FLAC-плагина (Stage-2 §5.1a):
 * native 16/24 бит, Ogg-FLAC, нестандартная частота 22,05 кГц, точное
 * сравнение PCM байт-в-байт (lossless), терпимый пропуск повреждённого
 * кадра, отказ на мусорном префиксе, probe/reset по ABI, сквозной путь
 * HLS fMP4 (dfLa FullBox → префикс 42 Б → декодер) с DISCONTINUITY.
 *
 * Фикстуры: tests/fixtures/ (генератор tests/gen_audio_fixtures.py).
 */
#include "omnia_decoder_plugins.h"
extern "C" {
#include "omnia_hls_seg.h"
}

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fixtures/expected_pcm.h"

static int failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static std::vector<uint8_t> read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "FAIL: не открылся %s\n", path);
        ++failures;
        return {};
    }
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data((size_t)n);
    const size_t got = fread(data.data(), 1, (size_t)n, f);
    fclose(f);
    CHECK(got == (size_t)n, "чтение файла неполное");
    return data;
}

struct DecodeRun {
    omnia_decoder_format_t format{};
    std::vector<int32_t> pcm;
    size_t consumed_total = 0;
    bool saw_format_changed = false;
    bool saw_error = false;
    bool saw_eof = false;
    int format_changes = 0;
};

/* Стримит вход порциями (64→…→adaptive), пока не исчерпает данные.
 * initial_reset=false — прогон БЕЗ полного reset(): для проверки
 * omnia_flac_reset_session() (фоновый реконнект сохраняет STREAMINFO). */
static DecodeRun run_stream(const omnia_decoder_ops_t *ops,
                            const std::vector<uint8_t> &data,
                            size_t start_chunk = 64,
                            bool initial_reset = true)
{
    DecodeRun run;
    if (initial_reset) ops->reset(nullptr);
    size_t pos = 0;
    size_t chunk = start_chunk;
    int32_t out[16384 * 2];
    int stalls = 0;
    for (int iter = 0; iter < 200000 && pos <= data.size(); ++iter) {
        const size_t len = (data.size() - pos < chunk) ? data.size() - pos : chunk;
        size_t consumed = 0;
        size_t produced = 0;
        const omnia_decoder_result_t r = ops->decode_chunk(
            nullptr, data.data() + pos, len, &consumed, out, 16384, &produced,
            &run.format);
        pos += consumed;
        run.consumed_total += consumed;
        if (produced > 0)
            run.pcm.insert(run.pcm.end(), out, out + produced * 2);
        if (r == OMNIA_DECODER_FORMAT_CHANGED) {
            run.saw_format_changed = true;
            ++run.format_changes;
        }
        if (r == OMNIA_DECODER_ERROR) { run.saw_error = true; break; }
        if (r == OMNIA_DECODER_EOF) { run.saw_eof = true; break; }
        if (consumed == 0 && produced == 0) {
            if (pos >= data.size()) break;
            /* Нужно больше входа за раз — укрупняем порцию. */
            if (chunk < data.size() - pos) { chunk *= 2; ++stalls; }
            else break;
            if (stalls > 40) break;
        } else {
            chunk = start_chunk;
            stalls = 0;
        }
    }
    return run;
}

static void check_exact_pcm(const DecodeRun &run, const char *bin_path,
                            size_t expected_len, const char *what)
{
    const std::vector<uint8_t> want = read_file(bin_path);
    CHECK(want.size() == expected_len * sizeof(int32_t), "размер эталона");
    if (run.pcm.size() * sizeof(int32_t) != want.size()) {
        fprintf(stderr, "FAIL %s: PCM %zu Б, ожидалось %zu Б\n", what,
                run.pcm.size() * sizeof(int32_t), want.size());
        ++failures;
        return;
    }
    if (memcmp(run.pcm.data(), want.data(), want.size()) != 0) {
        fprintf(stderr, "FAIL %s: PCM не совпал байт-в-байт\n", what);
        ++failures;
    }
}

static void test_native_16(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_16.flac");
    CHECK(!data.empty(), "фикстура 16 бит");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_format_changed, "16 бит: FORMAT_CHANGED");
    CHECK(run.format_changes == 1, "16 бит: ровно одна смена формата");
    CHECK(run.format.sample_rate_hz == 44100, "16 бит: Fs 44100");
    CHECK(run.format.channels == 2, "16 бит: стерео");
    CHECK(run.format.valid_bits == 16, "16 бит: valid_bits 16");
    CHECK(run.format.layout == OMNIA_DECODER_PCM_S32_16, "16 бит: layout S32_16");
    CHECK(!run.saw_error, "16 бит: без ERROR");
    check_exact_pcm(run, "tests/fixtures/tone_44k1_16.flac.pcm.bin",
                    EXPECTED_TONE_44K1_16_FLAC_LEN, "16 бит");
    printf("  native 16 бит: %zu фреймов, %zu Б съедено\n",
           run.pcm.size() / 2, run.consumed_total);
}

static void test_native_24(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_24.flac");
    CHECK(!data.empty(), "фикстура 24 бит");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_format_changed, "24 бит: FORMAT_CHANGED");
    CHECK(run.format.sample_rate_hz == 44100 && run.format.channels == 2,
          "24 бит: Fs/ch");
    CHECK(run.format.valid_bits == 24, "24 бит: valid_bits 24");
    CHECK(run.format.layout == OMNIA_DECODER_PCM_S32_24, "24 бит: layout S32_24");
    /* Ключевое требование §5.1a: 24-битная точность, LSB по биту 8. */
    for (size_t i = 0; i < run.pcm.size(); ++i) {
        if ((run.pcm[i] & 0xFF) != 0) {
            fprintf(stderr, "FAIL 24 бит: младший байт не нулевой на [%zu]\n", i);
            ++failures;
            break;
        }
    }
    check_exact_pcm(run, "tests/fixtures/tone_44k1_24.flac.pcm.bin",
                    EXPECTED_TONE_44K1_24_FLAC_LEN, "24 бит");
    printf("  native 24 бит: %zu фреймов\n", run.pcm.size() / 2);
}

static void test_ogg_flac(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(!data.empty(), "фикстура Ogg-FLAC");
    CHECK(omnia_flac_ops()->probe(data.data(), data.size()), "probe: OggS");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_format_changed, "Ogg: FORMAT_CHANGED");
    CHECK(run.format.sample_rate_hz == 44100 && run.format.channels == 2 &&
              run.format.layout == OMNIA_DECODER_PCM_S32_16,
          "Ogg: параметры");
    CHECK(!run.saw_error, "Ogg: без ERROR");
    check_exact_pcm(run, "tests/fixtures/tone_44k1_16.ogg.pcm.bin",
                    EXPECTED_TONE_44K1_16_OGG_LEN, "Ogg-FLAC");
    printf("  Ogg-FLAC: %zu фреймов\n", run.pcm.size() / 2);
}

static uint32_t ogg_crc32(const uint8_t *data, size_t len);   /* ниже */

/* §Часть2 (fix 2a): кадр FLAC, РАЗРЕЗАННЫЙ между Ogg-пакетами. Фикстуру
 * перепаковываем: аудио-байты нарезаются на мелкие пакеты (97 Б) — каждый
 * кадр занимает несколько пакетов, конец пакета даёт FLAC_NEED_MORE.
 * Старый код терял такие кадры; с хвостом g_ogg_pkt_tail PCM обязан
 * совпасть байт-в-байт с эталоном. Заголовок (BOS + метаданные) остаётся
 * в исходных страницах — нарезается только аудио-часть. */
static std::vector<uint8_t> ogg_repack_audio_small_packets(
    const std::vector<uint8_t> &ogg, size_t pkt_bytes)
{
    struct Page {
        size_t off, len, body_off, body_len;
        uint8_t header_type;
        int64_t granule;
        uint32_t seq;
    };
    std::vector<Page> pages;
    uint32_t serial = 0;
    size_t first_audio_pkt = SIZE_MAX;
    int audio_page = -1;
    bool pkt_continues = false;
    size_t pkt_start = 0;
    size_t p = 0;
    while (p + 27 <= ogg.size()) {
        if (memcmp(ogg.data() + p, "OggS", 4) != 0) break;
        const uint8_t nsegs = ogg[p + 26];
        if (p + 27 + nsegs > ogg.size()) break;
        size_t body = 0;
        for (size_t i = 0; i < nsegs; ++i) body += ogg[p + 27 + i];
        const size_t page_len = 27 + nsegs + body;
        if (p + page_len > ogg.size()) break;
        uint64_t gr = 0;
        for (int i = 7; i >= 0; --i) gr = (gr << 8) | ogg[p + 6 + i];
        uint32_t seq = 0;
        for (int i = 3; i >= 0; --i) seq = (seq << 8) | ogg[p + 18 + i];
        if (pages.empty()) {
            for (int i = 3; i >= 0; --i) serial = (serial << 8) | ogg[p + 14 + i];
        }
        pages.push_back({p, page_len, p + 27 + nsegs, body, ogg[p + 5],
                         static_cast<int64_t>(gr), seq});
        /* Пакеты страницы: границы по lacing (255-сегменты склеиваются). */
        size_t seg_off = p + 27;
        size_t body_off = p + 27 + nsegs;
        for (size_t i = 0; i < nsegs; ++i) {
            const size_t sl = ogg[seg_off + i];
            if (!pkt_continues) { pkt_start = body_off; pkt_continues = true; }
            body_off += sl;
            if (sl < 255) { /* конец пакета */
                if (first_audio_pkt == SIZE_MAX &&
                    body_off - pkt_start >= 2U &&
                    ogg[pkt_start] == 0xFFU &&
                    (ogg[pkt_start + 1] & 0xFEU) == 0xF8U) {
                    first_audio_pkt = pkt_start;
                    audio_page = (int)pages.size() - 1;
                    /* Аудио должно начинать страницу (в фикстуре так). */
                    if (pkt_start != pages.back().body_off) return {};
                }
                pkt_continues = false;
            }
        }
        p += page_len;
    }
    if (audio_page < 0 || first_audio_pkt == SIZE_MAX) return {};

    /* Аудио-байты = тела страниц, начиная со страницы с первым кадром. */
    std::vector<uint8_t> audio;
    for (size_t i = (size_t)audio_page; i < pages.size(); ++i) {
        audio.insert(audio.end(), ogg.begin() + (ptrdiff_t)pages[i].body_off,
                     ogg.begin() + (ptrdiff_t)(pages[i].body_off + pages[i].body_len));
    }
    if (audio.size() < pkt_bytes) return {};
    const int64_t final_granule = pages.back().granule;
    const uint32_t last_seq = pages.back().seq;

    /* Заголовок — исходные страницы до аудио (BOS/метаданные без изменений). */
    std::vector<uint8_t> out(ogg.begin(),
                             ogg.begin() + (ptrdiff_t)pages[(size_t)audio_page].off);
    /* Новые страницы: по 8 пакетов × pkt_bytes, EOS+granule на последней. */
    uint32_t seq = last_seq + 1;
    size_t off = 0;
    while (off < audio.size()) {
        const size_t left = audio.size() - off;
        const size_t npkts = (left + pkt_bytes - 1) / pkt_bytes;
        const size_t page_pkts = (npkts < 8U) ? npkts : 8U;
        std::vector<uint8_t> page;
        page.push_back('O'); page.push_back('g'); page.push_back('g'); page.push_back('S');
        page.push_back(0);
        const bool last = (off + page_pkts * pkt_bytes >= audio.size());
        page.push_back(last ? 0x04U : 0x00U);   /* только EOS на финальной */
        for (int i = 7; i >= 0; --i) {
            page.push_back(static_cast<uint8_t>(
                (last ? (uint64_t)final_granule : 0ULL) >> (8 * i)));
        }
        for (int i = 3; i >= 0; --i) page.push_back(static_cast<uint8_t>(serial >> (8 * i)));
        for (int i = 3; i >= 0; --i) page.push_back(static_cast<uint8_t>(seq >> (8 * i)));
        const size_t crc_at = page.size();
        page.insert(page.end(), 4, 0);
        page.push_back(static_cast<uint8_t>(page_pkts));
        size_t written = 0;
        for (size_t k = 0; k < page_pkts; ++k) {
            const size_t plen = (audio.size() - (off + k * pkt_bytes) < pkt_bytes)
                ? audio.size() - (off + k * pkt_bytes) : pkt_bytes;
            page.push_back(static_cast<uint8_t>(plen));
            written += plen;
        }
        page.insert(page.end(), audio.begin() + (ptrdiff_t)off,
                    audio.begin() + (ptrdiff_t)(off + written));
        const uint32_t crc = ogg_crc32(page.data(), page.size());
        page[crc_at] = static_cast<uint8_t>(crc & 0xFFU);
        page[crc_at + 1] = static_cast<uint8_t>((crc >> 8) & 0xFFU);
        page[crc_at + 2] = static_cast<uint8_t>((crc >> 16) & 0xFFU);
        page[crc_at + 3] = static_cast<uint8_t>((crc >> 24) & 0xFFU);
        out.insert(out.end(), page.begin(), page.end());
        off += written;
        ++seq;
    }
    return out;
}

static void test_ogg_split_frame_packets(void)
{
    const auto src = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(!src.empty(), "фикстура для cut-frame");
    const auto data = ogg_repack_audio_small_packets(src, 97);
    CHECK(!data.empty(), "перепаковка аудио в пакеты по 97 Б");
    if (data.empty()) return;
    CHECK(omnia_flac_ops()->probe(data.data(), data.size()),
          "probe: перепакованный OggS");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_format_changed, "cut-frame: FORMAT_CHANGED");
    CHECK(!run.saw_error, "cut-frame: без ERROR");
    CHECK(!run.saw_eof, "cut-frame: без раннего EOF");
    check_exact_pcm(run, "tests/fixtures/tone_44k1_16.ogg.pcm.bin",
                    EXPECTED_TONE_44K1_16_OGG_LEN, "Ogg-FLAC cut-frame");
    printf("  Ogg-FLAC cut-frame (пакеты 97 Б, кадр в нескольких пакетах): "
           "%zu фреймов\n", run.pcm.size() / 2);
}

/* Стабилизация 24/7 (SECTOR Classical Ogg-FLAC): логический OggS EOS
 * (header_type & 0x04) в живой HTTP-сессии НЕ рвёт поток — за сегментом
 * приходит новый OggS + fLaC, декодер сбрасывается и декодирует второй
 * сегмент. Старый код возвращал OMNIA_DECODER_EOF (run_stream останавливался). */
static void test_ogg_eos_segment_restart(void)
{
    const auto seg = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(!seg.empty(), "фикстура для EOS-рестарта");
    /* Фикстура заканчивается страницей с eos=True — конкатенация ogg+ogg
     * в точности повторяет сегментный рестарт живого потока. */
    std::vector<uint8_t> data = seg;
    data.insert(data.end(), seg.begin(), seg.end());
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(!run.saw_eof, "ogg+ogg: логический EOS не даёт EOF");
    CHECK(!run.saw_error, "ogg+ogg: без ERROR");
    CHECK(run.pcm.size() == 2U * EXPECTED_TONE_44K1_16_OGG_LEN,
          "ogg+ogg: PCM обоих сегментов (2x эталон)");
    if (run.pcm.size() == 2U * EXPECTED_TONE_44K1_16_OGG_LEN) {
        const std::vector<uint8_t> want =
            read_file("tests/fixtures/tone_44k1_16.ogg.pcm.bin");
        const size_t half = want.size();
        if (memcmp(run.pcm.data(), want.data(), half) != 0 ||
            memcmp(run.pcm.data() + want.size() / sizeof(int32_t),
                   want.data(), half) != 0) {
            fprintf(stderr, "FAIL ogg+ogg: PCM сегментов не совпал байт-в-байт\n");
            ++failures;
        }
    }
    printf("  Ogg-FLAC EOS-рестарт: %zu фреймов, 2 сегмента без EOF\n",
           run.pcm.size() / 2);
}

static uint32_t ogg_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0U;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 24;
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04C11DB7U) : (crc << 1);
        }
    }
    return crc;
}

static void ogg_patch_serial(std::vector<uint8_t> &ogg, uint32_t serial)
{
    size_t pos = 0;
    while (pos + 27 <= ogg.size()) {
        if (memcmp(ogg.data() + pos, "OggS", 4) != 0) break;
        const size_t nsegs = ogg[pos + 26];
        if (pos + 27 + nsegs > ogg.size()) break;
        size_t body = 0;
        for (size_t i = 0; i < nsegs; ++i) body += ogg[pos + 27 + i];
        const size_t page_len = 27 + nsegs + body;
        if (pos + page_len > ogg.size()) break;
        ogg[pos + 14] = static_cast<uint8_t>(serial & 0xFFU);
        ogg[pos + 15] = static_cast<uint8_t>((serial >> 8) & 0xFFU);
        ogg[pos + 16] = static_cast<uint8_t>((serial >> 16) & 0xFFU);
        ogg[pos + 17] = static_cast<uint8_t>((serial >> 24) & 0xFFU);
        ogg[pos + 22] = ogg[pos + 23] = ogg[pos + 24] = ogg[pos + 25] = 0;
        const uint32_t crc = ogg_crc32(ogg.data() + pos, page_len);
        ogg[pos + 22] = static_cast<uint8_t>(crc & 0xFFU);
        ogg[pos + 23] = static_cast<uint8_t>((crc >> 8) & 0xFFU);
        ogg[pos + 24] = static_cast<uint8_t>((crc >> 16) & 0xFFU);
        ogg[pos + 25] = static_cast<uint8_t>((crc >> 24) & 0xFFU);
        pos += page_len;
    }
}

static std::vector<uint8_t> ogg_make_empty_eos(uint32_t serial, uint32_t seq)
{
    std::vector<uint8_t> page(27, 0);
    memcpy(page.data(), "OggS", 4);
    page[5] = 0x04U; /* EOS */
    page[14] = static_cast<uint8_t>(serial & 0xFFU);
    page[15] = static_cast<uint8_t>((serial >> 8) & 0xFFU);
    page[16] = static_cast<uint8_t>((serial >> 16) & 0xFFU);
    page[17] = static_cast<uint8_t>((serial >> 24) & 0xFFU);
    page[18] = static_cast<uint8_t>(seq & 0xFFU);
    page[19] = static_cast<uint8_t>((seq >> 8) & 0xFFU);
    page[20] = static_cast<uint8_t>((seq >> 16) & 0xFFU);
    page[21] = static_cast<uint8_t>((seq >> 24) & 0xFFU);
    const uint32_t crc = ogg_crc32(page.data(), page.size());
    page[22] = static_cast<uint8_t>(crc & 0xFFU);
    page[23] = static_cast<uint8_t>((crc >> 8) & 0xFFU);
    page[24] = static_cast<uint8_t>((crc >> 16) & 0xFFU);
    page[25] = static_cast<uint8_t>((crc >> 24) & 0xFFU);
    return page;
}

static void test_ogg_chained_new_serial_and_zero_eos(void)
{
    const auto seg1 = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(!seg1.empty(), "фикстура для chained OggS");
    auto seg2 = seg1;
    ogg_patch_serial(seg2, 0xCAFEBABEU);
    const auto eos = ogg_make_empty_eos(0xCAFEBABEU, 99U);
    /* Сценарий SECTOR FLAC: seg1 (с EOS) + seg2 (новый serial) + пустая
     * 0-сегментная EOS-страница + seg1 снова. */
    std::vector<uint8_t> data = seg1;
    data.insert(data.end(), seg2.begin(), seg2.end());
    data.insert(data.end(), eos.begin(), eos.end());
    data.insert(data.end(), seg1.begin(), seg1.end());
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(!run.saw_eof, "chained OggS: EOS не даёт EOF");
    CHECK(!run.saw_error, "chained OggS: без ERROR");
    CHECK(run.pcm.size() == 3U * EXPECTED_TONE_44K1_16_OGG_LEN,
          "chained OggS: PCM всех 3 сегментов с новым serial");
    printf("  Ogg-FLAC chained (новый serial + пустой EOS): %zu фреймов\n",
           run.pcm.size() / 2);
}

static void ogg_clear_eos(std::vector<uint8_t> &ogg)
{
    size_t pos = 0;
    while (pos + 27 <= ogg.size()) {
        if (memcmp(ogg.data() + pos, "OggS", 4) != 0) break;
        const size_t nsegs = ogg[pos + 26];
        if (pos + 27 + nsegs > ogg.size()) break;
        size_t body = 0;
        for (size_t i = 0; i < nsegs; ++i) body += ogg[pos + 27 + i];
        const size_t page_len = 27 + nsegs + body;
        if (pos + page_len > ogg.size()) break;
        ogg[pos + 5] &= static_cast<uint8_t>(~0x04U);
        ogg[pos + 22] = ogg[pos + 23] = ogg[pos + 24] = ogg[pos + 25] = 0;
        const uint32_t crc = ogg_crc32(ogg.data() + pos, page_len);
        ogg[pos + 22] = static_cast<uint8_t>(crc & 0xFFU);
        ogg[pos + 23] = static_cast<uint8_t>((crc >> 8) & 0xFFU);
        ogg[pos + 24] = static_cast<uint8_t>((crc >> 16) & 0xFFU);
        ogg[pos + 25] = static_cast<uint8_t>((crc >> 24) & 0xFFU);
        pos += page_len;
    }
}

static void test_ogg_midstream_bos_recovery(void)
{
    const auto seg = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(seg.size() > 128, "фикстура для mid-stream BOS");
    auto seg_no_eos = seg;
    ogg_clear_eos(seg_no_eos);
    auto seg2 = seg;
    ogg_patch_serial(seg2, 0x12345678U);

    /* 1) Новый OggS BOS с другим serial сразу после страницы БЕЗ флага EOS
     * (relaxed_stream_checks): декодер перезапускает разбор BOS + STREAMINFO. */
    {
        std::vector<uint8_t> data = seg_no_eos;
        data.insert(data.end(), seg2.begin(), seg2.end());
        const DecodeRun run = run_stream(omnia_flac_ops(), data);
        CHECK(!run.saw_eof, "no-EOS chained BOS: без EOF");
        CHECK(!run.saw_error, "no-EOS chained BOS: без ERROR");
        CHECK(run.pcm.size() == 2U * EXPECTED_TONE_44K1_16_OGG_LEN,
              "no-EOS chained BOS: PCM обоих сегментов (2x эталон)");
    }

    /* 2) Мусор между страницами + новый OggS BOS (soft-recovery по BOS-биту). */
    {
        std::vector<uint8_t> data = seg_no_eos;
        const uint8_t junk[11] = {0x13, 0x37, 0xAA, 0x55, 0x00, 0xFE, 0xED, 0xFA, 0xCE, 0x42, 0x99};
        data.insert(data.end(), junk, junk + sizeof(junk));
        data.insert(data.end(), seg2.begin(), seg2.end());
        const DecodeRun run = run_stream(omnia_flac_ops(), data);
        CHECK(!run.saw_eof, "junk+BOS: без EOF");
        CHECK(!run.saw_error, "junk+BOS: без ERROR");
        CHECK(run.pcm.size() == 2U * EXPECTED_TONE_44K1_16_OGG_LEN,
              "junk+BOS: PCM обоих сегментов после ресинхронизации");
        printf("  Ogg-FLAC mid-stream BOS recovery: %zu фреймов\n", run.pcm.size() / 2);
    }
}

/* 6+ подряд сцеплённых треков Ogg-FLAC (SECTOR Classical): аудио-страница
 * без EOS + отдельная пустая EOS-страница + новый serial. */
static void test_ogg_six_tracks_separate_eos(void)
{
    const auto seg = read_file("tests/fixtures/tone_44k1_16.ogg");
    CHECK(!seg.empty(), "фикстура для 6 треков");
    std::vector<uint8_t> data;
    for (uint32_t t = 0; t < 6U; ++t) {
        auto s = seg;
        ogg_clear_eos(s);
        ogg_patch_serial(s, 0xA0000001U + t);
        const auto eos = ogg_make_empty_eos(0xA0000001U + t, 3U);
        data.insert(data.end(), s.begin(), s.end());
        data.insert(data.end(), eos.begin(), eos.end());
    }
    const DecodeRun run = run_stream(omnia_flac_ops(), data, 257U);
    CHECK(!run.saw_eof, "6 треков Ogg-FLAC: без EOF");
    CHECK(!run.saw_error, "6 треков Ogg-FLAC: без ERROR");
    CHECK(run.pcm.size() == 6U * EXPECTED_TONE_44K1_16_OGG_LEN,
          "6 треков Ogg-FLAC: PCM всех 6 треков");
    printf("  Ogg-FLAC 6 треков с отдельным EOS: %zu фреймов\n", run.pcm.size() / 2);
}

static void test_rate_22050(void)
{
    const auto data = read_file("tests/fixtures/tone_22k05_16.flac");
    CHECK(!data.empty(), "фикстура 22,05 кГц");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_format_changed, "22.05k: FORMAT_CHANGED");
    CHECK(run.format.sample_rate_hz == 22050, "22.05k: нативная Fs сохранена");
    check_exact_pcm(run, "tests/fixtures/tone_22k05_16.flac.pcm.bin",
                    EXPECTED_TONE_22K05_16_FLAC_LEN, "22,05 кГц");
    /* Цель ресамплера для этого потока — 44,1 кГц (см. test_resample). */
    printf("  22,05 кГц: %zu фреймов\n", run.pcm.size() / 2);
}

static void test_junk_prefix_rejected(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_16_junk.flac");
    CHECK(!data.empty(), "фикстура с мусором");
    CHECK(!omnia_flac_ops()->probe(data.data(), data.size()),
          "probe: мусорный префикс — не FLAC");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(run.saw_error, "мусорный префикс: ERROR (фатально до заголовка)");
    CHECK(run.pcm.empty(), "мусорный префикс: PCM нет");
}

static void test_corrupt_middle_tolerated(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_16_badmid.flac");
    CHECK(!data.empty(), "фикстура с порчей");
    const DecodeRun run = run_stream(omnia_flac_ops(), data);
    CHECK(!run.saw_error, "порча в середине: сессия не роняется");
    const size_t full = EXPECTED_TONE_44K1_16_FLAC_LEN / 2;
    const size_t got = run.pcm.size() / 2;
    CHECK(got > full / 2, "порча: большая часть PCM восстановлена");
    CHECK(got < full, "порча: часть кадров действительно потеряна");
    /* PCM ДО повреждения (кадры до порчи на смещении 6717 байт — это
     * граница кадра ~8192) совпадает с эталоном бит-в-бит; после пропуска
     * повреждённого кадра выход содержит дырку — префикс сравниваем. */
    const std::vector<uint8_t> want = read_file("tests/fixtures/tone_44k1_16.flac.pcm.bin");
    const size_t safe_frames = (got < 8192) ? got : 8192;
    const size_t safe = safe_frames * 2 * sizeof(int32_t);
    if (!run.pcm.empty() && want.size() >= safe) {
        if (memcmp(run.pcm.data(), want.data(), safe) != 0) {
            fprintf(stderr, "FAIL порча: префикс PCM разошёлся\n");
            ++failures;
        }
    }
    printf("  порча в середине: %zu/%zu фреймов, терпимый пропуск\n", got, full);
}

static void test_probe_and_reset(void)
{
    const uint8_t flac[] = {'f', 'L', 'a', 'C', 0, 0, 0, 0};
    const uint8_t ogg[] = {'O', 'g', 'g', 'S', 0, 0, 0, 0};
    const uint8_t mp3[] = {0xFF, 0xFB, 0x90, 0x00};
    const auto *ops = omnia_flac_ops();
    CHECK(ops->abi_version == OMNIA_DECODER_ABI_VERSION, "ABI version");
    CHECK(ops->probe != NULL && ops->decode_chunk != NULL && ops->reset != NULL &&
              ops->get_info != NULL,
          "ops полон");
    CHECK(strcmp(ops->name, "FLAC") == 0, "name FLAC");
    CHECK(ops->probe(flac, sizeof(flac)), "probe fLaC");
    CHECK(ops->probe(ogg, sizeof(ogg)), "probe OggS");
    CHECK(!ops->probe(mp3, sizeof(mp3)), "probe: MP3 — не FLAC");
    /* reset: после сброса сессия начинается заново (FORMAT_CHANGED снова). */
    const auto data = read_file("tests/fixtures/tone_44k1_16.flac");
    DecodeRun first = run_stream(ops, data);
    DecodeRun second = run_stream(ops, data);
    CHECK(first.saw_format_changed && second.saw_format_changed,
          "reset: повторный прогон снова даёт FORMAT_CHANGED");
    CHECK(first.pcm.size() == second.pcm.size(), "reset: воспроизводимо");
    const char *codec = NULL;
    ops->get_info(nullptr, nullptr, &codec);
    CHECK(codec != NULL && strcmp(codec, "FLAC") == 0, "get_info: имя");
}

/* Фоновый реконнект ТОЙ ЖЕ станции: omnia_flac_reset_session() сохраняет
 * STREAMINFO/format — кадры без заголовка декодируются сразу по sync-коду
 * 0xFFF8..0xFFFF (анти-потеря до 6.5 с по логу [DIAG]); полный reset()
 * (смена станции) по-прежнему требует fLaC/STREAMINFO заново. */
static void test_session_reset_keeps_streaminfo(void)
{
    const auto *ops = omnia_flac_ops();
    const auto data = read_file("tests/fixtures/tone_44k1_16.flac");
    CHECK(data.size() > 64, "фикстура для session-reset");
    CHECK(data.size() > 4 && memcmp(data.data(), "fLaC", 4) == 0,
          "нативная фикстура начинается с fLaC");
    /* Заголовок (fLaC + STREAMINFO + VORBIS_COMMENT) — до первого sync-кадра
     * 0xFFF8..0xFFFF; кадры отдаём БЕЗ него, как после фонового реконнект. */
    size_t frame_off = 0;
    for (size_t i = 4; i + 1 < data.size(); ++i) {
        if (data[i] == 0xFF && (data[i + 1] & 0xFE) == 0xF8) {
            frame_off = i;
            break;
        }
    }
    CHECK(frame_off > 4, "первый sync-кадр найден после заголовка");
    const std::vector<uint8_t> frames(data.begin() + frame_off, data.end());
    CHECK(frames.size() > 6 && frames[0] == 0xFF && (frames[1] & 0xFE) == 0xF8,
          "кадры начинаются с sync-кода 0xFFF8");

    /* Штатный прогон: заголовок применён, PCM есть. */
    DecodeRun full = run_stream(ops, data);
    CHECK(full.saw_format_changed, "FORMAT_CHANGED на штатном заголовке");
    CHECK(!full.pcm.empty(), "штатный прогон даёт PCM");

    /* Фоновый реконнект: мягкий сброс — кадры без BOS/STREAMINFO идут. */
    omnia_flac_reset_session();
    DecodeRun resumed = run_stream(ops, frames, 64, false);
    CHECK(!resumed.pcm.empty(),
          "session-reset: кадры без заголовка декодируются сразу");
    CHECK(resumed.format_changes == 0,
          "session-reset: без FORMAT_CHANGED — параметры сохранены");
    CHECK(resumed.pcm.size() == full.pcm.size(),
          "session-reset: тот же PCM, что и полный прогон");

    /* Смена станции (полный reset): тех же кадров без заголовка не берём. */
    ops->reset(nullptr);
    DecodeRun cold = run_stream(ops, frames, 64, false);
    CHECK(cold.pcm.empty(),
          "полный reset: кадры без fLaC/STREAMINFO не декодируются");
}

/* ---- HLS fMP4 FLAC сквозняком: реальный FLAC → init/media → декодер ---- */

using Bytes = std::vector<uint8_t>;

static Bytes mp4_box(const char *type, const Bytes &payload)
{
    const uint32_t n = (uint32_t)payload.size() + 8U;
    Bytes box = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8),
                 (uint8_t)n};
    box.insert(box.end(), type, type + 4);
    box.insert(box.end(), payload.begin(), payload.end());
    return box;
}

/* Сжатое кольцо владельца: просто накапливаем записанные байты. */
static bool hls_ring_append(void *user, const uint8_t *data, size_t len)
{
    Bytes *ring = static_cast<Bytes *>(user);
    ring->insert(ring->end(), data, data + len);
    return true;
}

static void hls_feed(omnia_hls_mp4_session_t *session, const Bytes &segment,
                     bool is_init, Bytes *ring)
{
    static omnia_hls_seg_ctx_t ctx;
    omnia_hls_seg_begin(&ctx, true, is_init);
    for (size_t off = 0; off < segment.size(); off += 1460U) {
        const size_t left = segment.size() - off;
        CHECK(omnia_hls_seg_feed(&ctx, segment.data() + off,
                                 left < 1460U ? left : 1460U, session,
                                 hls_ring_append, ring),
              "HLS: чанк сегмента принят");
    }
    if (is_init) omnia_hls_mp4_parse_init(session, ctx.pre, ctx.pre_len);
}

static void test_hls_fmp4_dfla_end_to_end(void)
{
    const Bytes flac = read_file("tests/fixtures/tone_44k1_16.flac");
    const Bytes want = read_file("tests/fixtures/tone_44k1_16.flac.pcm.bin");
    /* Метаблоки фикстуры (STREAMINFO + VORBIS_COMMENT) — до первого кадра. */
    size_t frames_at = 4U;
    for (bool last = false; !last && frames_at + 4U <= flac.size();) {
        last = (flac[frames_at] & 0x80U) != 0U;
        frames_at += 4U + (((size_t)flac[frames_at + 1U] << 16) |
                           ((size_t)flac[frames_at + 2U] << 8) |
                           (size_t)flac[frames_at + 3U]);
    }
    CHECK(frames_at > 42U && frames_at < flac.size(), "HLS: кадры найдены");

    /* init как у SomaFM: dfLa — FullBox (version/flags) + метаблоки. */
    Bytes dfla(4U, 0U);
    dfla.insert(dfla.end(), flac.begin() + 4, flac.begin() + (long)frames_at);
    const Bytes dfla_box = mp4_box("dfLa", dfla);
    Bytes entry(28U, 0U);                    /* поля AudioSampleEntry */
    entry[7] = 1U; entry[17] = 2U; entry[19] = 16U;
    entry[24] = 0xACU; entry[25] = 0x44U;    /* 44100, Q16.16 */
    entry.insert(entry.end(), dfla_box.begin(), dfla_box.end());
    const Bytes entry_box = mp4_box("fLaC", entry);
    Bytes stsd(8U, 0U);
    stsd[7] = 1U;                            /* entry_count = 1 */
    stsd.insert(stsd.end(), entry_box.begin(), entry_box.end());
    const Bytes moov = mp4_box("moov", mp4_box("trak", mp4_box("mdia",
        mp4_box("minf", mp4_box("stbl", mp4_box("stsd", stsd))))));
    Bytes init = mp4_box("ftyp", Bytes(12U, 'i'));
    init.insert(init.end(), moov.begin(), moov.end());

    /* Два медиасегмента: moof + mdat с половинами потока кадров. */
    const size_t cut = frames_at + (flac.size() - frames_at) / 2U;
    Bytes media[2];
    for (int i = 0; i < 2; ++i) {
        const Bytes half(flac.begin() + (long)(i ? cut : frames_at),
                         i ? flac.end() : flac.begin() + (long)cut);
        media[i] = mp4_box("moof", mp4_box("traf", Bytes(16U, 0U)));
        const Bytes mdat = mp4_box("mdat", half);
        media[i].insert(media[i].end(), mdat.begin(), mdat.end());
    }

    /* Эфир: init, 2 сегмента, DISCONTINUITY (init заново), 2 сегмента. */
    static omnia_hls_mp4_session_t session;
    omnia_hls_mp4_session_init(&session);
    Bytes ring;
    size_t prefix_at[2] = {0U, 0U};
    for (int part = 0; part < 2; ++part) {
        prefix_at[part] = ring.size();
        hls_feed(&session, init, true, &ring);
        CHECK(ring.size() == prefix_at[part], "HLS: init в кольцо не пишется");
        hls_feed(&session, media[0], false, &ring);
        hls_feed(&session, media[1], false, &ring);
    }
    static const uint8_t magic[8] = {'f', 'L', 'a', 'C', 0x80, 0, 0, 0x22};
    const size_t frames_n = flac.size() - frames_at;
    CHECK(ring.size() == 2U * (42U + frames_n), "HLS: по префиксу на разрыв");
    for (size_t at : prefix_at) {
        if (ring.size() < at + 44U) continue;
        CHECK(memcmp(&ring[at], magic, sizeof(magic)) == 0, "HLS: fLaC + 80 00 00 22");
        CHECK(memcmp(&ring[at + 8U], &flac[8], 34U) == 0, "HLS: STREAMINFO дословно");
        CHECK(ring[at + 42U] == 0xFFU && ring[at + 43U] == 0xF8U,
              "HLS: сразу за префиксом — первый кадр mdat");
    }

    /* Кольцо → боевой декодер: PCM обеих частей совпал с эталоном. */
    const DecodeRun run = run_stream(omnia_flac_ops(), ring);
    CHECK(!run.saw_error, "HLS: FLAC-поток не повреждён");
    CHECK(run.format.sample_rate_hz == 44100U && run.format.valid_bits == 16U &&
              run.format.channels == 2U, "HLS: формат из dfLa");
    CHECK(run.pcm.size() * sizeof(int32_t) == 2U * want.size(),
          "HLS: PCM обеих частей целиком");
    if (run.pcm.size() * sizeof(int32_t) == 2U * want.size()) {
        const uint8_t *pcm = reinterpret_cast<const uint8_t *>(run.pcm.data());
        CHECK(memcmp(pcm, want.data(), want.size()) == 0, "HLS: PCM до разрыва");
        CHECK(memcmp(pcm + want.size(), want.data(), want.size()) == 0,
              "HLS: PCM после DISCONTINUITY");
    }
    printf("  HLS fMP4 (dfLa FullBox, DISCONTINUITY): %zu фреймов\n",
           run.pcm.size() / 2);
}

int main(void)
{
    test_probe_and_reset();
    test_native_16();
    test_native_24();
    test_ogg_flac();
    test_ogg_split_frame_packets();
    test_ogg_eos_segment_restart();
    test_ogg_chained_new_serial_and_zero_eos();
    test_ogg_midstream_bos_recovery();
    test_ogg_six_tracks_separate_eos();
    test_rate_22050();
    test_junk_prefix_rejected();
    test_corrupt_middle_tolerated();
    test_session_reset_keeps_streaminfo();
    test_hls_fmp4_dfla_end_to_end();
    if (failures) {
        fprintf(stderr, "test_flac_decoder: %d провалов\n", failures);
        return 1;
    }
    printf("test_flac_decoder: OK\n");
    return 0;
}
