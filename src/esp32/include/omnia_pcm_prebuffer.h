/* Adaptive start/rebuffer gate for the PCM ring. No ESP-IDF dependencies. */
#ifndef OMNIA_PCM_PREBUFFER_H
#define OMNIA_PCM_PREBUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_PCM_PREBUFFER_MIN_MS       600U
/* Dual slope: quick start for a new stream, deeper recovery after starvation. */
#define OMNIA_PCM_PREBUFFER_MAX_MS       2750U
#define OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS 2500U
#define OMNIA_PCM_PREBUFFER_STEP_MS      250U
#define OMNIA_PCM_PREBUFFER_STABLE_MS   60000U
/* Хотфикс стабилизации: «готовые фреймы» в PSRAM-кольце. Пока здесь ≥1024
 * стереофреймов (~23 мс при 44,1 кГц), короткое чтение фидера — микро-задержка
 * шины MSPI, а НЕ голодание: длинный rebuffering (2750 мс тишины) не включается
 * и не продлевается. Реальное опустошение кольца (< 1024 фреймов) остаётся
 * единственным поводом для полной 2750-мс перебуферизации. Стартовый порог
 * 600 мс (MIN_MS) этим правилом не затрагивается. */
#define OMNIA_PCM_PREBUFFER_KEEP_FRAMES 1024U

typedef struct {
    uint32_t sample_rate_hz;
    uint16_t target_ms;
    uint64_t stable_frames;
    uint32_t underruns;
    bool buffering;
} omnia_pcm_prebuffer_t;

void omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
void omnia_pcm_prebuffer_set_rate(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz);
void omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate);
size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate);

/* Returns false until the current adaptive threshold is in the ring. */
bool omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames);
/* A short I2S feeder read pauses output and raises the next start threshold. */
void omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate);
/* Long uninterrupted playback gradually lowers an elevated threshold. */
void omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_PCM_PREBUFFER_H */
