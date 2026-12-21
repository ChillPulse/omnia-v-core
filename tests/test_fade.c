/*
 * test_fade.c — хост-тест микро-фейда 45 мс со S-кривой (omnia_fade.h):
 *   - форма кривой: S(t) = 0.5·(1 − cos(π·t)) — монотонность, симметрия
 *     S(t)+S(1−t)=1, нулевые скорости у концов (быстрее линейной у 0 и 1);
 *   - fade-in 0 -> 1.0 ровно за 2160 сэмплов @ 48 кГц и 1985 @ 44,1 кГц
 *     (45 мс = 1984.5 кадра — последний кадр добирает снап в 1.0);
 *   - непрерывность: первый сэмпл тишины == последний сэмпл звука
 *     (без скачка амплитуды — анти-поп «пык-пык» на TPA3221);
 *   - fade-out до нуля и переход на чистые нули;
 *   - gate_open() сбрасывает в 0; scale_out() гасит хвост блока;
 *   - смена Fs пересчитывает шаг.
 */
#include "omnia_fade.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define FS44 44100U
#define FS48 48000U
#define FRAMES44 ((size_t)(FS44 * OMNIA_FADE_MS / 1000U))  /* 1984 (45 мс = 1984.5) */
#define FRAMES48 ((size_t)(FS48 * OMNIA_FADE_MS / 1000U))  /* 2160 */

static void fill_const(int32_t *lr, size_t frames, int32_t v)
{
    for (size_t i = 0; i < frames * 2U; ++i) lr[i] = v;
}

/* S-кривая: форма, границы, симметрия, монотонность. */
static void test_s_curve_shape(void)
{
    assert(omnia_fade_s_curve(0.0) == 0.0);
    assert(omnia_fade_s_curve(1.0) == 1.0);
    assert(omnia_fade_s_curve(-0.5) == 0.0);   /* зажим за пределами */
    assert(omnia_fade_s_curve(1.5) == 1.0);
    assert(fabs(omnia_fade_s_curve(0.5) - 0.5) < 1e-12);

    double prev = -1.0;
    for (int i = 0; i <= 100; ++i) {
        const double t = (double)i / 100.0;
        const double v = omnia_fade_s_curve(t);
        assert(v > prev);
        prev = v;
        /* Симметрия ease-in-out: S(t) + S(1−t) = 1. */
        assert(fabs(v + omnia_fade_s_curve(1.0 - t) - 1.0) < 1e-12);
    }
    /* У концов кривая медленнее линейной — нулевые скорости на стыках. */
    assert(omnia_fade_s_curve(0.01) < 0.01);
    assert(omnia_fade_s_curve(0.99) > 0.99);
    puts("[OK] S-кривая 0.5·(1−cos πt): монотонная, симметричная, с плоскими концами");
}

static void test_rate_step(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    assert(f.gain == 0.0 && f.t == 0.0 && !f.playing);
    /* step = 1/(fs · 45 мс): 2160 шагов @48к, 1984.5 @44,1к. */
    assert(f.step > 0.0 && f.step * (double)FRAMES48 > 0.999999);
    omnia_fade_set_rate(&f, FS44);
    assert(f.step * (44100.0 * (double)OMNIA_FADE_MS / 1000.0) > 0.999999);
    omnia_fade_init(&f, 0U); /* защита от деления на ноль */
    assert(f.step == 1.0);
    puts("[OK] шаг фейда: 2160/1984.5 сэмплов при 48/44.1 кГц (45 мс)");
}

