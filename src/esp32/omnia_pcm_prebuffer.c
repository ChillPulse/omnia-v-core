#include "omnia_pcm_prebuffer.h"

static bool valid_rate(uint32_t sample_rate_hz)
{
    return sample_rate_hz == 44100U || sample_rate_hz == 48000U;
}

void omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz)
{
    if (!gate) return;
    gate->sample_rate_hz = valid_rate(sample_rate_hz) ? sample_rate_hz : 48000U;
    gate->target_ms = OMNIA_PCM_PREBUFFER_MIN_MS;
    gate->stable_frames = 0U;
    gate->underruns = 0U;
    gate->buffering = true;
}

void omnia_pcm_prebuffer_set_rate(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz)
{
    if (!gate || !valid_rate(sample_rate_hz)) return;
    gate->sample_rate_hz = sample_rate_hz;
    gate->stable_frames = 0U;
}

void omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return;
    gate->target_ms = OMNIA_PCM_PREBUFFER_MIN_MS;
    gate->stable_frames = 0U;
    gate->buffering = true;
}

size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate)
{
    if (!gate || !valid_rate(gate->sample_rate_hz)) return 0U;
    return ((size_t)gate->sample_rate_hz * (size_t)gate->target_ms) / 1000U;
}

bool omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames)
{
    if (!gate) return false;
    if (!gate->buffering) return true;
    if (available_frames >= omnia_pcm_prebuffer_target_frames(gate)) {
        gate->buffering = false;
        gate->stable_frames = 0U;
        return true;
    }
    /* Хотфикс стабилизации: из ДЛИННОГО rebuffering (после голодания,
     * target > MIN_MS) выходим, как только в кольце есть готовые фреймы
     * (≥ KEEP_FRAMES ≈ 23 мс), — не дожидаясь полной 2750-мс подушки.
     * 64-мс задержка шины MSPI больше не превращается в 2.75-секундный
     * провал «буферизация…», хотя звук в кольце есть. Стартовый порог
     * 600 мс (target == MIN_MS) этим ранним выходом НЕ затрагивается. */
    if (gate->target_ms > OMNIA_PCM_PREBUFFER_MIN_MS &&
        available_frames >= OMNIA_PCM_PREBUFFER_KEEP_FRAMES) {
        gate->buffering = false;
        gate->stable_frames = 0U;
        return true;
    }
    return false;
}

void omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate)
{
    if (!gate || gate->buffering) return;
    gate->buffering = true;
    gate->stable_frames = 0U;
    ++gate->underruns;
    /* After one starvation event, prefer a full cushion over repeated short
     * play/rebuffer cycles on bursty long-distance streams. Stable playback
     * decays this target toward the 2.5 s recovery floor, never quick-start. */
    gate->target_ms = OMNIA_PCM_PREBUFFER_MAX_MS;
}

void omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames)
{
    if (!gate || gate->buffering || gate->target_ms <= OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS ||
        !valid_rate(gate->sample_rate_hz)) {
        return;
    }
    gate->stable_frames += frames;
    const uint64_t decay_frames =
        ((uint64_t)gate->sample_rate_hz * OMNIA_PCM_PREBUFFER_STABLE_MS) / 1000U;
    if (gate->stable_frames >= decay_frames) {
        gate->stable_frames -= decay_frames;
        if (gate->target_ms > OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS + OMNIA_PCM_PREBUFFER_STEP_MS) {
            gate->target_ms = (uint16_t)(gate->target_ms - OMNIA_PCM_PREBUFFER_STEP_MS);
        } else {
            gate->target_ms = OMNIA_PCM_PREBUFFER_RECOVERY_MIN_MS;
            gate->stable_frames = 0U;
        }
    }
}
