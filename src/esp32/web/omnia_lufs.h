/* EBU R128 (BS.1770) K-weighted metering + медиана LUFS-trim.
 *
 * Зачем: «Авто-уровень громкости (LUFS)» — станции играют на разной
 * громкости, декодер меряет K-weighted RMS тремя окнами по 1.5 с и
 * считает медианную поправку lufs_trim_half_db (шаг 0.5 дБ, ±12 дБ).
 * Итог на AT32: clamp(user_vol_db + trim, -96, 0) — см.
 * omnia_lufs_replaygain_db() (ползунок пользователя не двигается).
 *
 * Модуль header-only и без ESP-зависимостей: в прошивке использует его
 * omnia_radio.c (карман состояния — в EXT_RAM_BSS_ATTR), на хосте —
 * tests/test_lufs_trim.c. Целевой уровень: -18.0 LUFS.
 */
#ifndef OMNIA_LUFS_H
#define OMNIA_LUFS_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Целевая громкость (EBU R128 practice: R128 = -23 LUFS, здесь -18). */
#define OMNIA_LUFS_TARGET_DB      (-18.0f)
/* Длина одного замера. */
#define OMNIA_LUFS_WINDOW_SEC     1.5f
/* Поправка: int8 = половины дБ, [-24..+24] = [-12.0..+12.0] дБ. */
#define OMNIA_LUFS_TRIM_MIN_HALF  (-24)
#define OMNIA_LUFS_TRIM_MAX_HALF  (24)
/* Окно тишины/обрезки не калибруется (мёртвый поток не должен
 * выставлять максимальную положительную поправку). */
#define OMNIA_LUFS_SILENCE_FLOOR  (-70.0f)

#ifndef OMNIA_LUFS_PI
#define OMNIA_LUFS_PI 3.14159265358979323846f
#endif

/* BS.1770 K-weighting: stage 1 — high-shelf (+4 дБ), stage 2 — RLB
 * high-pass (~38 Гц); коэффициенты пересчитываются под частоту потока. */
typedef struct {
    uint32_t window_frames;   /* целевая длина окна в кадрах */
    uint32_t fed_frames;      /* кадров накоплено в текущем окне */
    uint8_t  channels;        /* каналов последней подачи (1..2): BS.1770
                               * делит сумму квадратов на кадры × каналы */
    double   sumsq;           /* Σ y² после K-взвешивания (все каналы) */
    float    shelf_b[3], shelf_a[3];  /* a[0] == 1 */
    float    hp_b[3], hp_a[3];
    float    shelf_z1[2], shelf_z2[2];
    float    hp_z1[2], hp_z2[2];
    float    fs;              /* частота, для которой спроектированы фильтры */
} omnia_lufs_meter_t;

/* Проектирование биквадов под частоту потока (вызывать при смене Fs). */
static inline void omnia_lufs_meter_design(omnia_lufs_meter_t *m, float fs)
{
    if (!m || !(fs > 0.0f)) return;
    m->fs = fs;
    m->window_frames = (uint32_t)(fs * OMNIA_LUFS_WINDOW_SEC + 0.5f);
    m->fed_frames = 0U;
    m->channels = 0U; /* заполнится первой подачей (feed) */
    m->sumsq = 0.0;
    m->shelf_z1[0] = m->shelf_z1[1] = 0.0f;
    m->shelf_z2[0] = m->shelf_z2[1] = 0.0f;
    m->hp_z1[0] = m->hp_z1[1] = 0.0f;
    m->hp_z2[0] = m->hp_z2[1] = 0.0f;

    /* Stage 1: high-shelf f0=1681.974450955533 Гц, G=+3.99984385397 дБ,
     * Q=0.7071752369554196 (нормализованные коэффициенты BS.1770). */
    const float k1 = tanf(OMNIA_LUFS_PI * 1681.974450955533f / fs);
    const float vh = powf(10.0f, 3.99984385397f / 20.0f);
    const float vb = powf(10.0f, (3.99984385397f * 0.4996667741545416f) / 20.0f);
    const float q1 = 0.7071752369554196f;
    const float a0 = 1.0f + k1 / q1 + k1 * k1;
    m->shelf_b[0] = (vh + vb * k1 / q1 + k1 * k1) / a0;
    m->shelf_b[1] = 2.0f * (k1 * k1 - vh) / a0;
    m->shelf_b[2] = (vh - vb * k1 / q1 + k1 * k1) / a0;
    m->shelf_a[0] = 1.0f;
    m->shelf_a[1] = 2.0f * (k1 * k1 - 1.0f) / a0;
    m->shelf_a[2] = (1.0f - k1 / q1 + k1 * k1) / a0;

    /* Stage 2: RLB high-pass f0=38.13547087602444 Гц, Q=0.5003270373238773. */
    const float k2 = tanf(OMNIA_LUFS_PI * 38.13547087602444f / fs);
    const float q2 = 0.5003270373238773f;
    const float b0 = 1.0f + k2 / q2 + k2 * k2;
    m->hp_b[0] = 1.0f;
    m->hp_b[1] = -2.0f;
    m->hp_b[2] = 1.0f;
    m->hp_a[0] = 1.0f;
    m->hp_a[1] = 2.0f * (k2 * k2 - 1.0f) / b0;
    m->hp_a[2] = (1.0f - k2 / q2 + k2 * k2) / b0;
    /* hp_b тоже через a0 high-pass: b0/b1/b2 единичны уже после нормировки
     * (b0=1/a0_norm — ниже), поэтому нормируем здесь. */
    m->hp_b[0] /= b0;
    m->hp_b[1] /= b0;
    m->hp_b[2] /= b0;
}

