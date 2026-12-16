/*
 * test_opus_vorbis_decoders.cpp — хост-тест push-ABI плагинов Ogg Opus и
 * Ogg Vorbis (omnia_decoder.h):
 *  - все выделения через OMNIA_PSRAM_TEST_HOOK (строго PSRAM, 0 утечек после reset);
 *  - реальное декодирование Ogg Opus (48 кГц стерео и моно) и Ogg Vorbis
 *    (44.1 кГц стерео и 48 кГц моно) из tests/fixtures/;
 *  - проверка выходного PCM (не тишина, верный сдвиг << 16, частота синуса по
 *    пересечениям нуля);
 *  - плавный переход на сцепленных Ogg-сегментах (EOS + новый serial и
 *    mid-stream BOS без EOS) без OMNIA_DECODER_EOF и без повторного FORMAT_CHANGED;
 *  - межкодековый BOS (Opus -> Vorbis и Vorbis -> Opus) возвращает EOF с
 *    consumed == 0 для бесшовной передетекции в контроллере;
 *  - probe() строго различает fLaC / OpusHead / \x01vorbis;
 *  - стойкость к мусору и корректный reset().
 */
#include "omnia_decoder_plugins.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    const size_t old_sz = g_psram_live[ptr];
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
        std::fprintf(stderr, "FAIL: ps_free() of unknown pointer %p\n", ptr);
        std::abort();
    }
    g_psram_cur_bytes -= it->second;
    g_psram_live.erase(it);
    std::free(ptr);
}
}

static int failures = 0;
#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

static std::vector<uint8_t> read_file(const char *path)
{
    FILE *f = std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "FAIL: cannot open %s\n", path);
        ++failures;
        return {};
    }
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data(static_cast<size_t>(n));
    const size_t got = std::fread(data.data(), 1, data.size(), f);
    std::fclose(f);
    CHECK(got == data.size(), "short read");
    return data;
}

static void ogg_patch_flags_and_serial(std::vector<uint8_t> &ogg, uint32_t serial, bool clear_eos)
{
    size_t pos = 0;
    while (pos + 27 <= ogg.size() && std::memcmp(ogg.data() + pos, "OggS", 4) == 0) {
        const size_t nsegs = ogg[pos + 26];
        if (pos + 27 + nsegs > ogg.size()) break;
        size_t body = 0;
        for (size_t i = 0; i < nsegs; ++i) body += ogg[pos + 27 + i];
        const size_t plen = 27 + nsegs + body;
        if (pos + plen > ogg.size()) break;
        if (clear_eos) ogg[pos + 5] &= static_cast<uint8_t>(~0x04U);
        ogg[pos + 14] = static_cast<uint8_t>(serial & 0xFFU);
        ogg[pos + 15] = static_cast<uint8_t>((serial >> 8) & 0xFFU);
        ogg[pos + 16] = static_cast<uint8_t>((serial >> 16) & 0xFFU);
        ogg[pos + 17] = static_cast<uint8_t>((serial >> 24) & 0xFFU);
        pos += plen;
    }
}

struct RunResult {
    omnia_decoder_format_t fmt{};
    std::vector<int32_t> samples;
    size_t frames = 0;
    size_t consumed_total = 0;
    int format_changes = 0;
    bool saw_eof = false;
    bool saw_error = false;
    size_t eof_consumed = 999999U;
};

static RunResult run_decoder(const omnia_decoder_ops_t *ops,
                             const std::vector<uint8_t> &data,
                             size_t chunk_size = 193U,
                             size_t out_cap_frames = 2048U)
{
    RunResult r;
    ops->reset(nullptr);
    std::vector<int32_t> out(out_cap_frames * 2U);
    size_t pos = 0U;
    size_t chunk = chunk_size;
    int idle = 0;
    for (int iter = 0; iter < 500000; ++iter) {
        const size_t avail = (data.size() - pos < chunk) ? (data.size() - pos) : chunk;
        size_t consumed = 0U, produced = 0U;
        const omnia_decoder_result_t rc = ops->decode_chunk(
            nullptr, data.data() + pos, avail, &consumed,
            out.data(), out_cap_frames, &produced, &r.fmt);
        CHECK(consumed <= avail, "consumed <= in_len");
        CHECK(produced <= out_cap_frames, "produced <= out_frames");
        pos += consumed;
        r.consumed_total += consumed;
        if (produced > 0U) {
            const size_t ch = (r.fmt.channels == 1U) ? 1U : 2U;
            r.samples.insert(r.samples.end(), out.begin(), out.begin() + static_cast<ptrdiff_t>(produced * ch));
            r.frames += produced;
        }
        if (rc == OMNIA_DECODER_FORMAT_CHANGED) ++r.format_changes;
        if (rc == OMNIA_DECODER_ERROR) { r.saw_error = true; break; }
        if (rc == OMNIA_DECODER_EOF) { r.saw_eof = true; r.eof_consumed = consumed; break; }
        if (consumed == 0U && produced == 0U && rc != OMNIA_DECODER_FORMAT_CHANGED) {
            if (pos >= data.size()) {
                if (++idle > 4) break;
            } else if (chunk < data.size() - pos) {
                chunk *= 2U;
            } else {
                break;
            }
        } else {
            chunk = chunk_size;
            idle = 0;
        }
    }
    return r;
}

