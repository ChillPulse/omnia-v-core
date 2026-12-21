/*
 * omnia_fade.h — плавный S-кривой микро-фейд 45 мс для PCM в I2S-гейте.
 *
 * Зачем (стенд с УНЧ TPA3221 без аппаратной линии MUTE): при остановке
 * старой станции и открытии звука новой слышны два поп-щелчка («пык-пык»)
 * — скачок амплитуды на полной громкости в обе стороны. Фейд гасит оба:
 *   - Fade-In  (0 -> 1.0) каждый раз при открытии гейта
 *     (omnia_pcm_prebuffer переходит из буферизации в воспроизведение)
 *     и после очистки PCM-кольца;
 *   - Fade-Out (1.0 -> 0) перед закрытием гейта / остановкой / сменой
 *     станции: переход в тишину и выход из неё без скачка амплитуды.
 *
 * Форма — S-кривая (cosine ease-in-out): gain = S(t) = 0.5 * (1 - cos(π·t)),
 * прогресс t хранится в самом состоянии (0..1). Кривая даёт нулевые
 * скорости на концах: начало и финиш фейда бесшовны даже на цифрах
 * с ограничением разрядности (анти-поп «пык-пык» на TPA3221). cos()
 * вызывается только во время активного фейда (~45 мс); при t == 1
 * умножений нет вообще.
 *
 * Длительность 45 мс = 1984 сэмпла @ 44,1 кГц и 2160 @ 48 кГц (≈ 8 блоков
 * I2S-фидера по 256 стереофреймов). Порядок при Stop/Pause/смене станции/
 * смене Fs: Fade-Out 45 мс на текущем звуке (~55 мс с выводом хвоста в
 * I2S DMA), затем очистка буфера / 40-мс пауза тишины (I2S_FS_SETTLE_MS,
 * перестройка PLL PCM5102A), и только потом Fade-In 45 мс.
 * Математика чистая (только заголовок, без IDF) — покрыта хост-тестом
 * tests/test_fade.c; в железе состояние живёт в audio_i2s_slave.c
 * (один экземпляр на фидер Core 1).
 *
 * Непрерывность амплитуды: fade-out стартует с последнего РЕАЛЬНО
 * выведенного сэмпла (raw_last × текущий gain) — первый сэмпл тишины
 * совпадает с последним сэмплом звука, поэтому разрыва (клика) нет.
 */
#ifndef OMNIA_FADE_H
#define OMNIA_FADE_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Длительность фейда: 45 мс ≈ 1984 сэмпла @ 44,1 кГц / 2160 @ 48 кГц. */
#define OMNIA_FADE_MS 45U

#ifndef OMNIA_FADE_PI
#define OMNIA_FADE_PI 3.14159265358979323846
#endif

typedef struct {
    double  t;          /* прогресс S-кривой [0..1] (0 — тишина, 1 — полный) */
    double  gain;       /* текущее усиление = S(t), кэш для быстрых проверок */
    double  step;       /* прирост t на 1 сэмпл: 1/(fs · MS/1000) */
    int32_t raw_last[2]; /* последние РЕАЛЬНЫЕ (до усиления) сэмплы L/R */
    bool    playing;     /* после последнего реального кадра шёл звук */
} omnia_fade_t;

/* S-кривая: 0.5 · (1 − cos(π·t)) — нулевые скорости на концах интервала. */
static inline double omnia_fade_s_curve(double t)
{
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return 0.5 * (1.0 - cos(OMNIA_FADE_PI * t));
}

/* Пересчёт шага под частоту (44100/48000). Вызывается при смене Fs. */
static inline void omnia_fade_set_rate(omnia_fade_t *f, uint32_t fs_hz)
{
    if (!f) return;
    const double fade_frames =
        (double)fs_hz * (double)OMNIA_FADE_MS / 1000.0;
    f->step = (fade_frames > 0.0) ? (1.0 / fade_frames) : 1.0;
}

/* Начальное состояние: тишина, t = gain = 0 — первый кадр войдёт с fade-in. */
static inline void omnia_fade_init(omnia_fade_t *f, uint32_t fs_hz)
{
    if (!f) return;
    f->t = 0.0;
    f->gain = 0.0;
    f->raw_last[0] = 0;
    f->raw_last[1] = 0;
    f->playing = false;
    omnia_fade_set_rate(f, fs_hz);
}

/* Гейт открылся (буферизация -> воспроизведение): fade-in строго с нуля. */
static inline void omnia_fade_gate_open(omnia_fade_t *f)
{
    if (!f) return;
    f->t = 0.0;
    f->gain = 0.0;
}

