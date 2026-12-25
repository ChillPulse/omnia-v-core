/* Host test: header-only BS.1770 K-weighting + LUFS-trim math
 * (src/esp32/web/omnia_lufs.h) — «Авто-уровень громкости (LUFS)»,
 * цель −18.0 LUFS, шаг 0.5 дБ, диапазон ±12 дБ, ReplayGain для AT32. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "omnia_lufs.h"
#include "omnia_web_api.h"

static void test_filter_design(void)
{
    omnia_lufs_meter_t m;
    memset(&m, 0, sizeof(m));
    omnia_lufs_meter_design(&m, 16000.0f);
    /* 1.5 с × 16 кГц = 24000 кадров окна. */
    assert(m.window_frames == 24000U);

    /* Stage 1 high-shelf: на DC ровно 0 дБ (1.0), на Nyquist ровно +4 дБ
     * (vh = 10^(3.99984385397/20) ≈ 1.5849) — аналитически из коэффициентов. */
    const double shelf_dc = (m.shelf_b[0] + m.shelf_b[1] + m.shelf_b[2]) /
                            (1.0 + (double)m.shelf_a[1] + (double)m.shelf_a[2]);
    const double shelf_ny = (m.shelf_b[0] - m.shelf_b[1] + m.shelf_b[2]) /
                            (1.0 - (double)m.shelf_a[1] + (double)m.shelf_a[2]);
    assert(shelf_dc > 0.999 && shelf_dc < 1.001);
    assert(shelf_ny > 1.57 && shelf_ny < 1.60);

    /* Stage 2 RLB high-pass: на DC ≈ 0, на Nyquist ≈ 1. */
    const double hp_dc = ((double)m.hp_b[0] + m.hp_b[1] + m.hp_b[2]) /
                         (1.0 + (double)m.hp_a[1] + (double)m.hp_a[2]);
    const double hp_ny = ((double)m.hp_b[0] - m.hp_b[1] + m.hp_b[2]) /
                         (1.0 - (double)m.hp_a[1] + (double)m.hp_a[2]);
    assert(fabs(hp_dc) < 1e-5);
    assert(hp_ny > 0.99 && hp_ny < 1.01);

    /* Смена частоты перепроектирует окно (катч-ап не валиден). */
    omnia_lufs_meter_reset(&m, 44100.0f);
    assert(m.window_frames == 66150U); /* 1.5 с × 44.1 кГц */
}

static void test_lufs_scale_and_median(void)
{
    /* Нормированная шкала BS.1770: sumsq копится по всем каналам, а
     * mean_sq считается на канал — sumsq / (fed_frames × channels).
     * Стерео (channels = 2): Σ одного заполненного канала (sumsq = N)
     * даёт mean_sq 0.5 ≈ −3.70 LUFS; без /channels метер делил только на
     * кадры и завышал стерео-уровень ровно на 10·log10(2) = +3.01 дБ. */
    omnia_lufs_meter_t m;
    memset(&m, 0, sizeof(m));
    m.channels = 2U; /* стерео: число каналов хранит сам метер */
    m.window_frames = 1000U;
    m.fed_frames = 1000U;
    m.sumsq = 1.0 * 1000.0;
    assert(fabs(omnia_lufs_meter_lufs(&m) - (-3.7013f)) < 1e-3);
    m.sumsq = 0.5 * 1000.0; /* mean_sq 0.25 */
    assert(fabs(omnia_lufs_meter_lufs(&m) - (-6.7116f)) < 1e-3);
    /* Полный синус на ОБОИХ каналах: sumsq = 2×N → mean_sq 1.0. */
    m.sumsq = 1.0 * 1000.0 * 2.0;
    assert(fabs(omnia_lufs_meter_lufs(&m) - (-0.691f)) < 1e-4);
    /* Моно-эквивалент того же mean_sq 0.5 при channels = 1. */
    m.channels = 1U;
    m.sumsq = 0.5 * 1000.0;
    assert(fabs(omnia_lufs_meter_lufs(&m) - (-3.7013f)) < 1e-3);
    m.channels = 2U;
    m.sumsq = 0.0;
    assert(omnia_lufs_meter_lufs(&m) <= OMNIA_LUFS_SILENCE_FLOOR);

    /* Медиана трёх окон: порядок не важен. */
    assert(omnia_lufs_median3(1.0f, 2.0f, 3.0f) == 2.0f);
    assert(omnia_lufs_median3(3.0f, 1.0f, 2.0f) == 2.0f);
    assert(omnia_lufs_median3(-4.0f, 4.0f, 0.0f) == 0.0f);
    assert(omnia_lufs_median3(5.0f, 5.0f, -9.0f) == 5.0f);
}

