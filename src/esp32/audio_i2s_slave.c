/**
 * @file    audio_i2s_slave.c
 * @brief   Аудио-ядро Core 1 на ESP32-S3-N16R8: ведомый передатчик I2S0 Slave TX (32-bit Phillips)
 *          с нулевым джиттером от мастера AT32F403, DMA-пулом 80 КБ во внутренней SRAM
 *          (~213-232 мс автономного запаса — переживает 64-мс задержки шины MSPI)
 *          и кольцевым PCM-буфером 2.5 МБ в Octal PSRAM.
 */

#include "omnia_esp32.h"
#include <math.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "omnia_diag.h"
#include "omnia_fade.h"
#include "omnia_pcm_prebuffer.h"
#include "omnia_pcm_ring.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "omnia_i2s_slave";

#define I2S_FEED_CHUNK_FRAMES   256U

static i2s_chan_handle_t     g_tx_chan       = NULL;
static omnia_static_pools_t *g_pools         = NULL;
static SemaphoreHandle_t     g_ring_lock      = NULL;
static SemaphoreHandle_t     g_i2s_lock       = NULL;
static omnia_pcm_prebuffer_t g_pcm_prebuffer;
static volatile bool       g_last_pcm_buffering = true;
static uint32_t              g_prebuffer_base_ms = OMNIA_PCM_PREBUFFER_DEFAULT_MS;
static bool                  g_prebuffer_auto;      /* «Авто (по потоку)» из Web-UI */
static uint32_t              g_prebuffer_flac_ms;   /* подсказка Lossless >700 kbps */
static bool                  g_pcm_write_enabled;
static uint32_t              g_pcm_generation; /* protected by g_ring_lock */
/* Микро-фейд 45 мс S-кривой (см. omnia_fade.h): состояние фидера Core 1. */
static omnia_fade_t          g_fade;
/* Оценка заполнения I2S DMA для телеметрии [DIAG]: байты, отданные
 * драйверу, минус проигранное по стене времени. Под g_tone_lock. */
static int64_t               g_i2s_backlog_bytes;
static int64_t               g_i2s_last_us;

/* Пауза тишины в I2S после Fade-Out, пока AT32 перестраивает PLL PCM5102A
 * (§Часть1.3: fade-out 45 мс + ~10 мс вывода хвоста DMA, затем 40 мс тишины,
 * и только потом fade-in новой станции). */
#define I2S_FS_SETTLE_MS   40U
#define I2S_TONE_LEAD_MS    60U   /* тишина перед синусом: прогрев DMA и XSMT */

static portMUX_TYPE          g_tone_lock     = portMUX_INITIALIZER_UNLOCKED;
static uint32_t              g_fs_hz         = 48000U;
static bool                  g_test_tone_en  = false;
static float                 g_tone_phase    = 0.0f;
static float                 g_tone_freq_hz  = 1000.0f;
static float                 g_tone_amp      = 0.125f;
/* Сколько стереофреймов ещё отдать нулями: лид-ин тона и пауза при смене Fs.
 * Живёт в генераторе, поэтому старт тона не ждёт железо и не блокирует HTTP. */
static uint32_t              g_silence_frames = 0U;

/* Учёт заполнения I2S DMA для телеметрии [DIAG] (см. g_i2s_backlog_*):
 * прибавляем отданные драйверу байты и вычитаем проигранное за elapsed
 * по стене времени; потолок — весь DMA-пул 13 × 512 × 8 Б = 52 КиБ.
 * Вызывается фидером после каждой i2s_channel_write(). */
static void i2s_backlog_account(size_t written_bytes, uint32_t fs_hz)
{
    if (fs_hz == 0U) return;
    const int64_t now_us = esp_timer_get_time();
    const int64_t cap_bytes = (int64_t)OMNIA_DMA_DESC_COUNT *
                              OMNIA_DMA_FRAMES_PER_DESC * 8;
    portENTER_CRITICAL(&g_tone_lock);
    if (g_i2s_last_us == 0) g_i2s_last_us = now_us;
    const int64_t elapsed = now_us - g_i2s_last_us;
    if (elapsed > 0) {
        const int64_t played = (elapsed * (int64_t)fs_hz * 8) / 1000000;
        g_i2s_backlog_bytes -= played;
        if (g_i2s_backlog_bytes < 0) g_i2s_backlog_bytes = 0;
        g_i2s_last_us = now_us;
    }
    g_i2s_backlog_bytes += (int64_t)written_bytes;
    if (g_i2s_backlog_bytes > cap_bytes) g_i2s_backlog_bytes = cap_bytes;
    portEXIT_CRITICAL(&g_tone_lock);
}

