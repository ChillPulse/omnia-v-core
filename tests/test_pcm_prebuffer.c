#include "omnia_pcm_prebuffer.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void test_initial_and_adaptive_threshold(void)
{
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 48000U);
    assert(gate.buffering);
    assert(gate.target_ms == OMNIA_PCM_PREBUFFER_MIN_MS);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 72000U);
    assert(!omnia_pcm_prebuffer_try_start(&gate, 71999U));
    assert(gate.buffering);
    assert(omnia_pcm_prebuffer_try_start(&gate, 72000U));
    assert(!gate.buffering);

    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.buffering);
    assert(gate.underruns == 1U);
    assert(gate.target_ms == 6000U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 288000U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) * 8U <= 2560U * 1024U);
    assert((48000U * 8U) * 8U > 2560U * 1024U);
    /* Repeated empty feeder iterations during rebuffering do not escalate it. */
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == OMNIA_PCM_PREBUFFER_MAX_MS);
    assert(!omnia_pcm_prebuffer_try_start(&gate, 287999U));
    assert(omnia_pcm_prebuffer_try_start(&gate, 288000U));

    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == OMNIA_PCM_PREBUFFER_MAX_MS);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 288000U);
}

static void test_stability_decay_and_rate_change(void)
{
    omnia_pcm_prebuffer_t gate;
    omnia_pcm_prebuffer_init(&gate, 44100U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 66150U);
    assert(omnia_pcm_prebuffer_try_start(&gate, 66150U));
    omnia_pcm_prebuffer_note_underrun(&gate);
    assert(gate.target_ms == 6000U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 264600U);
    assert(omnia_pcm_prebuffer_try_start(&gate, 264600U));

    omnia_pcm_prebuffer_note_success(&gate, 44100U * 60U);
    assert(gate.target_ms == 5750U);
    for (unsigned minute = 0U; minute < 17U; ++minute) {
        omnia_pcm_prebuffer_note_success(&gate, 44100U * 60U);
    }
    assert(gate.target_ms == OMNIA_PCM_PREBUFFER_MIN_MS);

    omnia_pcm_prebuffer_set_rate(&gate, 48000U);
    assert(omnia_pcm_prebuffer_target_frames(&gate) == 72000U);
    omnia_pcm_prebuffer_reset(&gate);
    assert(gate.buffering);
    assert(omnia_pcm_prebuffer_try_start(&gate, 72000U));
}

int main(void)
{
    test_initial_and_adaptive_threshold();
    test_stability_decay_and_rate_change();
    puts("[OK] PCM prebuffer start, underrun adaptation, and stability decay");
    return 0;
}