static void test_trim_quantize_and_silence(void)
{
    /* Целевой −18 LUFS: станция громче (−14.3) → −3.7 дБ → −7 половин,
     * квантование ровно 0.5 дБ (−14.0 → −4.0 дБ → −8 половин). */
    assert(omnia_lufs_trim_half_db(-18.0f, -14.3f) == -7);
    assert(omnia_lufs_trim_half_db(-18.0f, -14.0f) == -8);
    /* Тише цели (−25) → +7 дБ → +14 половин. */
    assert(omnia_lufs_trim_half_db(-18.0f, -25.0f) == 14);
    /* Пересыщен / слишком тихо → clamp ±12 дБ (±24 половины). */
    assert(omnia_lufs_trim_half_db(-18.0f, -30.0f) == OMNIA_LUFS_TRIM_MAX_HALF);
    assert(omnia_lufs_trim_half_db(-18.0f, -5.0f) == OMNIA_LUFS_TRIM_MIN_HALF);
    /* Окно тишины/обрыва не калибруется → 0 = «не откалибрована». */
    assert(omnia_lufs_trim_half_db(-18.0f, OMNIA_LUFS_SILENCE_FLOOR) == 0);
    assert(omnia_lufs_trim_half_db(-18.0f, -120.0f) == 0);

    assert(omnia_lufs_trim_db(-7) == -3.5f);
    assert(omnia_lufs_trim_db(0) == 0.0f);
    assert(omnia_lufs_trim_db(24) == 12.0f);
}

static void test_replaygain_matches_spec(void)
{
    /* Спецификация: итог = clamp(user + trim, −96, 0); AT32 считает
     * clamp(user + rg, −96, +6) — значит replaygain должен давать ровно
     * это равенство для ВСЕХ пар ползунок×поправка, а сам rg ∈ [−12,+12]. */
    for (double u = -96.0; u <= 1e-9; u += 0.5) {
        for (int t = OMNIA_LUFS_TRIM_MIN_HALF; t <= OMNIA_LUFS_TRIM_MAX_HALF; ++t) {
            const float rg = omnia_lufs_replaygain_db((float)u, (int8_t)t);
            assert(rg >= -12.0f - 1e-4f && rg <= 12.0f + 1e-4f);
            double total = (double)u + (double)rg;
            if (total > 0.0) total = 0.0;
            if (total < -96.0) total = -96.0;
            double want = (double)u + t * 0.5;
            if (want > 0.0) want = 0.0;
            if (want < -96.0) want = -96.0;
            assert(fabs(total - want) < 1e-6);
        }
    }
    /* Ползунок НЕ двигается: −30 дБ + трим −7 половин (−3.5 дБ) →
     * на канал ровно −3.5 дБ (поправка целиком уезжает в replaygain). */
    assert(omnia_lufs_replaygain_db(-30.0f, -7) == -3.5f);
    /* user+trim>0 → ужимаем до нуля (итог ровно 0 дБ). */
    assert(omnia_lufs_replaygain_db(-3.0f, 10) == 3.0f);
}

static void test_meter_three_windows(void)
{
    omnia_lufs_meter_t m;
    memset(&m, 0, sizeof(m));
    omnia_lufs_meter_design(&m, 16000.0f);

    /* Тишина: окно собирается, но уровень ниже пола → не валидно. */
    static int32_t zeros[24000U * 2U];
    omnia_lufs_meter_feed(&m, zeros, 24000U, 2U);
    assert(m.channels == 2U); /* feed запоминает число каналов (BS.1770) */
    assert(omnia_lufs_meter_window_done(&m));
    assert(!(omnia_lufs_meter_lufs(&m) > OMNIA_LUFS_SILENCE_FLOOR));
    omnia_lufs_meter_restart_window(&m);
    assert(!omnia_lufs_meter_window_done(&m));

    /* Громкая сирена ±1e6 (K-weighted ≈ −63 LUFS после деления на каналы):
     * ровно 3 окна по 1.5 с, медиана → trim упирается в +12 дБ. */
    static int32_t loud[24000U * 3U * 2U];
    for (size_t i = 0U; i < 24000U * 3U; ++i) {
        const int32_t v = (i & 1U) ? 1000000 : -1000000;
        loud[i * 2U] = v;
        loud[i * 2U + 1U] = v;
    }
    float windows[3];
    unsigned n = 0U;
    size_t off = 0U;
    const size_t total = 24000U * 3U;
    while (n < 3U && off < total) {
        const uint32_t before = m.fed_frames;
        omnia_lufs_meter_feed(&m, loud + off * 2U, total - off, 2U);
        const uint32_t after = m.fed_frames;
        off += (after > before) ? (size_t)(after - before) : (total - off);
        if (!omnia_lufs_meter_window_done(&m)) break;
        windows[n++] = omnia_lufs_meter_lufs(&m);
        omnia_lufs_meter_restart_window(&m);
    }
    assert(n == 3U);
    assert(windows[0] > OMNIA_LUFS_SILENCE_FLOOR);
    assert(windows[1] > OMNIA_LUFS_SILENCE_FLOOR);
    assert(windows[2] > OMNIA_LUFS_SILENCE_FLOOR);
    const float median = omnia_lufs_median3(windows[0], windows[1], windows[2]);
    assert(omnia_lufs_trim_half_db(OMNIA_LUFS_TARGET_DB, median) ==
           OMNIA_LUFS_TRIM_MAX_HALF);
}

