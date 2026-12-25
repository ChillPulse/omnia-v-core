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
    const uint32_t clamped = omnia_pcm_prebuffer_clamp_gate_ms(base_ms);
    if (clamped > OMNIA_PCM_PREBUFFER_MAX_MS) return clamped; /* авто-FLAC */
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

uint32_t omnia_pcm_prebuffer_clamp_gate_ms(uint32_t ms)
{
    if (ms < OMNIA_PCM_PREBUFFER_MIN_MS) return OMNIA_PCM_PREBUFFER_MIN_MS;
    if (ms > OMNIA_PCM_PREBUFFER_GATE_MAX_MS) return OMNIA_PCM_PREBUFFER_GATE_MAX_MS;
    return ms;
}

bool omnia_pcm_prebuffer_valid_preset_ms(uint32_t ms)
{
    return ms == OMNIA_PCM_PREBUFFER_AUTO_MS ||
           ms == OMNIA_PCM_PREBUFFER_FAST_MS ||
           ms == OMNIA_PCM_PREBUFFER_BALANCED_MS ||
           ms == OMNIA_PCM_PREBUFFER_STRONG_MS;
}

void omnia_pcm_prebuffer_init(omnia_pcm_prebuffer_t *gate, uint32_t sample_rate_hz)
{
    if (!gate) return;
    memset(gate, 0, sizeof(*gate));
    gate->sample_rate_hz = valid_rate(sample_rate_hz) ? sample_rate_hz : 48000U;
    gate->base_ms = OMNIA_PCM_PREBUFFER_DEFAULT_MS;
    gate->target_ms = gate->base_ms; /* первый старт — по выбранному пресету */
    gate->buffering = true;
    gate->eof_pending = false;
}

void omnia_pcm_prebuffer_reset(omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return;
    gate->base_ms = omnia_pcm_prebuffer_clamp_gate_ms(gate->base_ms);
    /* Первый старт и каждый reset открывают звук по выбранному пользователем
     * пресету (600/1500/2500 мс) — занижение до 600 мс убрано. */
    gate->target_ms = gate->base_ms;
    gate->flac_target_ms = 0U;  /* подсказку потока навешает радио на кадрах */
    gate->stable_frames = 0U;
    gate->underruns = 0U;
    gate->buffering = true;
    gate->eof_pending = false;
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
    gate->base_ms = omnia_pcm_prebuffer_clamp_gate_ms(base_ms);
    if (gate->buffering) {
        /* Старте/восстановлении: сразу применяем новый порог. */
        gate->target_ms = gate->base_ms;
    } else if (gate->target_ms > gate->base_ms) {
        /* Во время PLAYING гейт не закрываем; уменьшенный пресет опускает
         * порог сразу, а увеличенный вступит на следующем underrun. */
        gate->target_ms = gate->base_ms;
    }
    gate->stable_frames = 0U;
}

void omnia_pcm_prebuffer_set_flac_target_ms(omnia_pcm_prebuffer_t *gate, uint32_t ms)
{
    if (!gate) return;
    /* 0 — явное выключение подсказки (зажим поднял бы его до MIN_MS). */
    gate->flac_target_ms = (ms == 0U) ? 0U : omnia_pcm_prebuffer_clamp_gate_ms(ms);
}

size_t omnia_pcm_prebuffer_target_frames(const omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return 0U;
    return ms_to_frames(gate->sample_rate_hz,
                        omnia_pcm_prebuffer_clamp_gate_ms(gate->target_ms));
}

bool omnia_pcm_prebuffer_try_start(omnia_pcm_prebuffer_t *gate, size_t available_frames)
{
    if (!gate || !valid_rate(gate->sample_rate_hz)) return false;
    if (!gate->buffering) return true;
    if (gate->eof_pending && available_frames > 0U) {
        /* Короткий конечный трек (меньше порога prebuffer) — открываем гейт
         * на доступном хвосте, чтобы доиграть его целиком без тишины. */
        gate->buffering = false;
        gate->stable_frames = 0U;
        return true;
    }
    const size_t target = omnia_pcm_prebuffer_target_frames(gate);
    if (available_frames < target) return false;
    gate->buffering = false;
    gate->stable_frames = 0U;
    return true;
}

void omnia_pcm_prebuffer_note_underrun(omnia_pcm_prebuffer_t *gate)
{
    if (!gate || gate->buffering || gate->eof_pending) return;
    gate->buffering = true;
    gate->stable_frames = 0U;
    ++gate->underruns;
    const uint32_t base = omnia_pcm_prebuffer_clamp_gate_ms(gate->base_ms);
    const uint32_t flac = gate->flac_target_ms;
    uint32_t ceil_ms = adapt_ceiling_ms(base);
    if (flac > ceil_ms) ceil_ms = flac;   /* lossless-цель — потолок восстановления */
    if (flac > gate->target_ms) {
        /* Поток Lossless FLAC >700 kbps в авто-режиме: ПЕРВЫЙ underrun
         * сразу поднимает порог до полной цели 4000 мс — без мелкого
         * шага +50 мс, который на тяжёлом FLAC тянется десятками
         * опустошений. */
        gate->target_ms = flac;
    } else if (gate->target_ms < base) {
        gate->target_ms = base;
    } else if (gate->target_ms + OMNIA_PCM_PREBUFFER_STEP_MS <= ceil_ms) {
        gate->target_ms += OMNIA_PCM_PREBUFFER_STEP_MS;
    } else {
        gate->target_ms = ceil_ms;
    }
}

void omnia_pcm_prebuffer_note_success(omnia_pcm_prebuffer_t *gate, size_t frames)
{
    if (!gate || gate->buffering || gate->eof_pending || !valid_rate(gate->sample_rate_hz)) return;
    const uint32_t base = omnia_pcm_prebuffer_clamp_gate_ms(gate->base_ms);
    /* Потолок стабилизации: база пресета либо (для Lossless-потока) подсказка
     * flac_target_ms — глубина не опускается ниже lossless-цели. */
    const uint32_t floor_ms = (gate->flac_target_ms > base) ? gate->flac_target_ms
                                                            : base;
    if (gate->target_ms <= floor_ms) {
        /* Порог уже на дне (снизу его не опускаем) — поднимать счётчик
         * стабильности бессмысленно. */
        gate->stable_frames = 0U;
        return;
    }
    const size_t stable_goal = ms_to_frames(gate->sample_rate_hz,
                                            OMNIA_PCM_PREBUFFER_STABLE_MS);
    if (stable_goal == 0U) return;
    if (frames >= stable_goal - gate->stable_frames) {
        gate->stable_frames = 0U;
        if (gate->target_ms >= floor_ms + OMNIA_PCM_PREBUFFER_STEP_MS) {
            gate->target_ms -= OMNIA_PCM_PREBUFFER_STEP_MS;
        } else {
            gate->target_ms = floor_ms;
        }
    } else {
        gate->stable_frames += (uint32_t)frames;
    }
}

void omnia_pcm_prebuffer_mark_eof(omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return;
    gate->eof_pending = true;
}

void omnia_pcm_prebuffer_release_eof(omnia_pcm_prebuffer_t *gate)
{
    if (!gate) return;
    gate->eof_pending = false;
}

bool omnia_pcm_prebuffer_is_eof_pending(const omnia_pcm_prebuffer_t *gate)
{
    return gate && gate->eof_pending;
}
