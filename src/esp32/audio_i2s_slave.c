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
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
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
static uint32_t              g_prebuffer_base_ms = OMNIA_PCM_PREBUFFER_DEFAULT_MS;
static bool                  g_pcm_write_enabled;
static uint32_t              g_pcm_generation; /* protected by g_ring_lock */

#define I2S_FS_SETTLE_MS   100U   /* тишина в I2S, пока AT32 перестраивает частоту */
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

static size_t pcm_ring_pop(int32_t *dst_lr, size_t max_frames, uint32_t *generation)
{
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
    if (!omnia_pcm_prebuffer_try_start(&g_pcm_prebuffer, avail_frames)) {
        xSemaphoreGive(g_ring_lock);
        return 0U;
    }

    if (avail_frames < max_frames) {
        /* Never splice a short PCM tail into a DMA block of silence: that
         * produces an audible tempo/phase hiccup. Preserve every queued frame,
         * send a complete silent block, and resume only at the raised threshold. */
        /* Стабилизация 24/7 («пулемёт» 23 мс убран): короткое чтение —
         * микро-задержка шины MSPI (Flash/PSRAM), пока в PSRAM-кольце ХОТЬ
         * ЧТО-ТО есть. Гейт закрывается только при РЕАЛЬНОМ опустошении
         * (avail_frames == 0): тогда note_underrun включает полную
         * перебуферизацию (плавная восстановительная цель 600–700 мс
         * полноценной подушки) — и до неё гейт молчит, без чередования
         * «зырь-зырь» по 23 мс. used_frames > 0 при закрытом гейте
         * сюда не попадает: try_start его не пустит. */
        if (avail_frames > 0U) {
            xSemaphoreGive(g_ring_lock);
            return 0U;
        }
        omnia_pcm_prebuffer_note_underrun(&g_pcm_prebuffer);
        xSemaphoreGive(g_ring_lock);
        return 0U;
    }
    const size_t to_read = max_frames;
    omnia_pcm_prebuffer_note_success(&g_pcm_prebuffer, to_read);
    /* Вся обёрточная математика чтения — в omnia_pcm_ring_read: единый
     * источник used/free для записи и чтения (живой тест дефекта «счётчик
     * кольца переполняется»: разбор wrap-around обязан быть одним куском). */
    const size_t got = omnia_pcm_ring_read(g_pools->pcm_ring, g_pools->pcm_size,
                                           &g_pools->pcm_rd, &g_pools->pcm_filled,
                                           dst_lr, to_read);
    xSemaphoreGive(g_ring_lock);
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
    g_pools->pcm_rd = g_pools->pcm_wr = 0U;
    g_pools->pcm_filled = 0U;
    ++g_pcm_generation;
    omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
    xSemaphoreGive(g_ring_lock);
}

void omnia_audio_pcm_stream_reset(bool accept_writes)
{
    if (!g_pools || !g_pools->pcm_ring || !g_ring_lock) return;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    g_pools->pcm_rd = g_pools->pcm_wr = 0U;
    g_pools->pcm_filled = 0U;
    ++g_pcm_generation;
    g_pcm_write_enabled = accept_writes;
    omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
    xSemaphoreGive(g_ring_lock);
}

bool omnia_audio_pcm_is_buffering(void)
{
    if (!g_ring_lock || !g_pools) return true;
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    const bool buffering = g_pcm_prebuffer.buffering;
    xSemaphoreGive(g_ring_lock);
    return buffering;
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

void omnia_audio_set_prebuffer_ms(uint32_t ms)
{
    const uint32_t clamped = omnia_pcm_prebuffer_clamp_ms(ms);
    if (!g_ring_lock) {
        g_prebuffer_base_ms = clamped;
        return;
    }
    xSemaphoreTake(g_ring_lock, portMAX_DELAY);
    g_prebuffer_base_ms = clamped;
    omnia_pcm_prebuffer_set_base_ms(&g_pcm_prebuffer, clamped);
    xSemaphoreGive(g_ring_lock);
    ESP_LOGI(TAG, "Сетевой буфер PCM: целевой порог %lu мс (быстрый старт %u мс)",
             (unsigned long)clamped, (unsigned)OMNIA_PCM_PREBUFFER_START_MS);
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
        if (!tone_en) {
            if (silence > 0U) {
                /* Keep the entire feeder block silent during Fs settling; do
                 * not consume or splice new-rate PCM into the tail of this block. */
                memset(block, 0, I2S_FEED_CHUNK_FRAMES * 2U * sizeof(int32_t));
            } else {
                const size_t got = pcm_ring_pop(block, I2S_FEED_CHUNK_FRAMES, &block_generation);
                if (got < I2S_FEED_CHUNK_FRAMES) {
                    memset(&block[got * 2U], 0,
                           (I2S_FEED_CHUNK_FRAMES - got) * 2U * sizeof(int32_t));
                }
            }
        } else {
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
            g_silence_frames = (silence > I2S_FEED_CHUNK_FRAMES)
                               ? (silence - I2S_FEED_CHUNK_FRAMES) : 0U;
        }
        portEXIT_CRITICAL(&g_tone_lock);

        /* A timeout may accept only part of a block. Retry that suffix before
         * popping more PCM; dropping it would advance the stream's tempo. */
        size_t offset = 0U;
        const size_t block_bytes = I2S_FEED_CHUNK_FRAMES * 2U * sizeof(int32_t);
        while (offset < block_bytes) {
            portENTER_CRITICAL(&g_tone_lock);
            const bool rate_changed = fs_hz != g_fs_hz;
            portEXIT_CRITICAL(&g_tone_lock);
            xSemaphoreTake(g_ring_lock, portMAX_DELAY);
            const bool stream_changed = block_generation != g_pcm_generation;
            xSemaphoreGive(g_ring_lock);
            if (rate_changed || stream_changed) break; /* STOP/Fs/station switch invalidates pending PCM. */
            size_t bytes_written = 0U;
            xSemaphoreTake(g_i2s_lock, portMAX_DELAY);
            (void)i2s_channel_write(g_tx_chan, (const uint8_t *)block + offset,
                                    block_bytes - offset, &bytes_written,
                                    pdMS_TO_TICKS(100));
            xSemaphoreGive(g_i2s_lock);
            offset += bytes_written;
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

    /* Жёстко закрепляем задачу отдачи аудио за Core 1 с высоким приоритетом 22 */
    if (xTaskCreatePinnedToCore(core1_i2s_feeder_task, "omnia_i2s_tx", 4096, NULL, 22, NULL, 1) != pdPASS) {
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
        if (g_ring_lock && g_pools) {
            xSemaphoreTake(g_ring_lock, portMAX_DELAY);
            g_pools->pcm_rd = g_pools->pcm_wr = 0U;
            g_pools->pcm_filled = 0U;
            ++g_pcm_generation;
            omnia_pcm_prebuffer_set_rate(&g_pcm_prebuffer, fs_hz);
            omnia_pcm_prebuffer_reset(&g_pcm_prebuffer);
            xSemaphoreGive(g_ring_lock);
        }
        ESP_LOGI(TAG, "Fs=%lu Hz: буфер очищен, %u мс тишины в I2S",
                 (unsigned long)fs_hz, (unsigned)I2S_FS_SETTLE_MS);
    }
    return ESP_OK;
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