static void test_fade_in_and_out_48k(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    static int32_t buf[FRAMES48 * 2U];

    /* Fade-in: первый сэмпл ≈ 0 (S-кривая у начала почти плоская),
     * амплитуда растёт по cos-форме до 1.0 ровно на 2160-м кадре. */
    fill_const(buf, FRAMES48, 1000000);
    omnia_fade_audio(&f, buf, FRAMES48);
    assert(f.playing && f.gain == 1.0 && f.t == 1.0); /* снап ровно в 1.0 */
    assert(buf[0] >= 0 && buf[0] < 2);                /* S(1/2160)·1e6 ≈ 0.5 */
    assert(buf[2] > buf[0]);                          /* растёт */
    assert(buf[(FRAMES48 - 1U) * 2U] == 1000000);     /* gain==1: без искажений */
    /* S-кривая: s[i] ≈ 1000000 · S((i+1)/2160). */
    for (size_t i = 0; i < FRAMES48; i += 97U) {
        const double want = 1000000.0 *
            omnia_fade_s_curve((double)(i + 1U) / (double)FRAMES48);
        const double got = (double)buf[i * 2U];
        assert(got > want - 2.0 && got < want + 2.0);
    }
    /* Середина фейда — ровно половина амплитуды (S(0.5) = 0.5). */
    assert(buf[1079U * 2U] >= 499998 && buf[1079U * 2U] <= 500002);

    /* Непрерывность: первый сэмпл тишины == последний сэмпл звука. */
    const int32_t last_l = buf[(FRAMES48 - 1U) * 2U];
    const int32_t last_r = buf[(FRAMES48 - 1U) * 2U + 1U];
    fill_const(buf, FRAMES48, 0);
    omnia_fade_silence(&f, buf, FRAMES48);
    assert(buf[0] == last_l && buf[1] == last_r);   /* нулевой скачок */

    /* Fade-out: убывает (не растёт) и гаснет примерно за 45 мс. */
    assert(f.playing);
    for (size_t i = 1; i < FRAMES48; ++i) {
        assert(buf[i * 2U] <= buf[(i - 1U) * 2U]);
    }
    size_t emitted = 0;
    while (f.playing && emitted < 4U * FRAMES48) {
        fill_const(buf, FRAMES48, 0);
        omnia_fade_silence(&f, buf, FRAMES48);
        emitted += FRAMES48;
    }
    assert(!f.playing && f.gain == 0.0 && f.t == 0.0);
    assert(emitted <= 2U * FRAMES48); /* гаснет в первых двух буферах (45 мс) */
    /* Дальше — всегда чистые нули. */
    fill_const(buf, FRAMES48, 777);
    omnia_fade_silence(&f, buf, FRAMES48);
    for (size_t i = 0; i < FRAMES48 * 2U; ++i) assert(buf[i] == 0);

    puts("[OK] fade-in/fade-out 45 мс @48 кГц (S-кривая), непрерывная амплитуда");
}

static void test_fade_out_44k_exact_length(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS44);
    static int32_t buf[FRAMES44 * 2U];

    fill_const(buf, FRAMES44, 600000);
    omnia_fade_audio(&f, buf, FRAMES44);
    /* 45 мс @44,1 кГц = 1984.5 кадра: 1984 кадра — ещё не конец,
     * один дополнительный кадр добирает снап t == 1.0. */
    assert(f.t < 1.0 && f.gain > 0.99999);
    fill_const(buf, 1U, 600000);
    omnia_fade_audio(&f, buf, 1U);
    assert(f.gain == 1.0 && f.t == 1.0);

    fill_const(buf, FRAMES44, 0);
    omnia_fade_silence(&f, buf, FRAMES44);
    assert(buf[0] == 600000);                       /* стык без разрыва */
    assert(f.playing);
    for (size_t i = 1; i < FRAMES44; ++i) {
        assert(buf[i * 2U] <= buf[(i - 1U) * 2U]);  /* спад монотонный */
    }
    /* Хвост fade-out добирает не более второго буфера (1984.5 кадров). */
    size_t emitted = 0;
    while (f.playing && emitted < 4U * FRAMES44) {
        fill_const(buf, FRAMES44, 0);
        omnia_fade_silence(&f, buf, FRAMES44);
        emitted += FRAMES44;
    }
    assert(!f.playing && f.gain == 0.0 && f.t == 0.0);
    assert(emitted <= 2U * FRAMES44);
    puts("[OK] fade-out 1984.5 сэмпла @44,1 кГц (снап на 1985-м)");
}

