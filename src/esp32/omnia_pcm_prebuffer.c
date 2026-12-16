#include "omnia_pcm_prebuffer.h"
#include <string.h>

static bool valid_rate(uint32_t hz)
{
    return hz == 44100U || hz == 48000U;
}

static size_t ms_to_frames(uint32_t hz, uint32_t ms)
{
    if (!valid_rate(hz)) return 0U;
    return (size_t)(((uint64_t)hz * (uint64_t)ms) / 1000U);
}

static uint32_t adapt_ceiling_ms(uint32_t base_ms)
{
    const uint32_t clamped = omnia_pcm_prebuffer_clamp_ms(base_ms);
    if (clamped >= OMNIA_PCM_PREBUFFER_MAX_MS - OMNIA_PCM_PREBUFFER_ADAPT_SPAN_MS) {
        return OMNIA_PCM_PREBUFFER_MAX_MS;
    }
    return clamped + OMNIA_PCM_PREBUFFER_ADAPT_SPAN_MS;
}

uint32_t omnia_pcm_prebuffer_clamp_ms(uint32_t ms)
{
    if (ms < OMNIA_PCM_PREBUFFER_MIN_MS) return OMNIA_PCM_PREBUFFER_MIN_MS;
    if (ms > OMNIA_PCM_PREBUFFER_MAX_MS) return OMNIA_PCM_PREBUFFER_MAX_MS;
    return ms;
}

bool omnia_pcm_prebuffer_valid_preset_ms(uint32_t ms)
{
    return ms == OMNIA_PCM_PREBUFFER_FAST_MS ||
           ms == OMNIA_PCM_PREBUFFER_BALANCED_MS ||
           ms == OMNIA_PCM_PREBUFFER_STRONG_MS;
}

void omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz)
{
    if (!gate) return;
    memset(gate, 0, sizeof(*gate));
    gate->sample_rate_hz = valid_rate(sample_rate_hz) ? sample_rate_hz : 48000U;
    gate->base_ms = OMNIA_PCM_PREBUFFER_DEFAULT_MS;
    gate->target_ms = OMNIA_PCM_PREBUFFER_START_MS;
    gate->buffering = true;
    gate->initial_start = true;
}

void omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return;
    gate->base_ms = omnia_pcm_prebuffer_clamp_ms(gate->base_ms);
    /* Быстрый старт: открываем звук по 600 мс; увеличенная база (1500/2500 мс)
     * добирается в фоне во время воспроизведения и держится после underrun. */
    gate->target_ms = OMNIA_PCM_PREBUFFER_START_MS;
    gate->stable_frames = 0U;
    gate->underruns = 0U;
    gate->buffering = true;
    gate->initial_start = true;
}

void omnia_pcm_prebuffer_set_rate(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz)
{
    if (!gate || !valid_rate(sample_rate_hz) || gate->sample_rate_hz == sample_rate_hz) return;
    gate->sample_rate_hz = sample_rate_hz;
    gate->stable_frames = 0U;
}

void omnia_pcm_prebuffer_set_base_ms(omnia_pcm_prebuffer_t *gate, uint32_t base_ms)
{
    if (!gate) return;
    gate->base_ms = omnia_pcm_prebuffer_clamp_ms(base_ms);
    if (gate->initial_start && gate->buffering) {
        /* Не тормозим первоначальный старт увеличенным пресетом. */
        gate->target_ms = OMNIA_PCM_PREBUFFER_START_MS;
    } else if (gate->buffering) {
        /* Восстановление после underrun: сразу применяем новый порог. */
        gate->target_ms = gate->base_ms;
    } else if (gate->target_ms > gate->base_ms) {
        /* Во время PLAYING гейт не закрываем; уменьшенный пресет опускает
         * порог сразу, а увеличенный вступит на следующем underrun. */
        gate->target_ms = gate->base_ms;
    }
    gate->stable_frames = 0U;
}

size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return 0U;
    return ms_to_frames(gate->sample_rate_hz,
                        omnia_pcm_prebuffer_clamp_ms(gate->target_ms));
}

bool omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames)
{
    if (!gate || !valid_rate(gate->sample_rate_hz)) return false;
    if (!gate->buffering) return true;
    const size_t target = omnia_pcm_prebuffer_target_frames(gate);
    if (available_frames < target) return false;
    gate->buffering = false;
    gate->initial_start = false;
    gate->stable_frames = 0U;
    return true;
}

void omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate)
{
    if (!gate || gate->buffering) return;
    gate->buffering = true;
    gate->initial_start = false;
    gate->stable_frames = 0U;
    ++gate->underruns;
    const uint32_t base = omnia_pcm_prebuffer_clamp_ms(gate->base_ms);
    const uint32_t ceil_ms = adapt_ceiling_ms(base);
    if (gate->target_ms < base) {
        gate->target_ms = base;
    } else if (gate->target_ms + OMNIA_PCM_PREBUFFER_STEP_MS <= ceil_ms) {
        gate->target_ms += OMNIA_PCM_PREBUFFER_STEP_MS;
    } else {
        gate->target_ms = ceil_ms;
    }
}

void omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames)
{
    if (!gate || gate->buffering || !valid_rate(gate->sample_rate_hz)) return;
    const uint32_t base = omnia_pcm_prebuffer_clamp_ms(gate->base_ms);
    if (gate->target_ms <= base) {
        /* После быстрого старта 600 мс не поднимаем target_ms до первого
         * underrun — иначе первый же провал сразу прыгнул бы на base + 50 мс. */
        gate->stable_frames = 0U;
        return;
    }
    const size_t stable_goal = ms_to_frames(gate->sample_rate_hz,
                                            OMNIA_PCM_PREBUFFER_STABLE_MS);
    if (stable_goal == 0U) return;
    if (frames >= stable_goal - gate->stable_frames) {
        gate->stable_frames = 0U;
        if (gate->target_ms >= base + OMNIA_PCM_PREBUFFER_STEP_MS) {
            gate->target_ms -= OMNIA_PCM_PREBUFFER_STEP_MS;
        } else {
            gate->target_ms = base;
        }
    } else {
        gate->stable_frames += (uint32_t)frames;
    }
}
