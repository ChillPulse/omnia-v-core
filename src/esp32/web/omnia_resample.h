/*
 * omnia_resample.h — единый линейный ресамплер выходного PCM (Stage-2, §5.4).
 *
 * Задача: любой MP3/AAC/FLAC-поток должен играть на I2S-частотах
 * 44,1/48 кГц (AT32 Direct): 22,05→44,1 (×2), 11,025→44,1 (×4),
 * 24→48 (×2), 16/32→48 — линейная интерполяция; целочисленное
 * понижение (88,2/176,4→44,1; 96/192→48) — бокс-усреднение N семплов;
 * совпадение частот — zero-cost memcpy.
 *
 * Чистый C, без ESP-IDF: покрывается host-тестом test_resample.c.
 * Одно состояние на поток (задача декодера) — без блокировок.
 */
#ifndef OMNIA_RESAMPLE_H
#define OMNIA_RESAMPLE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Целевая частота выхода I2S для входной частоты декодера.
 * 0 — вход неизвестен/недопустим (вызывающий обязан остановить поток). */
static inline uint32_t omnia_resample_target(uint32_t in_hz)
{
    switch (in_hz) {
    case 8000:    return 48000U;
    case 11025:   return 44100U;
    case 12000:   return 48000U;
    case 16000:   return 48000U;
    case 22050:   return 44100U;
    case 24000:   return 48000U;
    case 32000:   return 48000U;
    case 44100:   return 44100U;
    case 48000:   return 48000U;
    case 88200:   return 44100U;
    case 96000:   return 48000U;
    case 176400:  return 44100U;
    case 192000:  return 48000U;
    default: break;
    }
    if (in_hz == 0U) return 0U;
    /* Модуль-эвристика для «нестандартных», но кратных частот. */
    if ((in_hz % 44100U) == 0U) return 44100U;
    if ((in_hz % 48000U) == 0U) return 48000U;
    /* Ближайшая базовая частота (порог — середина 44,1/48). */
    return (in_hz <= 46050U) ? 44100U : 48000U;
}

typedef enum {
    OMNIA_RESAMPLE_PASS = 0,      /* in == out: memcpy */
    OMNIA_RESAMPLE_LINEAR = 1,    /* дробный шаг: линейная интерполяция */
    OMNIA_RESAMPLE_BOX = 2        /* целочисленное понижение: среднее по N */
} omnia_resample_mode_t;

typedef struct {
    omnia_resample_mode_t mode;
    uint32_t step_num;    /* шаг выхода = step_num/step_den входных семплов */
    uint32_t step_den;
    /* Позиция следующего выходного семпла в координатах текущего буфера:
     * индекс -1 = prev (последний входной кадр прошлой порции),
     * индекс k >= 0 = in[k].  После посева p >= -1 всегда. */
    int64_t  pos;
    int32_t  prev_l;
    int32_t  prev_r;
    int      has_prev;
    uint32_t box_k;       /* размер усредняющей группы (BOX) */
    uint32_t box_left;
    int64_t  box_sum_l;
    int64_t  box_sum_r;
} omnia_resample_t;

