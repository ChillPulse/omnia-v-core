#include "omnia_pcm_prebuffer.h"
#include <assert.h>
#include <stdio.h>

static void test_default_and_presets(uint32_t rate)
{
    const size_t fast_f = rate * 600U / 1000U;
    const size_t bal_f = rate * 1500U / 1000U;
    const size_t strong_f = rate * 2500U / 1000U;

    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, rate);
    /* Первый старт — сразу по выбранному пресету (1500 мс по умолчанию):
     * принудительное занижение до 600 мс убрано. */
    assert(gate.buffering);
    assert(gate.base_ms == 1500U && gate.target_ms == 1500U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == bal_f);
    assert(!omnia_pcm_prebuffer_try_start(&gate, bal_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, bal_f));
    assert(!gate.buffering);

    /* Порог на базе: note_success ничего не завышает и не опускает. */
    omnia_pcm_prebuffer_note_success(&gate, rate * 120U);
    assert(gate.target_ms == 1500U && !gate.buffering);

    /* Адаптация после реального underrun: 1500 -> 1550 -> 1600
     * (потолок base + 100 мс). */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 1550U && gate.underruns == 1U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, rate * 1550U / 1000U - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 1550U / 1000U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 1600U && gate.underruns == 2U);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 1600U / 1000U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 1600U);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 1600U / 1000U));

    /* Возврат к базе 1500 мс через 60 с стабильного звука за шаг. */
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 1550U);
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 1500U);
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 1500U);

    /* «Быстрый» (0.6 с): смена во время PLAYING не закрывает гейт и
     * опускает target_ms до новой базы сразу. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_FAST_MS);
    assert(!gate.buffering && gate.base_ms == 600U && gate.target_ms == 600U);
    omnia_pcm_prebuffer_reset(&gate);
    /* reset открывает по выбранной базе (тут 600 мс), а не по занижению. */
    assert(gate.buffering && gate.target_ms == 600U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, fast_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, fast_f));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 650U);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 650U / 1000U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 700U);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 700U / 1000U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 700U);

    /* Смена на «Усиленный» (2.5 с) во время ВОССТАНОВЛЕНИЯ (buffering)
     * обновляет порог немедленно до 2500 мс. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    assert(gate.buffering &&
           gate.base_ms == 2500U && gate.target_ms == 2500U);
    assert(strong_f * 8U <= 2560U * 1024U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, strong_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, strong_f));
    /* На потолке MAX_MS (2500 мс) underrun не выходит за пределы 2500 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 2500U);

    /* reset сохраняет выбранную базу 2500 мс и стартует по ней же. */
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.base_ms == 2500U && gate.target_ms == 2500U &&
           gate.buffering && gate.underruns == 0U);
    /* Смена пресета прямо во время первичной буферизации применяется сразу:
     * старт идёт уже по новому порогу. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_BALANCED_MS);
    assert(gate.base_ms == 1500U && gate.target_ms == 1500U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, bal_f - 1U));
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    assert(gate.base_ms == 2500U && gate.target_ms == 2500U);
    assert(omnia_pcm_prebuffer_try_start(&gate, strong_f));
    assert(!gate.buffering);
    /* Первый underrun с базой 2500 мс: потолок 2500 мс (адаптации нет). */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 2500U);
    assert(omnia_pcm_prebuffer_try_start(&gate, strong_f));

    /* Смена пресета вверх во время PLAYING (600 -> 1500) не закрывает гейт и
     * применяется на следующем underrun ровно как 1500 мс (без +50 мс). */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_FAST_MS);
    assert(!gate.buffering && gate.target_ms == 600U);
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_BALANCED_MS);
    assert(!gate.buffering && gate.base_ms == 1500U && gate.target_ms == 600U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 1500U);

    /* Смена частоты + reset сохраняет базу и стартует по ней. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    omnia_pcm_prebuffer_set_rate(&gate, rate == 44100U ? 48000U : 44100U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.base_ms == 2500U && gate.target_ms == 2500U &&
           gate.stable_frames == 0U);
}

/* Авто-режим, Lossless FLAC >700 kbps: цель 4000 мс выше ручного потолка
 * 2500 мс и не срезается зажимом пресета; запас переживает Auto-Heal до 3 с. */
