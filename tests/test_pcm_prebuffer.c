#include "omnia_pcm_prebuffer.h"
#include <assert.h>
#include <stdio.h>

static void test_smooth_prebuffer(uint32_t rate)
{
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, rate);
    const size_t min_f = rate * 600U / 1000U;
    const size_t mid_f = rate * 650U / 1000U;
    const size_t max_f = rate * 700U / 1000U;
    assert(gate.buffering && gate.target_ms == 600U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == min_f);
    assert(!omnia_pcm_prebuffer_try_start(&gate, min_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, min_f));

    /* Первое голодание: плавный шаг +50 мс (600 -> 650 мс), без скачка на 2750 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering && gate.underruns == 1U && gate.target_ms == 650U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == mid_f);
    assert(max_f * 8U <= 2560U * 1024U);
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.underruns == 1U);
    /* Раннего выхода по 1024 фреймам (~23 мс) нет — только полная подушка. */
    assert(!omnia_pcm_prebuffer_try_start(&gate, 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, min_f));
    assert(!omnia_pcm_prebuffer_try_start(&gate, mid_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, mid_f));
    assert(!gate.buffering);

    /* Второе голодание: 650 -> 700 мс (потолок единого окна 600–700 мс). */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 700U && gate.buffering);
    assert(!omnia_pcm_prebuffer_try_start(&gate, max_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, max_f));

    /* Третье голодание не превышает 700 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 700U);
    assert(omnia_pcm_prebuffer_try_start(&gate, max_f));

    /* Стабильное воспроизведение плавно возвращает порог 700 -> 650 -> 600 мс. */
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 650U);
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 600U);
    omnia_pcm_prebuffer_note_success(&gate, rate * 60U);
    assert(gate.target_ms == 600U);

    /* Сброс новой станции всегда возвращает 600 мс. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 650U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.target_ms == 600U && gate.buffering);
    assert(!omnia_pcm_prebuffer_try_start(&gate, 1024U));
    assert(!omnia_pcm_prebuffer_try_start(&gate, min_f - 1U));
    assert(omnia_pcm_prebuffer_try_start(&gate, min_f));
    omnia_pcm_prebuffer_set_rate(&gate, rate == 44100U ? 48000U : 44100U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.target_ms == 600U && gate.stable_frames == 0U);
}
int main(void)
{
    test_smooth_prebuffer(44100U);
    test_smooth_prebuffer(48000U);
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 0U);
    assert(gate.sample_rate_hz == 48000U);
    assert(!omnia_pcm_prebuffer_try_start(NULL, 0U));
    puts("[OK] Smooth PCM prebuffer: 600-700 ms (step 50 ms), без скачка 2750 мс и 23-мс раннего выхода");
}