static double estimate_hz(const std::vector<int32_t> &samples, size_t ch, size_t chan_idx, uint32_t sr)
{
    const size_t total_frames = samples.size() / ch;
    if (total_frames < 2000U) return 0.0;
    /* Пропускаем края (fade/MDCT warm-up). */
    const size_t start = total_frames / 4U;
    const size_t end = (total_frames * 3U) / 4U;
    size_t crossings = 0U;
    int32_t prev = samples[start * ch + chan_idx];
    for (size_t i = start + 1U; i < end; ++i) {
        const int32_t cur = samples[i * ch + chan_idx];
        if ((prev <= 0 && cur > 0)) ++crossings;
        prev = cur;
    }
    return static_cast<double>(crossings) * static_cast<double>(sr) / static_cast<double>(end - start);
}

static void check_s32_16_alignment(const std::vector<int32_t> &samples, const char *label)
{
    int32_t peak = 0;
    for (int32_t s : samples) {
        if ((static_cast<uint32_t>(s) & 0xFFFFU) != 0U) {
            std::fprintf(stderr, "FAIL %s: lower 16 bits non-zero (0x%08x)\n", label, static_cast<unsigned>(s));
            ++failures;
            return;
        }
        const int32_t a = (s == INT32_MIN) ? INT32_MAX : std::abs(s >> 16);
        if (a > peak) peak = a;
    }
    CHECK(peak > 1000, label);
}

static void test_probes(const std::vector<uint8_t> &opus,
                        const std::vector<uint8_t> &vorbis,
                        const std::vector<uint8_t> &ogg_flac)
{
    const auto *op = omnia_opus_ops();
    const auto *vb = omnia_vorbis_ops();
    CHECK(op->abi_version == OMNIA_DECODER_ABI_VERSION && std::strcmp(op->name, "OPUS") == 0, "opus ops");
    CHECK(vb->abi_version == OMNIA_DECODER_ABI_VERSION && std::strcmp(vb->name, "VORBIS") == 0, "vorbis ops");

    CHECK(op->probe(opus.data(), opus.size()), "opus probe matches Opus");
    CHECK(!op->probe(vorbis.data(), vorbis.size()), "opus probe rejects Vorbis");
    CHECK(!op->probe(ogg_flac.data(), ogg_flac.size()), "opus probe rejects Ogg-FLAC");
    CHECK(!op->probe(opus.data(), 8U), "opus probe rejects short");

    CHECK(vb->probe(vorbis.data(), vorbis.size()), "vorbis probe matches Vorbis");
    CHECK(!vb->probe(opus.data(), opus.size()), "vorbis probe rejects Opus");
    CHECK(!vb->probe(ogg_flac.data(), ogg_flac.size()), "vorbis probe rejects Ogg-FLAC");
    CHECK(!vb->probe(vorbis.data(), 8U), "vorbis probe rejects short");

    const uint8_t mp3[] = {0xFF, 0xFB, 0x90, 0x00, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!op->probe(mp3, sizeof(mp3)), "opus rejects MP3");
    CHECK(!vb->probe(mp3, sizeof(mp3)), "vorbis rejects MP3");

    const char *name = nullptr;
    op->get_info(nullptr, nullptr, &name);
    CHECK(name && std::strcmp(name, "OPUS") == 0, "opus get_info");
    vb->get_info(nullptr, nullptr, &name);
    CHECK(name && std::strcmp(name, "VORBIS") == 0, "vorbis get_info");
}

