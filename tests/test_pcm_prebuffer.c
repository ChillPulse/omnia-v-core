#include "omnia_pcm_prebuffer.h"
#include <assert.h>
#include <stdio.h>

static void test_dual_slope(uint32_t rate)
{
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, rate);
    const size_t quick = rate * 600U / 1000U;
    const size_t recovery = rate * 2750U / 1000U;
    assert(gate.buffering && gate.target_ms == 600U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == quick);
    assert(!omnia_pcm_prebuffer_try_start(&gate, quick - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, quick));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.underruns == 1U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == recovery);
    assert(recovery * 8U <= 2560U * 1024U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.underruns == 1U);
    /* Стабилизация 24/7 (анти-«пулемёт»): раннего выхода по «есть хоть
     * 1024 фрейма (~23 мс)» НЕТ — из закрытого гейта выход только по
     * полной восстановительной подушке 2750 мс (минимум 600-800 мс
     * полноценного запаса). Любые значения ниже цели гейт держит. */
    assert(!omnia_pcm_prebuffer_try_start(&gate, 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, quick));
    assert(!omnia_pcm_prebuffer_try_start(&gate, quick + 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, recovery - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, recovery));
    assert(!gate.buffering);
    /* Стабильное воспроизведение снижает порог до 2500 мс; новое голодание
     * возвращает 2750 мс, и полный порог восстановления тоже открывает. */
    for (unsigned minute = 0; minute < 20U; ++minute)
        omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 2500U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 2750U && gate.buffering);
    assert(!omnia_pcm_prebuffer_try_start(&gate, 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, rate * 2500U / 1000U - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, recovery));
    /* A new station must not inherit an old station's recovery latency. */
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.target_ms == 600U && gate.buffering);
    /* Стартовый порог 600 мс: без раннего выхода вообще — только цель. */
    assert(!omnia_pcm_prebuffer_try_start(&gate, 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, quick - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, quick));
    omnia_pcm_prebuffer_set_rate(&gate, rate == 44100U ? 48000U : 44100U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.target_ms == 600U && gate.stable_frames == 0U);
}
int main(void)
{
    test_dual_slope(44100U);
    test_dual_slope(48000U);
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 0U);
    assert(gate.sample_rate_hz == 48000U);
    assert(!omnia_pcm_prebuffer_try_start(NULL, 0U));
    puts("[OK] Dual-slope PCM: 600 ms start, 2750 ms underrun recovery без 23-мс раннего выхода, 2500 ms stable");
}