/* Читает полный кадр из PCM-кольца. Флаги для микро-фейда (omnia_fade.h):
 *  - gate_opened: гейт только что перешёл из буферизации в воспроизведение
 *    (fade-in строго с нуля);
 *  - gate_closed: аудио не отдаётся, потому что гейт не открыт (underrun,
 *    стоп, смена станции) — фидер рисует fade-out вместо скачка в ноль.
 * Короткое чтение при ОТКРЫТОМ гейте (avail в (0, max)) флагов не ставит. */
static size_t pcm_ring_pop(int32_t *dst_lr, size_t max_frames, uint32_t *generation,
                           bool *gate_opened, bool *gate_closed)
{
    if (gate_opened) *gate_opened = false;
    if (gate_closed) *gate_closed = false;
    if (!dst_lr || !generation || max_frames == 0U || !g_pools || !g_pools->pcm_ring || !g_ring_lock ||
        g_pools->pcm_size < sizeof(int32_t) * 2U) {
        return 0U;
    }
    const size_t frame_bytes = sizeof(int32_t) * 2U;

    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    if (g_pools->pcm_rd >= g_pools->pcm_size ||
        g_pools->pcm_wr >= g_pools->pcm_size ||
        g_pools->pcm_filled > g_pools->pcm_size) {
        xSemaphoreGive(g_ring_lock);
        ESP_LOGE(TAG, "PCM ring state invalid; refusing read");
        return 0U;
    }
    *generation = g_pcm_generation;
    const size_t avail_frames = g_pools->pcm_filled / frame_bytes;
    const bool was_buffering = g_pcm_prebuffer.buffering;
    if (!omnia_pcm_prebuffer_try_start(&g_pcm_prebuffer, avail_frames)) {
        g_last_pcm_buffering = g_pcm_prebuffer.buffering;
        /* Естественный EOF без остатка кадров — не underrun и не закрытие гейта. */
        if (g_pcm_prebuffer.eof_pending && avail_frames == 0U) {
            xSemaphoreGive(g_ring_lock);
            return 0U;
        }
        /* Гейт не открыт (буферизация после старта/underrun/смены станции). */
        xSemaphoreGive(g_ring_lock);
        if (gate_closed) *gate_closed = true;
        return 0U;
    }
    const uint32_t gate_target_ms = g_pcm_prebuffer.target_ms;

    if (avail_frames == 0U) {
        if (g_pcm_prebuffer.eof_pending) {
            /* Естественный конец конечного трека: хвост доигран полностью,
             * не поднимаем порог и не фиксируем ложный underrun. */
            xSemaphoreGive(g_ring_lock);
            return 0U;
        }
        /* РЕАЛЬНОМ опустошении (avail == 0): note_underrun включает полную
         * перебуферизацию (плавная восстановительная цель 600–700 мс
         * полноценной подушки) — и до неё гейт молчит, без чередования
         * «зырь-зырь». used_frames > 0 при закрытом гейте сюда не попадает:
         * try_start его не пустит. */
        omnia_pcm_prebuffer_note_underrun(&g_pcm_prebuffer);
        const uint32_t underrun_target_ms = g_pcm_prebuffer.target_ms;
        xSemaphoreGive(g_ring_lock);
        /* Закрытие гейта по underrun: fade-out 45 мс S-кривой у фидера + событие. */
        omnia_diag_event("PCM underrun: кольцо пусто, гейт закрыт (цель %u мс)",
                         (unsigned)underrun_target_ms);
        if (gate_closed) *gate_closed = true;
        return 0U;
    }
    /* Гейт открыт и в кольце ЕСТЬ кадры: читаем всё доступное (частичное
     * чтение ≤ max). Никаких нулей в тот же блок (Never splice — фидер
     * пишет чистый кусок ровно на got кадров): раньше короткое чтение
     * сохраняло кадры в кольце и отдавало фидеру тишину — выходной пул
     * I2S заполнялся нулями вместо реальных кадров, и на волнах скорости
     * (SECTOR) подушка проваливалась. Теперь фидер добивает DMA
     * неразрывными кусками, пока кольцо не опустеет до закрытия гейта. */
    const size_t to_read = (avail_frames < max_frames) ? avail_frames
                                                       : max_frames;
    omnia_pcm_prebuffer_note_success(&g_pcm_prebuffer, to_read);
    /* Вся обёрточная математика чтения — в omnia_pcm_ring_read: единый
     * источник used/free для записи и чтения (живой тест дефекта «счётчик
     * кольца переполняется»: разбор wrap-around обязан быть одним куском). */
    const size_t got = omnia_pcm_ring_read(g_pools->pcm_ring, g_pools->pcm_size,
                                           &g_pools->pcm_rd, &g_pools->pcm_filled,
                                           dst_lr, to_read);
    g_last_pcm_buffering = g_pcm_prebuffer.buffering;
    xSemaphoreGive(g_ring_lock);
    if (was_buffering) {
        /* Открытие гейта (буферизация -> воспроизведение): fade-in с нуля. */
        omnia_diag_event("гейт открыт: воспроизведение (цель %u мс)",
                         (unsigned)gate_target_ms);
        if (gate_opened) *gate_opened = true;
    }
    return got;
}