/* Сброс текущего окна (та же частота — фильтры не перепроектируются). */
static inline void omnia_lufs_meter_restart_window(omnia_lufs_meter_t *m)
{
    if (!m) return;
    m->fed_frames = 0U;
    m->sumsq = 0.0;
    m->shelf_z1[0] = m->shelf_z1[1] = 0.0f;
    m->shelf_z2[0] = m->shelf_z2[1] = 0.0f;
    m->hp_z1[0] = m->hp_z1[1] = 0.0f;
    m->hp_z2[0] = m->hp_z2[1] = 0.0f;
}

/* Полная перепроектировка: смена частоты потока обнуляет прогресс окна. */
static inline void omnia_lufs_meter_reset(omnia_lufs_meter_t *m, float fs)
{
    omnia_lufs_meter_design(m, fs);
}

/* Подача PCM: int32 interleaved (L,R,...), channels ∈ {1,2}.
 * Окно копит ровно window_frames кадров; дальше — см. meter_window_done. */
static inline void omnia_lufs_meter_feed(omnia_lufs_meter_t *m,
                                         const int32_t *pcm, size_t frames,
                                         unsigned channels)
{
    if (!m || !pcm || frames == 0U || channels == 0U || channels > 2U) return;
    m->channels = (uint8_t)channels; /* запоминаем для mean_sq BS.1770 */
    const float scale = 1.0f / 2147483648.0f;
    for (size_t i = 0U; i < frames; ++i) {
        for (unsigned ch = 0U; ch < channels; ++ch) {
            const float x = (float)pcm[i * channels + ch] * scale;
            /* High-shelf (TDF2). */
            float y = m->shelf_b[0] * x + m->shelf_z1[ch];
            m->shelf_z1[ch] = m->shelf_b[1] * x - m->shelf_a[1] * y + m->shelf_z2[ch];
            m->shelf_z2[ch] = m->shelf_b[2] * x - m->shelf_a[2] * y;
            /* RLB high-pass. */
            const float z = m->hp_b[0] * y + m->hp_z1[ch];
            m->hp_z1[ch] = m->hp_b[1] * y - m->hp_a[1] * z + m->hp_z2[ch];
            m->hp_z2[ch] = m->hp_b[2] * y - m->hp_a[2] * z;
            m->sumsq += (double)z * (double)z;
        }
        ++m->fed_frames;
        if (m->fed_frames >= m->window_frames) return; /* окно собрано */
    }
}

static inline bool omnia_lufs_meter_window_done(const omnia_lufs_meter_t *m)
{
    return m && m->window_frames > 0U && m->fed_frames >= m->window_frames;
}

/* LUFS текущего окна; тишина/ноль → меньше silence-floor (не валидно). */
static inline float omnia_lufs_meter_lufs(const omnia_lufs_meter_t *m)
{
    if (!m || m->fed_frames == 0U || m->sumsq <= 0.0) return -200.0f;
    /* ITU-R BS.1770: mean square считается на ОДИН канал — sumsq всех
     * каналов делится на (кадры × каналы). Деление только на fed_frames
     * для стерео завышало уровень ровно на 10·log10(2) = +3.01 дБ.
     * channels == 0 (метер не кормили) — защита от деления на ноль. */
    const double ch = m->channels ? (double)m->channels : 1.0;
    const double mean_sq = m->sumsq / ((double)m->fed_frames * ch);
    return -0.691f + 10.0f * (float)log10(mean_sq);
}

/* Медиана трёх измерений (порядок не важен). */
static inline float omnia_lufs_median3(float a, float b, float c)
{
    if (a > b) { const float t = a; a = b; b = t; }
    if (b > c) { const float t = b; b = c; c = t; }
    if (a > b) { const float t = a; a = b; b = t; }
    return b;
}

/* Поправка в половинах дБ: target - measured, квантование 0.5 дБ,
 * clamp ±12 дБ. Окно тишины (ниже floor) → 0 (не калибруем). */
static inline int8_t omnia_lufs_trim_half_db(float target_db, float measured_db)
{
    if (!(measured_db > OMNIA_LUFS_SILENCE_FLOOR)) return 0;
    const float delta = target_db - measured_db;
    long half = lroundf(delta * 2.0f);
    if (half > OMNIA_LUFS_TRIM_MAX_HALF) half = OMNIA_LUFS_TRIM_MAX_HALF;
    if (half < OMNIA_LUFS_TRIM_MIN_HALF) half = OMNIA_LUFS_TRIM_MIN_HALF;
    return (int8_t)half;
}

static inline float omnia_lufs_trim_db(int8_t trim_half_db)
{
    return (float)trim_half_db * 0.5f;
}

/* ReplayGain для SET_VOLUME AT32: итог clamp(user + trim, -96, 0).
 * AT32 считает total = clamp(target + rg, -96, +6) — поэтому при
 * user + trim > 0 ужимаем rg до -user (итог ровно 0 дБ). */
static inline float omnia_lufs_replaygain_db(float user_db, int8_t trim_half_db)
{
    float rg = omnia_lufs_trim_db(trim_half_db);
    if (user_db + rg > 0.0f) rg = -user_db;
    return rg;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_LUFS_H */
