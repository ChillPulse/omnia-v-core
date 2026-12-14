/*
 * test_resample.c — хост-тест omnia_resample.h (Stage-2 §5.4):
 * таблица целевых частот, memcpy-режим, линейная интерполяция ×2/×4/×1.5
 * через границы порций, бокс-усреднение при понижении.
 */
#include "omnia_resample.h"

#include <stdio.h>
#include <stdlib.h>

static int failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static void test_target_table(void)
{
    CHECK(omnia_resample_target(8000) == 48000, "8k -> 48k");
    CHECK(omnia_resample_target(11025) == 44100, "11.025k -> 44.1k");
    CHECK(omnia_resample_target(12000) == 48000, "12k -> 48k");
    CHECK(omnia_resample_target(16000) == 48000, "16k -> 48k");
    CHECK(omnia_resample_target(22050) == 44100, "22.05k -> 44.1k");
    CHECK(omnia_resample_target(24000) == 48000, "24k -> 48k");
    CHECK(omnia_resample_target(32000) == 48000, "32k -> 48k");
    CHECK(omnia_resample_target(44100) == 44100, "44.1k -> 44.1k");
    CHECK(omnia_resample_target(48000) == 48000, "48k -> 48k");
    CHECK(omnia_resample_target(88200) == 44100, "88.2k -> 44.1k");
    CHECK(omnia_resample_target(96000) == 48000, "96k -> 48k");
    CHECK(omnia_resample_target(176400) == 44100, "176.4k -> 44.1k");
    CHECK(omnia_resample_target(192000) == 48000, "192k -> 48k");
    CHECK(omnia_resample_target(0) == 0, "0 -> отказ");
    /* модуль-эвристика */
    CHECK(omnia_resample_target(44100 * 3) == 44100, "кратная 44.1k");
    CHECK(omnia_resample_target(48000 * 3) == 48000, "кратная 48k");
    /* ближайшая базовая */
    CHECK(omnia_resample_target(44000) == 44100, "44k ближе к 44.1k");
    CHECK(omnia_resample_target(47000) == 48000, "47k ближе к 48k");
}

static void test_passthrough(void)
{
    omnia_resample_t s;
    omnia_resample_init(&s, 44100, 44100);
    CHECK(s.mode == OMNIA_RESAMPLE_PASS, "режим PASS");
    int32_t in[64];
    int32_t out[64];
    for (int i = 0; i < 32; ++i) { in[i * 2] = i; in[i * 2 + 1] = -i; }
    const size_t n = omnia_resample_process(&s, in, 32, out, 32);
    CHECK(n == 32, "PASS: фреймы проходят один в один");
    CHECK(memcmp(in, out, sizeof(in)) == 0, "PASS: байт-в-байт");
}

/* Общий проверильщик линейного режима: позиция j-го выхода = j*num/den
 * входных семплов; ожидаемое значение — целочисленная интерполяция. */
static void check_linear_sequence(const int32_t *x, size_t n,
                                  uint32_t num, uint32_t den,
                                  const int32_t *got, size_t got_n)
{
    for (size_t j = 0; j < got_n; ++j) {
        const int64_t pos2 = (int64_t)j * num;      /* в единицах 1/den */
        const int64_t i0 = pos2 / den;
        const int64_t frac = pos2 - i0 * den;
        CHECK(i0 + 1 < (int64_t)n + 1, "позиция вышла за вход");
        if (i0 + 1 >= (int64_t)n) break;
        const int32_t a = x[i0 * 2];
        const int32_t b = x[(i0 + 1) * 2];
        const int32_t want = a + (int32_t)(((int64_t)(b - a) * frac) / den);
        if (got[j * 2] != want) {
            fprintf(stderr, "FAIL: lerp L j=%zu: got %d want %d\n",
                    j, got[j * 2], want);
            ++failures;
        }
        const int32_t a1 = x[i0 * 2 + 1];
        const int32_t b1 = x[(i0 + 1) * 2 + 1];
        const int32_t want1 = a1 + (int32_t)(((int64_t)(b1 - a1) * frac) / den);
        if (got[j * 2 + 1] != want1) {
            fprintf(stderr, "FAIL: lerp R j=%zu: got %d want %d\n",
                    j, got[j * 2 + 1], want1);
            ++failures;
        }
    }
}

/* Подаём вход двумя порциями — состояние должно переживать границу. */
static size_t run_linear_split(const omnia_resample_t *proto,
                               const int32_t *x, size_t n,
                               size_t split, int32_t *out, size_t out_cap)
{
    omnia_resample_t s = *proto;
    size_t produced = omnia_resample_process(&s, x, split, out, out_cap);
    produced += omnia_resample_process(&s, x + split * 2, n - split,
                                       out + produced * 2, out_cap - produced);
    return produced;
}