static void test_gate_open_restarts_from_zero(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS44);
    static int32_t buf[FRAMES44 * 2U];

    /* Дошли до единицы... */
    fill_const(buf, FRAMES44, 500000);
    omnia_fade_audio(&f, buf, FRAMES44);
    fill_const(buf, 1U, 500000);
    omnia_fade_audio(&f, buf, 1U);
    assert(f.gain == 1.0);

    /* ...гейт закрылся (underrun/стоп), затем открылся заново: строго с 0. */
    fill_const(buf, FRAMES44, 0);
    omnia_fade_silence(&f, buf, FRAMES44);
    if (f.playing) { /* хвост fade-out добирает следующий буфер */
        fill_const(buf, FRAMES44, 0);
        omnia_fade_silence(&f, buf, FRAMES44);
    }
    assert(f.gain == 0.0 && f.t == 0.0 && !f.playing);
    omnia_fade_gate_open(&f);
    assert(f.t == 0.0 && f.gain == 0.0);
    fill_const(buf, FRAMES44 / 4U, 500000);
    omnia_fade_audio(&f, buf, FRAMES44 / 4U);
    /* 496 кадров @44,1к = t ≈ 0.25 → S(0.25) ≈ 0.146. */
    assert(f.gain > 0.0 && f.gain < 0.3);           /* ещё в начале fade-in */
    assert(buf[0] >= 0 && buf[0] < 5000);           /* S-старт: почти 0 */
    assert(buf[100U * 2U] > 0);                     /* к середине уже слышно */
    for (size_t i = 1; i < FRAMES44 / 4U; ++i) {
        assert(buf[i * 2U] >= buf[(i - 1U) * 2U]);  /* растёт по S-кривой */
    }
    puts("[OK] gate_open: fade-in заново с нуля (S-кривая)");
}

static void test_scale_out_tail(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    static int32_t buf[FRAMES48 * 2U];

    /* Аудио на полной громкости: сначала доводим gain до 1.0. */
    fill_const(buf, FRAMES48, 900000);
    omnia_fade_audio(&f, buf, FRAMES48);
    assert(f.gain == 1.0);

    /* Смена станции: хвост блока гасится по S-кривой вместо обрыва. */
    fill_const(buf, 64, 900000);
    omnia_fade_scale_out(&f, buf, 64);
    assert(buf[0] == 900000);                       /* первый кадр без спада */
    /* 63 шага из 2160 → t ≈ 0.971 → S ≈ 0.998: спад есть, но пока мал. */
    assert(buf[62 * 2U] < 900000 && buf[62 * 2U] > 890000);
    assert(f.gain > 0.9 && f.playing);
    assert(f.raw_last[0] == 900000);                /* сырой хвост для тишины */

    /* Непрерывность: тишина продолжает с последнего масштабированного. */
    const int32_t cont = buf[(64 - 1U) * 2U]; /* L-сэмпл кадра 63 */
    fill_const(buf, FRAMES48, 0);
    omnia_fade_silence(&f, buf, FRAMES48);
    assert(buf[0] == cont);

    /* Длинный хвост гаснет до нуля (≈ 45 мс суммарно). */
    omnia_fade_gate_open(&f);
    fill_const(buf, FRAMES48, 900000);
    omnia_fade_audio(&f, buf, FRAMES48);
    assert(f.gain == 1.0);
    size_t total = 0;
    fill_const(buf, 64, 900000);
    while (f.playing && total < 8U * FRAMES48) {
        omnia_fade_scale_out(&f, buf, 64);
        total += 64;
        fill_const(buf, 64, 900000);
    }
    assert(!f.playing && f.gain == 0.0 && f.t == 0.0);
    /* 2160 шагов по 63 на буфер: 35 буферов × 64 = 2240 ≤ 45 мс + 2 буфера. */
    assert(total <= FRAMES48 + 128U);
    puts("[OK] scale_out: хвост блока гасится без обрыва");
}

static void test_degenerate_inputs(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    int32_t one[2] = {123, -456};
    omnia_fade_audio(&f, NULL, 4);      /* не падает */
    omnia_fade_audio(&f, one, 0);       /* не падает */
    omnia_fade_silence(&f, one, 1);     /* playing=false -> нули */
    assert(one[0] == 0 && one[1] == 0);
    omnia_fade_scale_out(NULL, one, 1);
    omnia_fade_gate_open(NULL);
    omnia_fade_set_rate(NULL, FS48);
    omnia_fade_init(NULL, FS48);
    puts("[OK] NULL/нулевые размеры безопасны");
}

int main(void)
{
    test_s_curve_shape();
    test_rate_step();
    test_fade_in_and_out_48k();
    test_fade_out_44k_exact_length();
    test_gate_open_restarts_from_zero();
    test_scale_out_tail();
    test_degenerate_inputs();
    puts("[OK] Микро-фейд 45 мс S-кривой: fade-in/out, непрерывность, gate/scale-out");
    return 0;
}
