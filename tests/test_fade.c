/*
 * test_fade.c — хост-тест микро-фейда 20 мс (omnia_fade.h):
 *   - fade-in 0 -> 1.0 ровно за 882 сэмпла @ 44,1 кГц / 960 @ 48 кГц;
 *   - непрерывность: первый сэмпл тишины == последний сэмпл звука
 *     (без скачка амплитуды — анти-поп на УНЧ без линии MUTE);
 *   - fade-out до нуля и переход на чистые нули;
 *   - gate_open() сбрасывает в 0; scale_out() гасит хвост блока;
 *   - смена Fs пересчитывает шаг.
 */
#include "omnia_fade.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FS44 44100U
#define FS48 48000U
#define FRAMES44 ((size_t)(FS44 * OMNIA_FADE_MS / 1000U))  /* 882 */
#define FRAMES48 ((size_t)(FS48 * OMNIA_FADE_MS / 1000U))  /* 960 */

static void fill_const(int32_t *lr, size_t frames, int32_t v)
{
    for (size_t i = 0; i < frames * 2U; ++i) lr[i] = v;
}

static void test_rate_step(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    assert(f.gain == 0.0 && !f.playing);
    /* step = 1/(fs · 20 мс): 960 шагов @48к, 882 @44,1к. */
    assert(f.step > 0.0 && f.step * (double)FRAMES48 > 0.999999);
    omnia_fade_set_rate(&f, FS44);
    assert(f.step * (double)FRAMES44 > 0.999999);
    omnia_fade_init(&f, 0U); /* защита от деления на ноль */
    assert(f.step == 1.0);
    puts("[OK] шаг фейда: 882/960 сэмплов при 44.1/48 кГц");
}

static void test_fade_in_and_out_48k(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS48);
    static int32_t buf[FRAMES48 * 2U];

    /* Fade-in: первый сэмпл почти 0, амплитуда растёт линейно до 1.0. */
    fill_const(buf, FRAMES48, 1000000);
    omnia_fade_audio(&f, buf, FRAMES48);
    assert(f.playing && f.gain == 1.0);            /* снап ровно в 1.0 */
    assert(buf[0] > 0 && buf[0] < 2000);           /* ~1000000/960 */
    assert(buf[2] > buf[0]);                        /* растёт */
    assert(buf[(FRAMES48 - 1U) * 2U] == 1000000);   /* gain==1: без искажений */
    /* Линейность: s[i] ≈ 1000000 · (i+1)/960. */
    for (size_t i = 0; i < FRAMES48; i += 97U) {
        const double want = 1000000.0 * (double)(i + 1U) / (double)FRAMES48;
        const double got = (double)buf[i * 2U];
        assert(got > want - 2000.0 && got < want + 2000.0);
    }

    /* Непрерывность: первый сэмпл тишины == последний сэмпл звука. */
    const int32_t last_l = buf[(FRAMES48 - 1U) * 2U];
    const int32_t last_r = buf[(FRAMES48 - 1U) * 2U + 1U];
    fill_const(buf, FRAMES48, 0);
    omnia_fade_silence(&f, buf, FRAMES48);
    assert(buf[0] == last_l && buf[1] == last_r);   /* нулевой скачок */

    /* Fade-out: убывает (не растёт) и гаснет за ~960±2 сэмплов. */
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
    assert(!f.playing && f.gain == 0.0);
    assert(emitted <= FRAMES48); /* погас в буфере 1 либо +1 буфер запаса */
    /* Дальше — всегда чистые нули. */
    fill_const(buf, FRAMES48, 777);
    omnia_fade_silence(&f, buf, FRAMES48);
    for (size_t i = 0; i < FRAMES48 * 2U; ++i) assert(buf[i] == 0);

    puts("[OK] fade-in/fade-out 20 мс @48 кГц, непрерывная амплитуда");
}

static void test_fade_out_44k_exact_length(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS44);
    static int32_t buf[FRAMES44 * 2U];

    fill_const(buf, FRAMES44, 600000);
    omnia_fade_audio(&f, buf, FRAMES44);
    assert(f.gain == 1.0);

    fill_const(buf, FRAMES44, 0);
    omnia_fade_silence(&f, buf, FRAMES44);
    assert(buf[0] == 600000);                       /* стык без разрыва */
    /* Один буфер 882 сэмпла не обязан погасить всё (запас ±2 сэмпла). */
    if (f.playing) {
        fill_const(buf, FRAMES44, 0);
        omnia_fade_silence(&f, buf, FRAMES44);
    }
    assert(!f.playing && f.gain == 0.0);
    puts("[OK] fade-out 882 сэмпла @44,1 кГц");
}

static void test_gate_open_restarts_from_zero(void)
{
    omnia_fade_t f;
    omnia_fade_init(&f, FS44);
    static int32_t buf[FRAMES44 * 2U];

    /* Дошли до единицы... */
    fill_const(buf, FRAMES44, 500000);
    omnia_fade_audio(&f, buf, FRAMES44);
    assert(f.gain == 1.0);

    /* ...гейт закрылся (underrun/стоп), затем открылся заново: строго с 0. */
    fill_const(buf, FRAMES44, 0);
    omnia_fade_silence(&f, buf, FRAMES44);
    if (f.playing) { /* хвост fade-out добирает следующий буфер */
        fill_const(buf, FRAMES44, 0);
        omnia_fade_silence(&f, buf, FRAMES44);
    }
    assert(f.gain == 0.0 && !f.playing);
    omnia_fade_gate_open(&f);
    fill_const(buf, FRAMES44, 500000);
    omnia_fade_audio(&f, buf, FRAMES44 / 4U);
    assert(f.gain > 0.0 && f.gain < 0.3);           /* ещё в начале fade-in */
    assert(buf[0] > 0 && buf[0] < 5000);
    puts("[OK] gate_open: fade-in заново с нуля");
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

    /* Смена станции: хвост блока гасится линейно вместо обрыва. */
    fill_const(buf, 64, 900000);
    omnia_fade_scale_out(&f, buf, 64);
    assert(buf[0] == 900000);                       /* первый кадр без спада */
    assert(buf[62 * 2U] < 900000 && buf[62 * 2U] > 800000); /* спад ~62/960 */
    assert(f.gain > 0.9 && f.playing);
    assert(f.raw_last[0] == 900000);                /* сырой хвост для тишины */

    /* Непрерывность: тишина продолжает с последнего масштабированного. */
    const int32_t cont = buf[(64 - 1U) * 2U]; /* L-сэмпл кадра 63 */
    fill_const(buf, FRAMES48, 0);
    omnia_fade_silence(&f, buf, FRAMES48);
    assert(buf[0] == cont);

    /* Длинный хвост гаснет до нуля (≈ 20 мс суммарно). */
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
    assert(!f.playing && f.gain == 0.0);
    assert(total <= FRAMES48 + 64U);                /* ~960 сэмплов + буфер */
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
    test_rate_step();
    test_fade_in_and_out_48k();
    test_fade_out_44k_exact_length();
    test_gate_open_restarts_from_zero();
    test_scale_out_tail();
    test_degenerate_inputs();
    puts("[OK] Микро-фейд 20 мс: fade-in/out, непрерывность, gate/scale-out");
    return 0;
}