size_t omnia_audio_pcm_write(const int32_t *interleaved_lr, size_t stereo_frames)
{
    if (!g_pools || !g_pools->pcm_ring || !g_ring_lock || !interleaved_lr ||
        g_pools->pcm_size < sizeof(int32_t) * 2U) {
        return 0U;
    }

    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    if (!g_pcm_write_enabled) {
        xSemaphoreGive(g_ring_lock);
        return 0U;
    }
    if (g_pools->pcm_wr >= g_pools->pcm_size ||
        g_pools->pcm_rd >= g_pools->pcm_size ||
        g_pools->pcm_filled > g_pools->pcm_size) {
        xSemaphoreGive(g_ring_lock);
        ESP_LOGE(TAG, "PCM ring state invalid; refusing write");
        return 0U;
    }
    /* Partial acceptance is explicit backpressure, never overwrite old PCM.
     * The decoder retains and retries every unaccepted stereo frame. */
    const size_t to_write = omnia_pcm_ring_write(g_pools->pcm_ring, g_pools->pcm_size,
        &g_pools->pcm_wr, &g_pools->pcm_filled, interleaved_lr, stereo_frames);
    xSemaphoreGive(g_ring_lock);
    return to_write;
}

void omnia_audio_pcm_clear(void)
{
    if (!g_pools || !g_pools->pcm_ring || !g_ring_lock) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    const bool was_open = !g_pcm_prebuffer.buffering;
    g_pools->pcm_rd = g_pools->pcm_wr = 0U;
    g_pools->pcm_filled = 0U;
    ++g_pcm_generation;
    omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
    g_last_pcm_buffering = g_pcm_prebuffer.buffering;
    xSemaphoreGive(g_ring_lock);
    if (was_open) omnia_diag_event("гейт закрыт: PCM очищен (стоп/смена)");
}

void omnia_audio_pcm_stream_reset(bool accept_writes)
{
    if (!g_pools || !g_pools->pcm_ring || !g_ring_lock) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    const bool was_open = !g_pcm_prebuffer.buffering;
    g_pools->pcm_rd = g_pools->pcm_wr = 0U;
    g_pools->pcm_filled = 0U;
    ++g_pcm_generation;
    g_pcm_write_enabled = accept_writes;
    omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
    g_last_pcm_buffering = g_pcm_prebuffer.buffering;
    xSemaphoreGive(g_ring_lock);
    if (was_open) omnia_diag_event("гейт закрыт: PCM-поток сброшен");
}

void omnia_audio_pcm_mark_eof(void)
{
    if (!g_ring_lock) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    omnia_pcm_prebuffer_mark_eof(&g_pcm_prebuffer);
    xSemaphoreGive(g_ring_lock);
}

void omnia_audio_pcm_release_eof_gate(void)
{
    if (!g_ring_lock) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    omnia_pcm_prebuffer_release_eof(&g_pcm_prebuffer);
    xSemaphoreGive(g_ring_lock);
}

