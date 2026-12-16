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
    /* По умолчанию пресет — «Сбалансированный» (1500 мс), но первичный старт
     * всегда открывает звук по безопасному минимуму 600 мс. */
    assert(gate.buffering && gate.initial_start);
    assert(gate.base_ms == 1500U && gate.target_ms == 600U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == fast_f);
    assert(!omnia_pcm_prebuffer_try_start(&gate, fast_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, fast_f));
    assert(!gate.buffering && !gate.initial_start);

    /* Во время устойчивого PLAYING после быстрого старта note_success не
     * завышает target_ms до base_ms: первый underrun должен вернуть ровно 1500. */
    omnia_pcm_prebuffer_note_success(&gate, rate * 120U);
    assert(gate.target_ms == 600U && !gate.buffering);

    /* Первый underrun после быстрого старта поднимает порог до базы 1500 мс;
     * дальнейшая адаптация: 1500 -> 1550 -> 1600 (потолок +100 мс). */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && !gate.initial_start &&
           gate.target_ms == 1500U && gate.underruns == 1U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, bal_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, bal_f));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 1550U && gate.underruns == 2U);
    assert(omnia_pcm_prebuffer_try_start(&gate, rate * 1550U / 1000U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 1600U);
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

    /* «Быстрый» (0.6 с): 600 -> 650 -> 700 мс; смена во время PLAYING не закрывает гейт. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_FAST_MS);
    assert(!gate.buffering && gate.base_ms == 600U && gate.target_ms == 600U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.buffering && gate.initial_start && gate.target_ms == 600U);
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

    /* Смена на «Усиленный» (2.5 с) во время ВОССТАНОВЛЕНИЯ (!initial_start &&
     * buffering) обновляет порог немедленно до 2500 мс. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    assert(gate.buffering && !gate.initial_start &&
           gate.base_ms == 2500U && gate.target_ms == 2500U);
    assert(strong_f * 8U <= 2560U * 1024U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, strong_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, strong_f));
    /* На потолке MAX_MS (2500 мс) underrun не выходит за пределы 2500 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 2500U);

    /* reset сохраняет выбранную базу 2500 мс, но снова включает быстрый старт 600 мс. */
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.base_ms == 2500U && gate.target_ms == 600U &&
           gate.buffering && gate.initial_start && gate.underruns == 0U);
    /* Повышение пресета прямо во время первичной буферизации не тормозит старт. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_BALANCED_MS);
    assert(gate.base_ms == 1500U && gate.target_ms == 600U);
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    assert(gate.base_ms == 2500U && gate.target_ms == 600U);
    assert(omnia_pcm_prebuffer_try_start(&gate, fast_f));
    assert(!gate.buffering && !gate.initial_start);
    /* Первый underrun после быстрого старта с базой 2500 мс сразу даёт 2500 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 2500U);

    /* Смена пресета вверх во время PLAYING (600 -> 1500) не закрывает гейт и
     * применяется на следующем underrun ровно как 1500 мс (без +50 мс). */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_FAST_MS);
    assert(gate.target_ms == 600U);
    assert(omnia_pcm_prebuffer_try_start(&gate, fast_f));
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_BALANCED_MS);
    assert(!gate.buffering && gate.base_ms == 1500U && gate.target_ms == 600U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.target_ms == 1500U);

    /* Смена частоты + reset сохраняет базу и возвращает быстрый старт 600 мс. */
    omnia_pcm_prebuffer_set_base_ms(&gate, OMNIA_PCM_PREBUFFER_STRONG_MS);
    omnia_pcm_prebuffer_set_rate(&gate, rate == 44100U ? 48000U : 44100U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.base_ms == 2500U && gate.target_ms == 600U &&
           gate.initial_start && gate.stable_frames == 0U);
}

int main(void)
{
    assert(OMNIA_PCM_PREBUFFER_START_MS == 600U);
    assert(omnia_pcm_prebuffer_valid_preset_ms(600U));
    assert(omnia_pcm_prebuffer_valid_preset_ms(1500U));
    assert(omnia_pcm_prebuffer_valid_preset_ms(2500U));
    assert(!omnia_pcm_prebuffer_valid_preset_ms(0U));
    assert(!omnia_pcm_prebuffer_valid_preset_ms(700U));
    assert(!omnia_pcm_prebuffer_valid_preset_ms(3000U));
    assert(omnia_pcm_prebuffer_clamp_ms(100U) == 600U);
    assert(omnia_pcm_prebuffer_clamp_ms(1500U) == 1500U);
    assert(omnia_pcm_prebuffer_clamp_ms(9999U) == 2500U);

    test_default_and_presets(44100U);
    test_default_and_presets(48000U);

    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 0U);
    assert(gate.sample_rate_hz == 48000U && gate.base_ms == 1500U &&
           gate.target_ms == 600U && gate.initial_start);
    assert(!omnia_pcm_prebuffer_try_start(NULL, 0U));
    puts("[OK] PCM prebuffer: 600 ms fast start + 600/1500/2500 ms recovery + adaptive +100 ms");
    return 0;
}
