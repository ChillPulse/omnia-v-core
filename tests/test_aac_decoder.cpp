/*
 * test_aac_decoder.cpp — хост-тест AAC/HE-AAC плагина (Stage-2 §5.1a):
 * ADTS LC 44,1 кГц, HE-AAC (ядро 22,05 → выход 44,1), HE-AAC (24 → 48),
 * выравнивание S32_16, терпимый пропуск порчи, probe/reset по ABI.
 *
 * Фикстуры: tests/fixtures/ (aac-см. README) —
 * пересборка через fdk-aac `aac-enc`).
 */
#include "omnia_decoder_plugins.h"

#include <cstdio>
#include <cstring>
#include <vector>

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
    int format_changes = 0;
};

static DecodeRun run_stream(const omnia_decoder_ops_t *ops,
                            const std::vector<uint8_t> &data,
                            size_t start_chunk = 32)
{
    DecodeRun run;
    ops->reset(nullptr);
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
        if (r == OMNIA_DECODER_EOF) break;
        if (consumed == 0 && produced == 0) {
            if (pos >= data.size()) break;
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

/* Общие проверки качества PCM: выравнивание16 бит + ненулевая энергия. */
static void check_pcm_sanity(const DecodeRun &run, const char *what)
{
    CHECK(!run.pcm.empty(), "PCM есть");
    if (run.pcm.empty()) return;
    int64_t energy = 0;
    for (size_t i = 0; i < run.pcm.size(); ++i) {
        if ((run.pcm[i] & 0xFFFF) != 0) {
            fprintf(stderr, "FAIL %s: младшие 16 бит не нулевые на [%zu]\n",
                    what, i);
            ++failures;
            break;
        }
        energy += run.pcm[i] > 0 ? run.pcm[i] : -run.pcm[i];
    }
    const int64_t mean = energy / (int64_t)run.pcm.size();
    if (mean < 1000000) { /* тон ~0.5 амплитуды → средний |x| ~2^26 */
        fprintf(stderr, "FAIL %s: подозрительно тихий поток (mean=%lld)\n",
                what, (long long)mean);
        ++failures;
    }
}

static void test_lc_44k1(void)
{
    const auto data = read_file("tests/fixtures/tone_44k1_lc.aac");
    CHECK(!data.empty(), "фикстура LC");
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(run.saw_format_changed, "LC: FORMAT_CHANGED");
    CHECK(run.format_changes >= 1, "LC: формат назначен");
    CHECK(run.format.sample_rate_hz == 44100, "LC: Fs 44100");
    CHECK(run.format.channels == 2, "LC: стерео");
    CHECK(run.format.valid_bits == 16, "LC: 16 бит");
    CHECK(run.format.layout == OMNIA_DECODER_PCM_S32_16, "LC: layout S32_16");
    CHECK(!run.saw_error, "LC: без ERROR");
    /* ~0.4 с при44,1 кГц + хвост кодека: грубая граница. */
    const size_t frames = run.pcm.size() / 2;
    CHECK(frames > 12000 && frames < 26000, "LC: правдоподобное число кадров");
    check_pcm_sanity(run, "LC");
    printf("  AAC-LC 44,1: %zu кадров, %zu Б съедено\n", frames,
           run.consumed_total);
}

static void test_he_44k1(void)
{
    /* HE-AAC: ADTS-ядро 22,05 кГц — выход обязан стать 44,1 кГц (§5.1a). */
    const auto data = read_file("tests/fixtures/tone_44k1_he.aac");
    CHECK(!data.empty(), "фикстура HE44");
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(run.saw_format_changed, "HE44: FORMAT_CHANGED");
    CHECK(run.format.sample_rate_hz == 44100,
          "HE44: 22.05 кГц (ядро) -> 44100 выход");
    CHECK(run.format.channels == 2 && run.format.valid_bits == 16,
          "HE44: каналы/биты");
    CHECK(!run.saw_error, "HE44: без ERROR");
    const size_t frames = run.pcm.size() / 2;
    CHECK(frames > 14000 && frames < 32000, "HE44: правдоподобное число кадров");
    check_pcm_sanity(run, "HE44");
    printf("  HE-AAC 22.05->44.1: %zu кадров\n", frames);
}

static void test_he_48k(void)
{
    /* HE-AAC: ADTS-ядро 24 кГц — выход обязан стать 48 кГц (§5.1a). */
    const auto data = read_file("tests/fixtures/tone_48k_he.aac");
    CHECK(!data.empty(), "фикстура HE48");
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(run.saw_format_changed, "HE48: FORMAT_CHANGED");
    CHECK(run.format.sample_rate_hz == 48000, "HE48: 24 кГц (ядро) -> 48000 выход");
    CHECK(!run.saw_error, "HE48: без ERROR");
    const size_t frames = run.pcm.size() / 2;
    CHECK(frames > 14000 && frames < 32000, "HE48: правдоподобное число кадров");
    check_pcm_sanity(run, "HE48");
    printf("  HE-AAC 24->48: %zu кадров\n", frames);
}

static void test_corrupt_tolerated(void)
{
    auto data = read_file("tests/fixtures/tone_44k1_lc.aac");
    CHECK(!data.empty(), "фикстура LC для порчи");
    const size_t base = run_stream(omnia_aac_ops(), data).pcm.size();
    /* Портим середину второго кадра (после 40 байт заголовочного участка). */
    for (size_t i = 60; i < 90 && i < data.size(); ++i) data[i] ^= 0xFF;
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(!run.saw_error, "порча: сессия не роняется");
    CHECK(!run.pcm.empty(), "порча: часть кадров декодирована");
    CHECK(run.pcm.size() < base, "порча: часть кадров потеряна");
    printf("  порча LC: %zu/%zu байт PCM\n", run.pcm.size() * sizeof(int32_t),
           base * sizeof(int32_t));
}

/* А4 (стабилизация 24/7, Naim Radio / Radio Caprice): ID3v2-префикс перед
 * ADTS — AAC-плагин сжигает тег/метаданные до первого валидного ADTS-
 * заголовка и декодирует поток без потерь. */
static void test_id3_prefix_tolerated(void)
{
    const auto plain = read_file("tests/fixtures/tone_44k1_lc.aac");
    CHECK(!plain.empty(), "фикстура LC для ID3-префикса");
    /* Валидный ID3v2.3: 'ID3' 03 00 00 + syncsafe-размер 256 + 256 Б тега. */
    std::vector<uint8_t> data;
    const uint8_t hdr[10] = {'I', 'D', '3', 0x03, 0x00, 0x00,
                             0x00, 0x00, 0x02, 0x00};
    data.insert(data.end(), hdr, hdr + 10);
    data.insert(data.end(), 256, 0x42);   /* тело тега без ADTS-синхров */
    data.insert(data.end(), plain.begin(), plain.end());
    const DecodeRun base = run_stream(omnia_aac_ops(), plain);
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(!run.saw_error, "ID3: без ERROR");
    CHECK(run.saw_format_changed, "ID3: FORMAT_CHANGED после тега");
    CHECK(run.pcm.size() == base.pcm.size(),
          "ID3: декодировано ровно столько же, сколько без тега");
    check_pcm_sanity(run, "ID3");
    printf("  ID3-префикс: %zu кадров, %zu Б съедено\n",
           run.pcm.size() / 2, run.consumed_total);
}

/* Регресс «Soma FM Groove Salad Surround» (п.2): 5.1 AAC (ADTS
 * channel_config=6, фикстура 48 кГц / 6ch) обязан дать стерео с РЕАЛЬНЫМ
 * сигналом. Пойман баг вендорного conf->downMatrix = 1: FAAD отдавал 2ch
 * с пиком ≈ 1 (тишина) — сейчас downMatrix = 0 + явный downmix
 * (aac_downmix_inplace), так что проверяем и каналы, и громкость. */
static void test_downmix_51(void)
{
    const auto data = read_file("tests/fixtures/tone_51_48k.aac");
    CHECK(!data.empty(), "фикстура 5.1");
    const DecodeRun run = run_stream(omnia_aac_ops(), data);
    CHECK(run.saw_format_changed, "5.1: FORMAT_CHANGED");
    CHECK(!run.saw_error, "5.1: без ERROR");
    CHECK(run.format.sample_rate_hz == 48000, "5.1: Fs 48000");
    CHECK(run.format.channels == 2, "5.1: downmix в стерео (не 6ch)");
    CHECK(run.format.valid_bits == 16, "5.1: 16 бит");
    CHECK(run.format.layout == OMNIA_DECODER_PCM_S32_16, "5.1: layout S32_16");
    const size_t frames = run.pcm.size() / 2;
    /* 0.4 с @48 кГц = 19200 + хвост кодека; тишина не даёт PCM вовсе. */
    CHECK(frames > 19000 && frames < 50000, "5.1: правдоподобное число кадров");
    int32_t peak = 0;
    for (size_t i = 0; i < run.pcm.size(); ++i) {
        const int32_t v = run.pcm[i] >> 16;
        const int32_t a = v < 0 ? -v : v;
        if (a > peak) peak = a;
    }
    /* Тишина вендорного downMatrix = пик ≈ 1 — провал бы здесь. */
    CHECK(peak >= 8000, "5.1: пик не тишина (downmix звучит)");
    check_pcm_sanity(run, "5.1");
    printf("  5.1->2 downmix: %zu кадров, пик %d\n", frames, (int)peak);
}

static void test_probe_and_reset(void)
{
    const uint8_t adts[] = {0xFF, 0xF1, 0x50, 0x80, 0x01, 0x3F, 0xFC, 0x01};
    const uint8_t mp3[] = {0xFF, 0xFB, 0x90, 0x00};
    const uint8_t flac[] = {'f', 'L', 'a', 'C'};
    const auto *ops = omnia_aac_ops();
    CHECK(ops->abi_version == OMNIA_DECODER_ABI_VERSION, "ABI version");
    CHECK(ops->probe != NULL && ops->decode_chunk != NULL && ops->reset != NULL &&
              ops->get_info != NULL,
          "ops полон");
    CHECK(strcmp(ops->name, "AAC") == 0, "name AAC");
    CHECK(ops->probe(adts, sizeof(adts)), "probe: ADTS sync");
    CHECK(!ops->probe(mp3, sizeof(mp3)), "probe: MP3 layer!=0 — не AAC");
    CHECK(!ops->probe(flac, sizeof(flac)), "probe: FLAC — не AAC");

    const auto data = read_file("tests/fixtures/tone_44k1_lc.aac");
    DecodeRun a = run_stream(ops, data);
    DecodeRun b = run_stream(ops, data);
    CHECK(a.saw_format_changed && b.saw_format_changed,
          "reset: повторный прогон снова даёт FORMAT_CHANGED");
    CHECK(a.pcm.size() == b.pcm.size(), "reset: воспроизводимо");
    const char *codec = NULL;
    ops->get_info(nullptr, nullptr, &codec);
    CHECK(codec != NULL && strcmp(codec, "AAC") == 0, "get_info: имя");
}

int main(void)
{
    test_probe_and_reset();
    test_lc_44k1();
    test_he_44k1();
    test_he_48k();
    test_corrupt_tolerated();
    test_id3_prefix_tolerated();
    test_downmix_51();
    if (failures) {
        fprintf(stderr, "test_aac_decoder: %d провалов\n", failures);
        return 1;
    }
    printf("test_aac_decoder: OK\n");
    return 0;
}