bool omnia_audio_pcm_is_buffering(void)
{
    if (!g_ring_lock || !g_pools) return true;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    const bool buffering = g_pcm_prebuffer.buffering;
    g_last_pcm_buffering = buffering;
    xSemaphoreGive(g_ring_lock);
    return buffering;
}

bool omnia_audio_pcm_is_buffering_try(bool *out_buffering)
{
    if (!out_buffering) return false;
    if (!g_ring_lock || !g_pools) {
        *out_buffering = true;
        return true;
    }
    if (xSemaphoreTake(g_ring_lock, 0) != pdTRUE) {
        return false;
    }
    const bool buffering = g_pcm_prebuffer.buffering;
    g_last_pcm_buffering = buffering;
    *out_buffering = buffering;
    xSemaphoreGive(g_ring_lock);
    return true;
}

/* Диагностика для buffering-watchdog радио (аудит §7.1): сколько стерео-кадров
 * реально лежит в PCM-кольце. Read-only, без влияния на производителей. */
size_t omnia_audio_pcm_filled_frames(void)
{
    if (!g_ring_lock || !g_pools) return 0U;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    /* *pcm_filled всегда считается в БАЙТАХ (кратно 8); наружу отдаём
     * ФРЕЙМЫ — лог BUFFERING-watchdog помечает значение «фр.» и раньше
     * показывал байты (959488 «фр.» > 327680-фр. порога кольца выглядел
     * как переполнение счётчика; это был разнобой единиц, не wrap-around). */
    const size_t frames = g_pools->pcm_filled / (2U * sizeof(int32_t));
    xSemaphoreGive(g_ring_lock);
    return frames;
}

/* Web-UI «Авто (по потоку)» (NVS ms == OMNIA_PCM_PREBUFFER_AUTO_MS): база
 * решается радио по кодеку/битрейту первого кадра (set_prebuffer_auto_ms),
 * пока в NVS/ручной пресет не выбран явный 600/1500/2500. */
static void prebuffer_apply_ms(uint32_t clamped)
{
    if (!g_ring_lock) {
        g_prebuffer_base_ms = clamped;
        return;
    }
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    g_prebuffer_base_ms = clamped;
    omnia_pcm_prebuffer_set_base_ms(&g_pcm_prebuffer, clamped);
    xSemaphoreGive(g_ring_lock);
    ESP_LOGI(TAG, "Сетевой буфер PCM: целевой порог %lu мс (первый старт по порогу)",
             (unsigned long)clamped);
}

void omnia_audio_set_prebuffer_ms(uint32_t ms)
{
    if (ms == OMNIA_PCM_PREBUFFER_AUTO_MS) {
        /* Авто-режим: базу не трогаем — разрешённую глубину пришлёт радио
         * из задачи декодера через omnia_audio_set_prebuffer_auto_ms(). */
        g_prebuffer_auto = true;
        ESP_LOGI(TAG, "Сетевой буфер PCM: авто (по потоку)");
        return;
    }
    g_prebuffer_auto = false;
    if (g_prebuffer_flac_ms) {
        /* Ручной пресет фиксирует глубину — lossless-подсказка неактуальна. */
        g_prebuffer_flac_ms = 0U;
        if (g_ring_lock) {
            xSemaphoreTake(g_ring_lock, portMAX_DELAY);
            omnia_pcm_prebuffer_set_flac_target_ms(&g_pcm_prebuffer, 0U);
            xSemaphoreGive(g_ring_lock);
        } else {
            omnia_pcm_prebuffer_set_flac_target_ms(&g_pcm_prebuffer, 0U);
        }
    }
    prebuffer_apply_ms(omnia_pcm_prebuffer_clamp_ms(ms));
}

void omnia_audio_set_prebuffer_auto_ms(uint32_t ms)
{
    if (!g_prebuffer_auto) return; /* выбран ручной пресет — авто молчит */
    /* Потолок гейта, а не ручного пресета: авто-FLAC глубже MAX_MS. */
    const uint32_t clamped = omnia_pcm_prebuffer_clamp_gate_ms(ms);
    if (clamped == g_prebuffer_base_ms) return; /* уже применено */
    prebuffer_apply_ms(clamped);
}

/* Подсказка Lossless FLAC >700 kbps (авто-режим): первый underrun сразу
 * поднимает target_ms до полной цели 4000 мс вместо шага +50 мс. Кэш
 * g_prebuffer_flac_ms отсекает захват семафора на каждом кадре. */