static void test_lufs_session_url_binding_and_reset(void)
{
    /* Нормализация URL: http/https эквивалентны, хост в нижнем регистре,
     * хвостовой '/' отбрасывается, мусор и пустые строки отвергаются. */
    char ka[128], kb[128];
    assert(omnia_web_url_key("https://Radio.Example/live/", ka, sizeof(ka)));
    assert(omnia_web_url_key("http://RADIO.example/live", kb, sizeof(kb)));
    assert(strcmp(ka, "radio.example/live") == 0);
    assert(strcmp(ka, kb) == 0);
    assert(omnia_web_url_keys_equal("https://Radio.Example/live/",
                                    "http://radio.example/live"));
    assert(omnia_web_url_keys_equal("http://Example.ORG/", "https://example.org"));
    assert(!omnia_web_url_keys_equal("https://a.example/live", "https://b.example/live"));
    assert(!omnia_web_url_keys_equal("", "https://a.example/live"));
    assert(!omnia_web_url_key("   ", ka, sizeof(ka)));
    assert(!omnia_web_url_key("http://", ka, sizeof(ka)));

    /* Отчёт LUFS: строго при активной откалиброванной сессии и совпадении
     * нормализованного lufs_url с нормализованным requested_url. */
    assert(omnia_web_radio_lufs_report(true, true, -6,
                                       "http://RADIO.example/live/",
                                       "https://radio.example/live") == -6);
    /* Точные 0.0 дБ — легальная калибровка, проходит при совпадении URL. */
    assert(omnia_web_radio_lufs_report(true, true, 0,
                                       "https://radio.example/live",
                                       "http://Radio.Example/live/") == 0);
    /* Чужой lufs_url -> 127! */
    assert(omnia_web_radio_lufs_report(true, true, -6,
                                       "https://other.example/live",
                                       "https://radio.example/live") == OMNIA_WEB_LUFS_UNCAL);
    /* Пустой lufs_url или пустой requested_url -> 127! */
    assert(omnia_web_radio_lufs_report(true, true, -6, "",
                                       "https://radio.example/live") == OMNIA_WEB_LUFS_UNCAL);
    assert(omnia_web_radio_lufs_report(true, true, -6,
                                       "https://radio.example/live", "") == OMNIA_WEB_LUFS_UNCAL);
    /* Неактивная сессия (после PLAY другой станции или STOP) -> 127! */
    assert(omnia_web_radio_lufs_report(false, true, -6,
                                       "https://radio.example/live",
                                       "https://radio.example/live") == OMNIA_WEB_LUFS_UNCAL);
    /* Некалиброванная -> 127! */
    assert(omnia_web_radio_lufs_report(true, false, -6,
                                       "https://radio.example/live",
                                       "https://radio.example/live") == OMNIA_WEB_LUFS_UNCAL);

    /* Симуляция смены станции / STOP: сброс полей сессии -> немедленно 127. */
    bool session = true;
    bool calibrated = true;
    int8_t trim = -6;
    const char *lufs_url = "https://station-a.example/stream/";
    const char *req_url = "https://station-a.example/stream/";
    assert(omnia_web_radio_lufs_report(session, calibrated, trim, lufs_url, req_url) == -6);
    /* Пользователь запускает станцию B -> сброс session/calibrated/trim/url. */
    session = false;
    calibrated = false;
    trim = 0;
    lufs_url = "";
    req_url = "https://station-b.example/stream/";
    assert(omnia_web_radio_lufs_report(session, calibrated, trim, lufs_url, req_url) ==
           OMNIA_WEB_LUFS_UNCAL);
}

int main(void)
{
    test_filter_design();
    test_lufs_scale_and_median();
    test_trim_quantize_and_silence();
    test_replaygain_matches_spec();
    test_meter_three_windows();
    test_lufs_session_url_binding_and_reset();
    puts("[OK] BS.1770 meter, median3, ±12 dB trim, ReplayGain and LUFS URL-bound reset");
    return 0;
}