static void test_linear_x2_split(void)
{
    enum { N = 64, CAP = 512 };
    int32_t x[N * 2];
    int32_t out[CAP * 2];
    for (int i = 0; i < N; ++i) { x[i * 2] = i * 10; x[i * 2 + 1] = 1000 + i; }

    omnia_resample_t proto;
    omnia_resample_init(&proto, 22050, 44100);
    CHECK(proto.mode == OMNIA_RESAMPLE_LINEAR, "22.05k: режим LINEAR");
    CHECK(proto.step_num == 1 && proto.step_den == 2, "22.05k: шаг 1/2");

    const size_t got = run_linear_split(&proto, x, N, 37, out, CAP);
    CHECK(got >= 2 * N - 2, "x2: почти вдвое выходов");
    check_linear_sequence(x, N, 1, 2, out, got);
    /* Ключевой инвариант ×2: y[2k] == x[k]. */
    for (size_t k = 0; k + 1 < got / 2 + 1 && 2 * k < got; ++k) {
        if (2 * k < got && k < N && out[2 * k * 2] != x[k * 2]) {
            fprintf(stderr, "FAIL: x2 копия на j=%zu: got %d want %d\n",
                    2 * k, out[2 * k * 2], x[k * 2]);
            ++failures;
        }
    }
}

static void test_linear_x4_split(void)
{
    enum { N = 40, CAP = 512 };
    int32_t x[N * 2];
    int32_t out[CAP * 2];
    for (int i = 0; i < N; ++i) { x[i * 2] = i * 4; x[i * 2 + 1] = 500 - i; }

    omnia_resample_t proto;
    omnia_resample_init(&proto, 11025, 44100);
    CHECK(proto.mode == OMNIA_RESAMPLE_LINEAR && proto.step_num == 1 &&
              proto.step_den == 4,
          "11.025k: шаг 1/4");

    const size_t got = run_linear_split(&proto, x, N, 13, out, CAP);
    CHECK(got >= 4 * N - 4, "x4: почти вчетверо выходов");
    check_linear_sequence(x, N, 1, 4, out, got);
}

static void test_linear_x15_split(void)
{
    enum { N = 48, CAP = 512 };
    int32_t x[N * 2];
    int32_t out[CAP * 2];
    for (int i = 0; i < N; ++i) { x[i * 2] = i * 3; x[i * 2 + 1] = i; }

    omnia_resample_t proto;
    omnia_resample_init(&proto, 32000, 48000);
    CHECK(proto.mode == OMNIA_RESAMPLE_LINEAR && proto.step_num == 2 &&
              proto.step_den == 3,
          "32k: шаг 2/3");

    const size_t got = run_linear_split(&proto, x, N, 20, out, CAP);
    CHECK(got >= (N * 3) / 2 - 3, "x1.5: ~1.5 выходов");
    check_linear_sequence(x, N, 2, 3, out, got);
}

static void test_box_downsample_split(void)
{
    enum { N = 5, M = 4, CAP = 64 };
    int32_t a[N * 2];
    int32_t b[M * 2];
    int32_t out[CAP * 2];
    for (int i = 0; i < N; ++i) { a[i * 2] = 100 + i * 2; a[i * 2 + 1] = 200 + i; }
    for (int i = 0; i < M; ++i) { b[i * 2] = 300 + i * 2; b[i * 2 + 1] = 400 + i; }

    omnia_resample_t s;
    omnia_resample_init(&s, 88200, 44100);
    CHECK(s.mode == OMNIA_RESAMPLE_BOX && s.box_k == 2, "88.2k: BOX ×2");

    size_t got = omnia_resample_process(&s, a, N, out, CAP);
    CHECK(got == 2, "первая порция: 5 входов -> 2 полные пары");
    CHECK(out[0] == (100 + 102) / 2 && out[1] == (200 + 201) / 2,
          "BOX: среднее первой пары");
    CHECK(out[2] == (104 + 106) / 2 && out[3] == (202 + 203) / 2,
          "BOX: среднее второй пары");

    got += omnia_resample_process(&s, b, M, out + got * 2, CAP - got);
    /* Незакрытая пара (a[4]) закрывается первым семплом второй порции,
     * последний b[3] остаётся хвостом в состоянии (пара не закрыта). */
    CHECK(got == 4, "вторая порция: хвост + 1 пара = 2 -> всего 4");
    CHECK(out[4] == (108 + 300) / 2 && out[5] == (204 + 400) / 2,
          "BOX: пара через границу порций");
    CHECK(out[6] == (302 + 304) / 2 && out[7] == (401 + 402) / 2,
          "BOX: далее обычные пары");
}

int main(void)
{
    test_target_table();
    test_passthrough();
    test_linear_x2_split();
    test_linear_x4_split();
    test_linear_x15_split();
    test_box_downsample_split();
    if (failures) {
        fprintf(stderr, "test_resample: %d провалов\n", failures);
        return 1;
    }
    printf("test_resample: OK\n");
    return 0;
}