/* Реальный аудио-кадр: S-кривой fade-in 0 -> 1.0 и запоминание последнего
 * реального сэмпла для непрерывного fade-out. Прогресс фиксируется ровно
 * в 1.0 при достижении единицы (снап по эпсилону — без «почти единицы»
 * от округления суммы шагов). При t == 1.0 — без умножений и cos(). */
static inline void omnia_fade_audio(omnia_fade_t *f, int32_t *lr, size_t frames)
{
    if (!f || !lr || frames == 0U) return;
    const size_t last = (frames - 1U) * 2U;
    const int32_t raw0 = lr[last];       /* сырой (до усиления) сэмпл ... */
    const int32_t raw1 = lr[last + 1U];  /* ... последней пары кадра */
    if (f->t < 1.0) {
        for (size_t i = 0; i < frames; ++i) {
            f->t += f->step;
            if (f->t >= 1.0 - 1e-9) f->t = 1.0;
            f->gain = omnia_fade_s_curve(f->t);
            lr[i * 2U]      = (int32_t)((double)lr[i * 2U] * f->gain);
            lr[i * 2U + 1U] = (int32_t)((double)lr[i * 2U + 1U] * f->gain);
        }
    }
    f->raw_last[0] = raw0;
    f->raw_last[1] = raw1;
    f->playing = true;
}

/* Тишина при закрытом гейте (underrun / стоп / смена станции / пауза Fs):
 * fade-out из последнего реального сэмпла до нуля, затем чистые нули.
 * Спад применяется ДО записи сэмпла (кроме первого): gain на выходе из
 * функции всегда равен последнему выведенному — первый сэмпл следующего
 * блока совпадает с последним этого (непрерывно между блоками).
 * Если звук и так не шёл (gain == 0) — просто нули, без математики. */
static inline void omnia_fade_silence(omnia_fade_t *f, int32_t *lr, size_t frames)
{
    if (!lr || frames == 0U) return;
    if (!f || !f->playing || f->gain <= 0.0) {
        for (size_t i = 0; i < frames * 2U; ++i) lr[i] = 0;
        if (f) {
            f->t = 0.0;
            f->gain = 0.0;
            f->playing = false;
        }
        return;
    }
    size_t i = 0U;
    for (; i < frames; ++i) {
        if (i > 0U) {
            f->t -= f->step;
            if (f->t <= 0.0) {
                f->t = 0.0;
                break;
            }
            f->gain = omnia_fade_s_curve(f->t);
        }
        /* Первый сэмпл = raw_last × gain: совпадает с последним
         * выведенным сэмплом звука — без скачка амплитуды. */
        lr[i * 2U]      = (int32_t)((double)f->raw_last[0] * f->gain);
        lr[i * 2U + 1U] = (int32_t)((double)f->raw_last[1] * f->gain);
    }
    if (f->t <= 0.0) {
        f->t = 0.0;
        f->gain = 0.0;
        f->playing = false;
    }
    for (; i < frames; ++i) {
        lr[i * 2U] = 0;
        lr[i * 2U + 1U] = 0;
    }
}

/* Хвост уже собранного аудио-блока при остановке/смене станции/Fs:
 * амплитуда спадает по S-кривой (первая пара — без спада, дальше спад до
 * нуля), остаток буфера зануляется. Вместо выброса блока на полной
 * амплитуде (поп-щелчок); gain на выходе == последнему выведенному,
 * так что fade-out продолжит тишину без разрыва. */
static inline void omnia_fade_scale_out(omnia_fade_t *f, int32_t *lr, size_t frames)
{
    if (!f || !lr || frames == 0U) return;
    const size_t last = (frames - 1U) * 2U;
    const int32_t raw0 = lr[last];
    const int32_t raw1 = lr[last + 1U];
    size_t i = 0U;
    for (; i < frames; ++i) {
        if (i > 0U) {
            f->t -= f->step;
            if (f->t <= 0.0) {
                f->t = 0.0;
                break;
            }
            f->gain = omnia_fade_s_curve(f->t);
        }
        lr[i * 2U]      = (int32_t)((double)lr[i * 2U] * f->gain);
        lr[i * 2U + 1U] = (int32_t)((double)lr[i * 2U + 1U] * f->gain);
    }
    if (f->t <= 0.0) {
        f->t = 0.0;
        f->gain = 0.0;
        f->playing = false;
        for (; i < frames; ++i) {
            lr[i * 2U] = 0;
            lr[i * 2U + 1U] = 0;
        }
    } else {
        /* Фейд не закончился за один блок — хвост продолжит тишина. */
        f->raw_last[0] = raw0;
        f->raw_last[1] = raw1;
        f->playing = true;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_FADE_H */