static inline uint32_t omnia_resample_gcd_u32(uint32_t a, uint32_t b)
{
    while (b != 0U) {
        const uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static inline void omnia_resample_init(omnia_resample_t *s, uint32_t in_hz, uint32_t out_hz)
{
    memset(s, 0, sizeof(*s));
    if (in_hz == 0U || out_hz == 0U || in_hz == out_hz) {
        s->mode = OMNIA_RESAMPLE_PASS;
        return;
    }
    const uint32_t g = omnia_resample_gcd_u32(in_hz, out_hz);
    const uint32_t num = in_hz / g;   /* in/out = num/den */
    const uint32_t den = out_hz / g;
    if (den == 1U && num >= 2U) {
        /* Целочисленное понижение: бокс-усреднение по num семплов. */
        s->mode = OMNIA_RESAMPLE_BOX;
        s->box_k = num;
        s->box_left = num;
        return;
    }
    s->mode = OMNIA_RESAMPLE_LINEAR;
    s->step_num = num;
    s->step_den = den;
    s->pos = 0;
    s->has_prev = 0;
}

/* floor-деление для произвольного знака (C деление сдвигает к нулю). */
static inline int64_t omnia_resample_floor_div(int64_t a, int64_t b)
{
    if (a >= 0) return a / b;
    return -(((-a) + b - 1) / b);
}

/* Ресэмплит stereo-interleaved int32 PCM.
 *
 * Контракт вызывающего: out_cap ДОСТАТОЧЕН для порции in_frames:
 *   out_cap >= ceil(in_frames * out_hz / in_hz) + 2.
 * (Контроллер радио режет вход так, что это всегда верно; при нарушении
 * последний выход может не поместиться — вход при этом считается
 * полностью израсходованным.)
 *
 * Возвращает число выходных стерео-фреймов. */
static inline size_t omnia_resample_process(omnia_resample_t *s,
                                            const int32_t *in, size_t in_frames,
                                            int32_t *out, size_t out_cap)
{
    if (in_frames == 0U) return 0U;

    if (s->mode == OMNIA_RESAMPLE_PASS) {
        const size_t n = (in_frames < out_cap) ? in_frames : out_cap;
        memcpy(out, in, n * 2U * sizeof(int32_t));
        return n;
    }

    if (s->mode == OMNIA_RESAMPLE_BOX) {
        size_t i = 0U;
        size_t o = 0U;
        const uint32_t ku = s->box_k;
        const int64_t k = (int64_t)ku;
        /* Для 96->48 (k=2), 192->48 (k=4), 384->48 (k=8) заменяем runtime
         * int64-деление (__divdi3 на Xtensa) побитово точным сдвигом. */
        const unsigned shift = (ku == 2U) ? 1U : (ku == 4U) ? 2U : (ku == 8U) ? 3U : 0U;
        const int64_t neg_bias = (shift != 0U) ? (k - 1) : 0;
        while (i < in_frames && o < out_cap) {
            s->box_sum_l += in[i * 2U];
            s->box_sum_r += in[i * 2U + 1U];
            ++i;
            if (--s->box_left == 0U) {
                if (shift != 0U) {
                    const int64_t sl = s->box_sum_l;
                    const int64_t sr = s->box_sum_r;
                    out[o * 2U] = (int32_t)((sl + (sl < 0 ? neg_bias : 0)) >> shift);
                    out[o * 2U + 1U] = (int32_t)((sr + (sr < 0 ? neg_bias : 0)) >> shift);
                } else {
                    out[o * 2U] = (int32_t)(s->box_sum_l / k);
                    out[o * 2U + 1U] = (int32_t)(s->box_sum_r / k);
                }
                ++o;
                s->box_sum_l = 0;
                s->box_sum_r = 0;
                s->box_left = s->box_k;
            }
        }
        return o;
    }

    /* LINEAR. Посев первого вызова: prev = in[0], p = 0 → первый выход
     * ровно in[0]; координаты — «k>=0 = in[k]» до первого переноса. */
    if (!s->has_prev) {
        s->prev_l = in[0];
        s->prev_r = in[1];
        s->has_prev = 1;
        s->pos = 0;
    }

    const int64_t n = (int64_t)in_frames;
    const int64_t sd = (int64_t)s->step_den;
    size_t o = 0U;
    while (o < out_cap) {
        const int64_t i0 = omnia_resample_floor_div(s->pos, sd);
        const int64_t frac = s->pos - i0 * sd;
        /* Нужен i1 = i0+1: на первом вызове (до переноса) хвост лежит
         * в prev — индекс -1 допустим после переноса. Граница: i1 <= n-1
         * либо i0 == -1 (тогда i1 == 0). */
        if (i0 < -1) break;              /* не должно случаться */
        if (i0 > n - 2 && !(i0 == -1)) break;
        if (i0 == -1 && n < 1) break;
        const int32_t x0 = (i0 < 0) ? s->prev_l : in[i0 * 2U];
        const int32_t y0 = (i0 < 0) ? s->prev_r : in[i0 * 2U + 1U];
        const int32_t x1 = in[(i0 + 1) * 2U];
        const int32_t y1 = in[(i0 + 1) * 2U + 1U];
        out[o * 2U] = x0 + (int32_t)(((int64_t)(x1 - x0) * frac) / sd);
        out[o * 2U + 1U] = y0 + (int32_t)(((int64_t)(y1 - y0) * frac) / sd);
        ++o;
        s->pos += (int64_t)s->step_num;
    }

    /* Перенос хвоста: позиция ушла за последний доступный i0 → сохраняем
     * in[n-1] как prev; координаты сдвигаются на n входных кадров
     * (pos хранится в единицах 1/step_den). После сдвига i0 == -1
     * означает «выпустить prev». */
    {
        const int64_t i0 = omnia_resample_floor_div(s->pos, sd);
        if (i0 >= n - 1 && n >= 1) {
            s->prev_l = in[(in_frames - 1U) * 2U];
            s->prev_r = in[(in_frames - 1U) * 2U + 1U];
            s->pos -= n * sd;
        }
    }
    return o;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RESAMPLE_H */
