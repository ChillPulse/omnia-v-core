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
 * ~7.43 с @ 44.1 кГц), поэтому 2.5 с оставляют > 4 с свободного запаса. */
#define OMNIA_PCM_PREBUFFER_MIN_MS          600U
/* Первоначальный старт (!start_completed) всегда открывает звук по безопасному
 * минимуму 600 мс — даже для тяжёлых 24-bit / 192 kHz TLS-потоков в пределах
 * 10-секундного стартового капа; выбранный пользователем пресет (1500/2500 мс)
 * накапливается в фоне уже после старта и применяется при восстановлении
 * после underrun. */
#define OMNIA_PCM_PREBUFFER_START_MS        OMNIA_PCM_PREBUFFER_MIN_MS
#define OMNIA_PCM_PREBUFFER_FAST_MS         600U
#define OMNIA_PCM_PREBUFFER_BALANCED_MS     1500U
#define OMNIA_PCM_PREBUFFER_DEFAULT_MS      1500U
#define OMNIA_PCM_PREBUFFER_STRONG_MS       2500U
#define OMNIA_PCM_PREBUFFER_MAX_MS          2500U
/* После реального опустошения (avail == 0) порог мягко растёт шагом +50 мс
 * в пределах +100 мс от выбранной базы (но не выше MAX_MS) — без резких
 * скачков и без «пулемётного» раннего старта по 1024 кадрам (~23 мс). */
#define OMNIA_PCM_PREBUFFER_ADAPT_SPAN_MS   100U
#define OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS 600U
#define OMNIA_PCM_PREBUFFER_STEP_MS         50U
#define OMNIA_PCM_PREBUFFER_STABLE_MS       60000U

typedef struct {
    uint32_t sample_rate_hz;
    uint32_t base_ms;       /* выбранный пользователем пресет (600/1500/2500) */
    uint32_t target_ms;     /* текущий порог (600 мс на старте, далее base_ms + адаптация) */
    uint32_t stable_frames;
    uint32_t underruns;
    bool     buffering;
    bool     initial_start; /* true до первого открытия звука после init/reset */
} omnia_pcm_prebuffer_t;

/* Зажимает произвольное значение в допустимый диапазон [MIN_MS, MAX_MS]. */
uint32_t omnia_pcm_prebuffer_clamp_ms(uint32_t ms);
/* Проверяет, что значение совпадает с одним из трёх UI-пресетов. */
bool     omnia_pcm_prebuffer_valid_preset_ms(uint32_t ms);

void   omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
void   omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate);
void   omnia_pcm_prebuffer_set_rate(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
/* Меняет базовый порог (при старте и восстановлении). Если эфир уже играет,
 * гейт не закрывается (без щелчка) — новый порог вступит на следующем reset
 * или опустошении; в состоянии buffering порог обновляется сразу. */
void   omnia_pcm_prebuffer_set_base_ms(omnia_pcm_prebuffer_t *gate, uint32_t base_ms);
size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate);
bool   omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames);
void   omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate);
void   omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_PCM_PREBUFFER_H */