int main()
{
    const auto opus = read_file("tests/fixtures/tone_48k.opus");
    const auto opus_mono = read_file("tests/fixtures/tone_48k_mono.opus");
    const auto vorbis = read_file("tests/fixtures/tone_44k1_vorbis.ogg");
    const auto vorbis_mono = read_file("tests/fixtures/tone_48k_vorbis_mono.ogg");
    const auto ogg_flac = read_file("tests/fixtures/tone_44k1_16.ogg");
    if (failures) return 1;

    test_probes(opus, vorbis, ogg_flac);

    /* ---- Ogg Opus stereo 48 kHz ---- */
    g_psram_peak_bytes = 0U;
    g_psram_total_allocs = 0U;
    const auto *op = omnia_opus_ops();
    {
        /* Проверяем также дробный выходной буфер (320 фр. < 960 фр. кадра). */
        const RunResult r = run_decoder(op, opus, 137U, 320U);
        CHECK(!r.saw_error && !r.saw_eof, "opus stereo: no error/EOF");
        CHECK(r.format_changes == 1, "opus stereo: single FORMAT_CHANGED");
        CHECK(r.fmt.sample_rate_hz == 48000U && r.fmt.channels == 2U && r.fmt.valid_bits == 16U, "opus stereo: fmt");
        CHECK(r.frames >= 10000U, "opus stereo: decoded >= 10000 frames");
        check_s32_16_alignment(r.samples, "opus stereo PCM");
        const double hz_l = estimate_hz(r.samples, 2U, 0U, 48000U);
        const double hz_r = estimate_hz(r.samples, 2U, 1U, 48000U);
        CHECK(std::fabs(hz_l - 1000.0) < 40.0, "opus stereo L ~1000 Hz");
        CHECK(std::fabs(hz_r - 500.0) < 40.0, "opus stereo R ~500 Hz");
        std::printf("  Ogg Opus stereo: %zu frames, L=%.1f Hz, R=%.1f Hz, peak PSRAM=%zu B\n",
                    r.frames, hz_l, hz_r, g_psram_peak_bytes);
        CHECK(g_psram_total_allocs > 0U, "opus allocates strictly via PSRAM");

        /* Сцеплённый Ogg Opus (EOS + новый serial) */
        auto seg2 = opus;
        ogg_patch_flags_and_serial(seg2, 0xCAFE0001U, false);
        std::vector<uint8_t> chained = opus;
        chained.insert(chained.end(), seg2.begin(), seg2.end());
        const RunResult rc = run_decoder(op, chained, 251U, 1024U);
        CHECK(!rc.saw_error && !rc.saw_eof, "opus chained EOS: no error/EOF");
        CHECK(rc.format_changes == 1, "opus chained EOS: seamless format_changes == 1");
        CHECK(rc.frames == r.frames * 2U, "opus chained EOS: exact 2x frames");

        /* Mid-stream BOS без EOS */
        auto no_eos = opus;
        ogg_patch_flags_and_serial(no_eos, 0x11112222U, true);
        std::vector<uint8_t> mid = no_eos;
        mid.insert(mid.end(), seg2.begin(), seg2.end());
        const RunResult rm = run_decoder(op, mid, 509U, 2048U);
        CHECK(!rm.saw_error && !rm.saw_eof, "opus mid-stream BOS: no error/EOF");
        CHECK(rm.frames == r.frames * 2U, "opus mid-stream BOS: exact 2x frames");
        std::printf("  Ogg Opus chained (EOS & mid-stream BOS): %zu frames OK\n", rc.frames);
    }

    /* ---- Ogg Opus mono 48 kHz ---- */
    {
        const RunResult r = run_decoder(op, opus_mono, 181U, 1024U);
        CHECK(!r.saw_error && !r.saw_eof, "opus mono: no error/EOF");
        CHECK(r.fmt.sample_rate_hz == 48000U && r.fmt.channels == 1U, "opus mono: fmt");
        CHECK(r.frames >= 10000U, "opus mono: frames");
        check_s32_16_alignment(r.samples, "opus mono PCM");
    }

    /* ---- Межкодековый BOS: Opus -> Vorbis ---- */
    {
        std::vector<uint8_t> mixed = opus;
        mixed.insert(mixed.end(), vorbis.begin(), vorbis.end());
        const RunResult r = run_decoder(op, mixed, 4096U, 4096U);
        CHECK(r.saw_eof && !r.saw_error, "opus -> vorbis BOS yields EOF handoff");
        CHECK(r.eof_consumed == 0U, "opus -> vorbis EOF keeps BOS at consumed == 0");
        CHECK(r.consumed_total == opus.size(), "opus -> vorbis stops at exact Vorbis BOS");
    }

    op->reset(nullptr);
    CHECK(g_psram_cur_bytes == 0U && g_psram_live.empty(), "opus reset leaks 0 PSRAM bytes");
    std::printf("  Ogg Opus PSRAM after reset: %zu B live (%zu allocs)\n",
                g_psram_cur_bytes, g_psram_live.size());

    /* ---- Ogg Vorbis stereo 44.1 kHz ---- */
    g_psram_peak_bytes = 0U;
    g_psram_total_allocs = 0U;
    const auto *vb = omnia_vorbis_ops();
    {
        const RunResult r = run_decoder(vb, vorbis, 173U, 512U);
        CHECK(!r.saw_error && !r.saw_eof, "vorbis stereo: no error/EOF");
        CHECK(r.format_changes == 1, "vorbis stereo: single FORMAT_CHANGED");
        CHECK(r.fmt.sample_rate_hz == 44100U && r.fmt.channels == 2U && r.fmt.valid_bits == 16U, "vorbis stereo: fmt");
        CHECK(r.frames >= 9000U, "vorbis stereo: decoded >= 9000 frames");
        check_s32_16_alignment(r.samples, "vorbis stereo PCM");
        const double hz_l = estimate_hz(r.samples, 2U, 0U, 44100U);
        const double hz_r = estimate_hz(r.samples, 2U, 1U, 44100U);
        CHECK(std::fabs(hz_l - 1000.0) < 40.0, "vorbis stereo L ~1000 Hz");
        CHECK(std::fabs(hz_r - 500.0) < 40.0, "vorbis stereo R ~500 Hz");
        std::printf("  Ogg Vorbis stereo: %zu frames, L=%.1f Hz, R=%.1f Hz, peak PSRAM=%zu B\n",
                    r.frames, hz_l, hz_r, g_psram_peak_bytes);
        CHECK(g_psram_total_allocs > 0U, "vorbis allocates strictly via PSRAM");

        /* Сцеплённый Ogg Vorbis (EOS + новый serial) */
        auto seg2 = vorbis;
        ogg_patch_flags_and_serial(seg2, 0xBEEF0002U, false);
        std::vector<uint8_t> chained = vorbis;
        chained.insert(chained.end(), seg2.begin(), seg2.end());
        const RunResult rc = run_decoder(vb, chained, 257U, 2048U);
        CHECK(!rc.saw_error && !rc.saw_eof, "vorbis chained EOS: no error/EOF");
        CHECK(rc.format_changes == 1, "vorbis chained EOS: seamless format_changes == 1");
        CHECK(rc.frames == r.frames * 2U, "vorbis chained EOS: exact 2x frames");

        /* Mid-stream BOS без EOS */
        auto no_eos = vorbis;
        ogg_patch_flags_and_serial(no_eos, 0x33334444U, true);
        std::vector<uint8_t> mid = no_eos;
        mid.insert(mid.end(), seg2.begin(), seg2.end());
        const RunResult rm = run_decoder(vb, mid, 521U, 2048U);
        CHECK(!rm.saw_error && !rm.saw_eof, "vorbis mid-stream BOS: no error/EOF");
        CHECK(rm.frames == r.frames * 2U, "vorbis mid-stream BOS: exact 2x frames");
        std::printf("  Ogg Vorbis chained (EOS & mid-stream BOS): %zu frames OK\n", rc.frames);
    }

    /* ---- Ogg Vorbis mono 48 kHz ---- */
    {
        const RunResult r = run_decoder(vb, vorbis_mono, 199U, 1024U);
        CHECK(!r.saw_error && !r.saw_eof, "vorbis mono: no error/EOF");
        CHECK(r.fmt.sample_rate_hz == 48000U && r.fmt.channels == 1U, "vorbis mono: fmt");
        CHECK(r.frames >= 10000U, "vorbis mono: frames");
        check_s32_16_alignment(r.samples, "vorbis mono PCM");
    }

    /* ---- Межкодековый BOS: Vorbis -> Opus ---- */
    {
        std::vector<uint8_t> mixed = vorbis;
        mixed.insert(mixed.end(), opus.begin(), opus.end());
        const RunResult r = run_decoder(vb, mixed, 4096U, 4096U);
        CHECK(r.saw_eof && !r.saw_error, "vorbis -> opus BOS yields EOF handoff");
        CHECK(r.eof_consumed == 0U, "vorbis -> opus EOF keeps BOS at consumed == 0");
        CHECK(r.consumed_total == vorbis.size(), "vorbis -> opus stops at exact Opus BOS");
    }

    /* ---- Стойкость к мусору перед OggS ---- */
    {
        std::vector<uint8_t> junked = {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22, 0x33, 0x44, 0x55};
        junked.insert(junked.end(), opus.begin(), opus.end());
        const RunResult r = run_decoder(op, junked, 1024U, 2048U);
        CHECK(!r.saw_error && r.frames >= 10000U, "opus resyncs after leading junk");
        op->reset(nullptr);
    }

    vb->reset(nullptr);
    CHECK(g_psram_cur_bytes == 0U && g_psram_live.empty(), "vorbis reset leaks 0 PSRAM bytes");
    std::printf("  Ogg Vorbis PSRAM after reset: %zu B live (%zu allocs)\n",
                g_psram_cur_bytes, g_psram_live.size());

    if (failures) {
        std::fprintf(stderr, "test_opus_vorbis_decoders: %d FAILURES\n", failures);
        return 1;
    }
    std::puts("[OK] test_opus_vorbis_decoders: Opus + Vorbis + PSRAM + chained EOS/BOS passed");
    return 0;
}
