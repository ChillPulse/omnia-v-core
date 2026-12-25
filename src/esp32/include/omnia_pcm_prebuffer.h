#ifndef OMNIA_PCM_PREBUFFER_H
#define OMNIA_PCM_PREBUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Настраиваемая глубина стартового и восстановительного PCM-буфера
 * (сохраняется в NVS omnia_cfg/radio_buf_ms и задаётся из Web-UI):
 *  - Быстрый (0.6 с): мгновенный отклик на стабильных MP3/AAC-потоках;
 *  - Сбалансированный (1.5 с, по умолчанию): запас под TLS-окна и FLAC;
 *  - Усиленный (2.5 с): тяжёлый FLAC 48/96 кГц (~1400 kbps) и дальние серверы.
 * Вместимость PCM-кольца: 2.5 МиБ (327 680 стерео-кадров = ~6.83 с @ 48 кГц /
 * ~7.43 с @ 44.1 кГц): пресет 2.5 с оставляет > 4 с свободного запаса,
 * авто-цель тяжёлого FLAC 4.0 с — ~2.8 с @ 48 кГц. */
#define OMNIA_PCM_PREBUFFER_MIN_MS          600U
/* Режим «Авто (по потоку, по умолчанию)» из Web-UI (NVS radio_buf_ms == 0):
 * радио применяет глубину по кодеку/битрейту первого кадра потока —
 * ≤192 kbps → 800 мс, 256–320 kbps → 1500 мс (BALANCED), Lossless FLAC
 * >700 kbps → 4000 мс; прочие значения → 1500 мс.
 * 4000 мс для FLAC: Ogg-FLAC 48/24 (SECTOR Progressive) и дальние потоки
 * 192/24 регулярно ловят TCP EOF, а Auto-Heal занимает 0.9–3.0 с — подушка
 * обязана пережить переподключение целиком (2400 мс не хватало).
 * Дальний Hi-Res (Чили/Тасмания, пакет «стабилизация живого эфира»):
 * стартовый кап считается от активной цели (omnia_start_timeout_us:
 * 4000 мс → 20 с), поэтому ПЕРВИЧНЫЙ
 * набор FLAC >700 kbps открывается сразу на полной цели AUTO_FLAC_MS
 * (4000 мс); AUTO_FLAC_START_MS (1400 мс) сохранён для обратной
 * совместимости пресетов, авто-режим его больше не применяет. */
#define OMNIA_PCM_PREBUFFER_AUTO_MS              0U
#define OMNIA_PCM_PREBUFFER_AUTO_LOW_MS          800U
#define OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS         4000U
#define OMNIA_PCM_PREBUFFER_AUTO_FLAC_START_MS   1400U
/* Первый старт и каждый reset открывают звук сразу по выбранному
 * пользователем пресету (600/1500/2500 мс): принудительное занижение
 * стартового порога до 600 мс (старый «быстрый старт» с флагом
 * первичного открытия) убрано — быстрый FLAC-декодер и расширенное
 * TCP-окно (sdkconfig LWIP_TCP_WND_DEFAULT=32768, LWIP_WND_SCALE off, RCV_SCALE=0)
 * набирают 1500/2500 мс за доли секунды, без стартового провала u=1 через 1.5 с после запуска. */
#define OMNIA_PCM_PREBUFFER_FAST_MS         600U
#define OMNIA_PCM_PREBUFFER_BALANCED_MS     1500U
#define OMNIA_PCM_PREBUFFER_DEFAULT_MS      1500U
#define OMNIA_PCM_PREBUFFER_STRONG_MS       2500U
#define OMNIA_PCM_PREBUFFER_MAX_MS          2500U
/* Потолок самого гейта: MAX_MS ограничивает РУЧНОЙ выбор (NVS/Web-UI), а
 * авто-режим поднимает порог выше него — до цели тяжёлого FLAC. */
#define OMNIA_PCM_PREBUFFER_GATE_MAX_MS     OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS
/* После реального опустошения (avail == 0) порог мягко растёт шагом +50 мс
 * в пределах +100 мс от выбранной базы (но не выше MAX_MS; база авто-FLAC
 * уже на потолке гейта и не растёт) — без резких
 * скачков и без «пулемётного» раннего старта по 1024 кадрам (~23 мс). */
#define OMNIA_PCM_PREBUFFER_ADAPT_SPAN_MS   100U
#define OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS 600U
#define OMNIA_PCM_PREBUFFER_STEP_MS         50U
#define OMNIA_PCM_PREBUFFER_STABLE_MS       60000U

typedef struct {
    uint32_t sample_rate_hz;
    uint32_t base_ms;       /* пресет (600/1500/2500) либо авто (800/1500/4000) */
    uint32_t target_ms;     /* текущий порог (== base_ms на старте, далее base_ms + адаптация) */
    /* Подсказка авто-режима для Lossless FLAC >700 kbps (0 = выключена):
     * ПЕРВЫЙ underrun потока сразу поднимает target_ms до полной цели
     * OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS (4000 мс) вместо мелкого шага
     * +50 мс; пока подсказка активна, порог не опускается ниже неё. */
    uint32_t flac_target_ms;
    uint32_t stable_frames;
    uint32_t underruns;
    bool     buffering;
    bool     eof_pending; /* естественный конец конечного трека: доиграть хвост без underrun */
} omnia_pcm_prebuffer_t;

/* Ручной пресет: зажимает значение в диапазон [MIN_MS, MAX_MS]. */
uint32_t omnia_pcm_prebuffer_clamp_ms(uint32_t ms);
/* Порог гейта (в т.ч. авто-режим): диапазон [MIN_MS, GATE_MAX_MS]. */
uint32_t omnia_pcm_prebuffer_clamp_gate_ms(uint32_t ms);
/* Проверяет, что значение совпадает с одним из трёх UI-пресетов. */
bool     omnia_pcm_prebuffer_valid_preset_ms(uint32_t ms);

void   omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
void   omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate);
void   omnia_pcm_prebuffer_set_rate(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
/* Меняет базовый порог (при старте и восстановлении). Если эфир уже играет,
 * гейт не закрывается (без щелчка) — новый порог вступит на следующем reset
 * или опустошении; в состоянии buffering порог обновляется сразу. */
void   omnia_pcm_prebuffer_set_base_ms(omnia_pcm_prebuffer_t *gate, uint32_t base_ms);
/* Подсказка Lossless-потока (0 = выключить): первый underrun сразу
 * поднимает target_ms до ms (4000 мс для FLAC >700 kbps в авто-режиме). */
void   omnia_pcm_prebuffer_set_flac_target_ms(omnia_pcm_prebuffer_t *gate, uint32_t ms);
size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate);
bool   omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames);
void   omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate);
void   omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames);
/* Естественный конец конечного трека: открывает короткий хвост и не считает
 * опустошение хвоста underrun'ом (снимается reset() или release_eof()). */
void   omnia_pcm_prebuffer_mark_eof(omnia_pcm_prebuffer_t *gate);
void   omnia_pcm_prebuffer_release_eof(omnia_pcm_prebuffer_t *gate);
bool   omnia_pcm_prebuffer_is_eof_pending(const omnia_pcm_prebuffer_t *gate);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_PCM_PREBUFFER_H */