void omnia_audio_set_prebuffer_flac_ms(uint32_t ms)
{
    if (!g_prebuffer_auto) ms = 0U; /* ручной пресет фиксирует глубину */
    if (ms == g_prebuffer_flac_ms) return;
    g_prebuffer_flac_ms = ms;
    if (!g_ring_lock) {
        omnia_pcm_prebuffer_set_flac_target_ms(&g_pcm_prebuffer, ms);
        return;
    }
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    omnia_pcm_prebuffer_set_flac_target_ms(&g_pcm_prebuffer, ms);
    xSemaphoreGive(g_ring_lock);
}

bool omnia_audio_prebuffer_is_auto(void)
{
    return g_prebuffer_auto;
}

uint32_t omnia_audio_get_prebuffer_ms(void)
{
    if (!g_ring_lock) return g_prebuffer_base_ms;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    const uint32_t ms = g_prebuffer_base_ms;
    xSemaphoreGive(g_ring_lock);
    return ms;
}

static void core1_i2s_feeder_task(void *arg)
{
    (void)arg;
    /* Выделяем рабочий блок в быстрой внутренней SRAM для прямой передачи в DMA */
    int32_t *block = heap_caps_malloc(I2S_FEED_CHUNK_FRAMES * 2U * sizeof(int32_t),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!block || !g_pools || !g_pools->pcm_ring || !g_ring_lock || !g_i2s_lock || !g_tx_chan) {
        ESP_LOGE(TAG, "I2S feeder prerequisites are not initialized");
        if (block) heap_caps_free(block);
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        portENTER_CRITICAL(&g_tone_lock);
        const bool     tone_en = g_test_tone_en;
        const float    tone_hz = g_tone_freq_hz;
        const float    tone_amp = g_tone_amp;
        const uint32_t fs_hz   = g_fs_hz;
        uint32_t       silence = g_silence_frames;
        float          tone_phase = g_tone_phase;
        portEXIT_CRITICAL(&g_tone_lock);

        xSemaphoreTake(g_ring_lock, portMAX_DELAY);
        uint32_t block_generation = g_pcm_generation;
        xSemaphoreGive(g_ring_lock);
        /* Шаг фейда всегда соответствует текущей Fs (44100/48000). */
        omnia_fade_set_rate(&g_fade, fs_hz);
        /* Сколько стереофреймов реально уходит в DMA этим куском: полный
         * блок для тишины/тона, ровно `got` для частичного чтения кольца
         * (кадры не подмешиваются с нулями — чистый неразрывный кусок). */
        size_t feed_frames = I2S_FEED_CHUNK_FRAMES;
        if (!tone_en) {
            if (silence > 0U) {
                /* Keep the entire feeder block silent during Fs settling; do
                 * not consume or splice new-rate PCM into the tail of this block.
                 * Гейт уже закрыт set_sample_rate — продолжаем fade-out 45 мс
                 * из последнего сэмпла (мягкий переход в тишину). Отсчёт
                 * settle-паузы стартует ТОЛЬКО после гашения fade (см. хвост
                 * цикла): сначала fade-out на текущем звуке, затем 40 мс
                 * чистой тишины на перестройку PLL. */
                omnia_fade_silence(&g_fade, block, I2S_FEED_CHUNK_FRAMES);
            } else {
                bool gate_opened = false;
                bool gate_closed = false;
                const size_t got = pcm_ring_pop(block, I2S_FEED_CHUNK_FRAMES,
                                                &block_generation,
                                                &gate_opened, &gate_closed);
                if (got > 0U) {
                    /* Частичное чтение (кольцо неполное): пишем ТОЛЬКО
                     * реальные кадры — выходной пул I2S добивается
                     * неразрывными кусками, пока в PCM-кольце есть frames
                     * (нули в этот блок не подкладываются). */
                    feed_frames = got;
                    /* Открытие гейта и каждый реальный кадр — fade-in 0 -> 1.0
                     * (на старте/после очистки кольца gain и так 0). */
                    if (gate_opened) omnia_fade_gate_open(&g_fade);
                    omnia_fade_audio(&g_fade, block, got);
                } else if (gate_closed) {
                    /* Гейт закрыт (underrun / стоп / смена станции): мягкий
                     * микро-фейд-аут 45 мс (S-кривая) из последнего сэмпла
                     * вместо скачка амплитуды в ноль (поп-щелчок на УНЧ без
                     * MUTE); settle-пауза PLL стартует только после него. */
                    omnia_fade_silence(&g_fade, block, I2S_FEED_CHUNK_FRAMES);
                }
                /* got == 0 без флагов гейта больше не бывает: поп отдаёт
                 * частичные кадры при открытом гейте и0 + gate_closed при
                 * реальном опустошении (см. pcm_ring_pop). */
            }
        } else {
            /* Тестовый тон обходит фейд; сбрасываем состояние, чтобы после
             * тона PCM входил через fade-in, а не с полной амплитуды. */
            omnia_fade_init(&g_fade, fs_hz);
            /* Хвост паузы (лид-ин старта или перестройка Fs) отдаём нулями. */
            const uint32_t silent = (silence < I2S_FEED_CHUNK_FRAMES) ? silence
                                                                     : I2S_FEED_CHUNK_FRAMES;
            if (silent > 0U) {
                memset(block, 0, silent * 2U * sizeof(int32_t));
            }
            const float step  = (2.0f * (float)M_PI * tone_hz) / (float)fs_hz;
            const float scale = tone_amp * 2147483647.0f;
            for (size_t f = silent; f < I2S_FEED_CHUNK_FRAMES; ++f) {
                const int32_t s = (int32_t)(sinf(tone_phase) * scale);
                tone_phase += step;
                if (tone_phase >= 2.0f * (float)M_PI) {
                    tone_phase -= 2.0f * (float)M_PI;
                }
                block[f * 2U]      = s;
                block[f * 2U + 1U] = s;
            }
        }

        portENTER_CRITICAL(&g_tone_lock);
        /* Блок, собранный до смены Fs, не должен перезаписать обнулённую фазу. */
        if (fs_hz == g_fs_hz) {
            if (tone_en) g_tone_phase = tone_phase;
            /* §Часть1.3: settle-пауза отсчитывается ПОСЛЕ завершения
             * fade-out (гейт закрыт — fade_silence гасит текущий звук 45 мс).
             * Пока fade ещё звучит, счётчик 40-мс тишины держим: порядок
             * всегда «спад → тишина PLL → fade-in», без обгона. */
            const bool fade_running = (silence > 0U) && !tone_en &&
                                      g_fade.playing && g_fade.gain > 0.0;
            if (!fade_running) {
                g_silence_frames = (silence > I2S_FEED_CHUNK_FRAMES)
                                   ? (silence - I2S_FEED_CHUNK_FRAMES) : 0U;
            }
        }
        portEXIT_CRITICAL(&g_tone_lock);

        /* A timeout may accept only part of a block. Retry that suffix before
         * popping more PCM; dropping it would advance the stream's tempo.
         * Размер куска — feed_frames (частичное чтение кольца пишется
         * целиком, без хвоста нулей). */
        size_t offset = 0U;
        const size_t block_bytes = feed_frames * 2U * sizeof(int32_t);
        while (offset < block_bytes) {
            portENTER_CRITICAL(&g_tone_lock);
            const bool rate_changed = fs_hz != g_fs_hz;
            portEXIT_CRITICAL(&g_tone_lock);
            xSemaphoreTake(g_ring_lock, portMAX_DELAY);
            const bool stream_changed = block_generation != g_pcm_generation;
            xSemaphoreGive(g_ring_lock);
            if (rate_changed || stream_changed) {
                /* STOP / смена станции / перестройка Fs: хвост уже
                 * собранного PCM уходит в DMA с микро-фейд-аутом (вместо
                 * обрыва на полной амплитуде — первый поп-щелчок). Дальше
                 * гейт закрыт, и fade-out продолжит тишина. */
                if (offset < block_bytes && !tone_en) {
                    int32_t *const tail =
                        (int32_t *)((uint8_t *)block + offset);
                    const size_t tail_frames =
                        (block_bytes - offset) / (2U * sizeof(int32_t));
                    omnia_fade_scale_out(&g_fade, tail, tail_frames);
                    size_t tail_written = 0U;
                    xSemaphoreTake(g_i2s_lock, portMAX_DELAY);
                    (void)i2s_channel_write(g_tx_chan, (const uint8_t *)tail,
                                            block_bytes - offset, &tail_written,
                                            pdMS_TO_TICKS(100));
                    xSemaphoreGive(g_i2s_lock);
                    i2s_backlog_account(tail_written, fs_hz);
                }
                break; /* STOP/Fs/station switch invalidates pending PCM. */
            }
            size_t bytes_written = 0U;
            xSemaphoreTake(g_i2s_lock, portMAX_DELAY);
            (void)i2s_channel_write(g_tx_chan, (const uint8_t *)block + offset,
                                    block_bytes - offset, &bytes_written,
                                    pdMS_TO_TICKS(100));
            xSemaphoreGive(g_i2s_lock);
            offset += bytes_written;
            i2s_backlog_account(bytes_written, fs_hz);
            if (bytes_written == 0U) vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

esp_err_t omnia_audio_i2s_init(omnia_static_pools_t *pools, uint32_t initial_fs_hz)
{
    if (!pools || !pools->pcm_ring || pools->pcm_size < sizeof(int32_t) * 2U ||
        (initial_fs_hz != 44100U && initial_fs_hz != 48000U)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_pools || g_ring_lock || g_i2s_lock || g_tx_chan) return ESP_ERR_INVALID_STATE;

    SemaphoreHandle_t ring_lock = xSemaphoreCreateMutex();
    SemaphoreHandle_t i2s_lock = xSemaphoreCreateMutex();
    if (!ring_lock || !i2s_lock) {
        if (ring_lock) vSemaphoreDelete(ring_lock);
        if (i2s_lock) vSemaphoreDelete(i2s_lock);
        return ESP_ERR_NO_MEM;
    }
    /* Publish usable state only after both locks have been allocated. */
    g_pools = pools;
    g_fs_hz = initial_fs_hz;
    g_ring_lock = ring_lock;
    g_i2s_lock = i2s_lock;
    g_pcm_write_enabled = false;
    omnia_pcm_prebuffer_init(&g_pcm_prebuffer, initial_fs_hz);
    omnia_pcm_prebuffer_set_base_ms(&g_pcm_prebuffer, g_prebuffer_base_ms);
    omnia_fade_init(&g_fade, initial_fs_hz);
    g_i2s_backlog_bytes = 0;
    g_i2s_last_us = 0;

    /* Стабилизация 24/7: 13 дескрипторов по 512 стереофреймов (32-bit L+R)
     * = 52 КБ Internal DMA SRAM (~139-151 мс автономного запаса DMA при
     * окне «140-160 мс»): освобожденные ~28 КБ внутренней SRAM ушли стекам
     * задач и буферам, число дескрипторов выросло, чтобы короткие подачи
     * не съедали латентность. Раньше 8 × 1280 = 80 КБ держали дефицит
     * внутренней SRAM при избыточной автономности. */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
    chan_cfg.dma_desc_num  = OMNIA_DMA_DESC_COUNT;
    chan_cfg.dma_frame_num = OMNIA_DMA_FRAMES_PER_DESC;
    chan_cfg.auto_clear    = true;

    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &g_tx_chan, NULL));

    const i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(initial_fs_hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = OMNIA_ESP_I2S_BCK_GPIO,
            .ws   = OMNIA_ESP_I2S_WS_GPIO,
            .dout = OMNIA_ESP_I2S_DOUT_GPIO,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(g_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(g_tx_chan));

    /* Жёсткое правило живого эфира: фидер I2S на Core 1 с приоритетом
     * строго выше omnia_decode и httpd (configMAX_PRIORITIES - 2) — выходной
     * пул DMA добивается непрерывно, декодер не перехватывает у него Core 1. */
    if (xTaskCreatePinnedToCore(core1_i2s_feeder_task, "omnia_i2s_tx", 4096,
                                NULL, configMAX_PRIORITIES - 2, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "Не удалось создать задачу I2S TX");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "I2S0 Slave TX запущен на Core 1 (BCK=GPIO%d, WS=GPIO%d, DOUT=GPIO%d, DMA=%u КБ)",
             OMNIA_ESP_I2S_BCK_GPIO, OMNIA_ESP_I2S_WS_GPIO, OMNIA_ESP_I2S_DOUT_GPIO,
             (unsigned)((OMNIA_DMA_DESC_COUNT * OMNIA_DMA_FRAMES_PER_DESC * 8U) / 1024U));
    return ESP_OK;
}

/* Смена Fs: канал I2S живёт с инициализации и НЕ пересоздаётся на лету
 * (пересоздание рвало DMA). ESP32 здесь ведомый, частоту задаёт AT32: очищаем
 * старый PCM, обновляем шаг генератора и держим 100 мс нулей на границе перестройки. */
esp_err_t omnia_audio_set_sample_rate(uint32_t fs_hz)
{
    if (fs_hz != 44100U && fs_hz != 48000U) return ESP_ERR_INVALID_ARG;
    if (!g_tx_chan || !g_i2s_lock) return ESP_ERR_INVALID_STATE;

    portENTER_CRITICAL(&g_tone_lock);
    const bool changed = (g_fs_hz != fs_hz);
    if (changed) {
        g_fs_hz = fs_hz;
        g_tone_phase = 0.0f;
        g_silence_frames = (fs_hz * I2S_FS_SETTLE_MS) / 1000U;
    }
    portEXIT_CRITICAL(&g_tone_lock);

    if (changed) {
        /* Remove samples queued at the previous rate before accepting the new stream. */
        bool was_open = false;
        if (g_ring_lock && g_pools) {
            xSemaphoreTake(g_ring_lock, portMAX_DELAY);
            was_open = !g_pcm_prebuffer.buffering;
            g_pools->pcm_rd = g_pools->pcm_wr = 0U;
            g_pools->pcm_filled = 0U;
            ++g_pcm_generation;
            omnia_pcm_prebuffer_set_rate(&g_pcm_prebuffer, fs_hz);
            omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
            g_last_pcm_buffering = g_pcm_prebuffer.buffering;
            xSemaphoreGive(g_ring_lock);
            if (was_open) omnia_diag_event("гейт закрыт: смена Fs на %lu Гц",
                                           (unsigned long)fs_hz);
        }
        ESP_LOGI(TAG, "Fs=%lu Hz: буфер очищен, %u мс тишины в I2S",
                 (unsigned long)fs_hz, (unsigned)I2S_FS_SETTLE_MS);
    }
    return ESP_OK;
}

/* ── Телеметрия [DIAG] (omnia_diag.c): PCM-гейт и заполнение I2S DMA ─────── */

void omnia_audio_pcm_get_diag(omnia_audio_pcm_diag_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!g_ring_lock || !g_pools) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    out->buffering = g_pcm_prebuffer.buffering;
    out->target_ms = g_pcm_prebuffer.target_ms;
    out->underruns = g_pcm_prebuffer.underruns;
    const size_t frames = g_pools->pcm_filled / (2U * sizeof(int32_t));
    const uint32_t fs_hz = g_fs_hz; /* uint32-чтение, гонки нет по смыслу */
    out->fill_ms = (fs_hz > 0U)
        ? (uint32_t)(((uint64_t)frames * 1000U) / fs_hz) : 0U;
    xSemaphoreGive(g_ring_lock);
}

uint32_t omnia_audio_i2s_fill_ms(void)
{
    portENTER_CRITICAL(&g_tone_lock);
    const int64_t bytes = g_i2s_backlog_bytes;
    const uint32_t fs_hz = g_fs_hz;
    portEXIT_CRITICAL(&g_tone_lock);
    if (fs_hz == 0U || bytes <= 0) return 0U;
    return (uint32_t)((bytes * 1000) / ((int64_t)fs_hz * 8));
}

void omnia_audio_set_test_generator(bool enable, float freq_hz, float level_dbfs)
{
    const bool change_level = level_dbfs <= 0.0f && level_dbfs >= -120.0f;
    const float new_amp = change_level ? powf(10.0f, level_dbfs * 0.05f) : 0.0f;
    portENTER_CRITICAL(&g_tone_lock);
    if (freq_hz >= 20.0f && freq_hz <= 20000.0f) g_tone_freq_hz = freq_hz;
    if (change_level) g_tone_amp = new_amp;
    if (enable && !g_test_tone_en) {
        /* Первые 60 мс — нули: DMA и XSMT успевают выйти на режим до синуса. */
        g_tone_phase = 0.0f;
        g_silence_frames = (g_fs_hz * I2S_TONE_LEAD_MS) / 1000U;
    }
    g_test_tone_en = enable;
    portEXIT_CRITICAL(&g_tone_lock);
}