static void test_auto_flac_depth(uint32_t rate)
{
    const size_t flac_f = rate * 4000U / 1000U;
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, rate);

    /* Битрейт стал известен ещё при наборе: порог сразу 4000 мс. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS);
    omnia_pcm_prebuffer_set_flac_target_ms(&gate, OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS);
    assert(gate.base_ms == 4000U && gate.target_ms == 4000U);
    assert(gate.flac_target_ms == 4000U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == flac_f);
    assert(!omnia_pcm_prebuffer_try_start(&gate, flac_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, flac_f));
    assert(flac_f >= (size_t)rate * 3U);          /* Auto-Heal ≤ 3.0 с */
    assert(flac_f * 8U < 2560U * 1024U);          /* кольцо 2.5 МиБ */

    /* Потолок гейта: underrun и стабильный эфир глубину не сдвигают. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 4000U);
    assert(omnia_pcm_prebuffer_try_start(&gate, flac_f));
    omnia_pcm_prebuffer_note_success(&gate, rate * 120U);
    assert(gate.target_ms == 4000U);

    /* reset той же сессии (смена Fs) базу 4000 мс не срезает до 2500. */
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.base_ms == 4000U && gate.target_ms == 4000U);

    /* Битрейт узнали уже в PLAYING: первый underrun сразу даёт 4000 мс. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_BALANCED_MS);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 1500U / 1000U));
    omnia_pcm_prebuffer_set_flac_target_ms(&gate, OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS);
    assert(!gate.buffering && gate.target_ms == 1500U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 4000U);
}

static void test_finite_track_eof_gate(void)
{
    const uint32_t rate = 48000U;
    const size_t bal_f = rate * 1500U / 1000U;
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, rate);
    assert(gate.buffering && !omnia_pcm_prebuffer_is_eof_pending(&gate));

    /* Короткий конечный трек (< 1500 мс): mark_eof() разрешает старт хвоста сразу. */
    omnia_pcm_prebuffer_mark_eof(&gate);
    assert(omnia_pcm_prebuffer_is_eof_pending(&gate));
    assert(omnia_pcm_prebuffer_try_start(&gate, 64U));
    assert(!gate.buffering);

    /* При исчерпании хвоста в режиме EOF underrun НЕ считается и target_ms не растёт. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(!gate.buffering);
    assert(gate.target_ms == 1500U);
    assert(gate.underruns == 0U);

    /* release_eof() возвращает обычное поведение: следующий underrun уже штатный. */
    omnia_pcm_prebuffer_release_eof(&gate);
    assert(!omnia_pcm_prebuffer_is_eof_pending(&gate));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 1550U && gate.underruns == 1U);

    /* reset() сбрасывает флаг EOF и открывает гейт по базовому порогу. */
    omnia_pcm_prebuffer_mark_eof(&gate);
    assert(omnia_pcm_prebuffer_is_eof_pending(&gate));
    omnia_pcm_prebuffer_reset(&gate);
    assert(!omnia_pcm_prebuffer_is_eof_pending(&gate));
    assert(!omnia_pcm_prebuffer_try_start(&gate, bal_f - 1U));
}

int main(void)
{
    assert(omnia_pcm_prebuffer_valid_preset_ms(600U));
    assert(omnia_pcm_prebuffer_valid_preset_ms(1500U));
    assert(omnia_pcm_prebuffer_valid_preset_ms(2500U));
    /* 0 = режим «Авто (по потоку)» из Web-UI (§Часть2) — валидный пресет. */
    assert(omnia_pcm_prebuffer_valid_preset_ms(0U));
    assert(OMNIA_PCM_PREBUFFER_AUTO_MS == 0U);
    assert(!omnia_pcm_prebuffer_valid_preset_ms(700U));
    assert(!omnia_pcm_prebuffer_valid_preset_ms(3000U));
    assert(omnia_pcm_prebuffer_clamp_ms(100U) == 600U);
    assert(omnia_pcm_prebuffer_clamp_ms(1500U) == 1500U);
    assert(omnia_pcm_prebuffer_clamp_ms(9999U) == 2500U);
    /* Гейт глубже ручного потолка: авто-FLAC 4000 мс; 4000 — не UI-пресет. */
    assert(omnia_pcm_prebuffer_clamp_gate_ms(100U) == 600U);
    assert(omnia_pcm_prebuffer_clamp_gate_ms(4000U) == 4000U);
    assert(omnia_pcm_prebuffer_clamp_gate_ms(9999U) == 4000U);
    assert(!omnia_pcm_prebuffer_valid_preset_ms(4000U));

    test_default_and_presets(44100U);
    test_default_and_presets(48000U);
    test_auto_flac_depth(44100U);
    test_auto_flac_depth(48000U);
    test_finite_track_eof_gate();

    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 0U);
    assert(gate.sample_rate_hz == 48000U && gate.base_ms == 1500U &&
           gate.target_ms == 1500U && gate.buffering);
    assert(!omnia_pcm_prebuffer_try_start(NULL, 0U));
    puts("[OK] PCM prebuffer: первый старт по пресету 600/1500/2500 мс + "
         "адаптация +100 мс после underrun, авто-FLAC 4000 мс, EOF-гейт");
    return 0;
}
