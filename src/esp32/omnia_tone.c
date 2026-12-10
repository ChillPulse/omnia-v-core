/**
 * @file    omnia_tone.c
 * @brief   Стендовый тон: единственная реализация для консоли и Web-UI.
 */

#include "omnia_tone.h"

#include <math.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "omnia_esp32.h"
#include "omnia_protocol.h"

static const char *TAG = "omnia_tone";

#define TONE_STATUS_MAX_AGE_MS 2500U     /* та же граница, что у UI «offline» */
#define TONE_CMD_TIMEOUT_MS    250U
#define TONE_UNMUTE_WAIT_MS    500U

/* Критическая секция портируется на многоядерный ESP32-S3: taskENTER_CRITICAL
 * здесь требует portMUX_TYPE (в отличие от одноядерного FreeRTOS). */
static portMUX_TYPE s_start_mux = portMUX_INITIALIZER_UNLOCKED;
static bool     s_running;
static bool     s_starting;
static bool     s_stopping;
static uint8_t  s_pending_seconds;
static int64_t  s_deadline_us;
static float    s_freq_hz = OMNIA_TONE_DEFAULT_HZ;
static float    s_dbfs    = OMNIA_TONE_DEFAULT_DBFS;

static void release_start_claim(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    s_starting = false;
    s_pending_seconds = 0U;
    taskEXIT_CRITICAL(&s_start_mux);
}

const char *omnia_tone_err_name(omnia_tone_err_t err)
{
    switch (err) {
    case OMNIA_TONE_OK:                  return "OK";
    case OMNIA_TONE_ERR_ALREADY_RUNNING: return "ALREADY_RUNNING";
    case OMNIA_TONE_ERR_UNSAFE:          return "UNSAFE";
    case OMNIA_TONE_ERR_BAD_ARG:         return "BAD_ARG";
    case OMNIA_TONE_ERR_LINK:            return "LINK";
    }
    return "UNKNOWN";
}

bool omnia_tone_is_running(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool running = s_running;
    taskEXIT_CRITICAL(&s_start_mux);
    return running;
}

bool omnia_tone_is_starting(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool starting = s_starting;
    taskEXIT_CRITICAL(&s_start_mux);
    return starting;
}

bool omnia_tone_is_stopping(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool stopping = s_stopping;
    taskEXIT_CRITICAL(&s_start_mux);
    return stopping;
}

bool omnia_tone_is_busy(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool busy = s_running || s_starting || s_stopping;
    taskEXIT_CRITICAL(&s_start_mux);
    return busy;
}

uint32_t omnia_tone_remaining_s(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool running = s_running;
    const bool starting = s_starting;
    const uint8_t pending_seconds = s_pending_seconds;
    const int64_t deadline_us = s_deadline_us;
    taskEXIT_CRITICAL(&s_start_mux);

    if (starting) return pending_seconds;
    if (!running) return 0U;
    const int64_t left = deadline_us - esp_timer_get_time();
    /* Ceiling keeps a live tone from displaying 0 for its final second. */
    return (left > 0) ? (uint32_t)((left + 999999LL) / 1000000LL) : 0U;
}

esp_err_t omnia_tone_stop(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    if (s_starting) {
        taskEXIT_CRITICAL(&s_start_mux);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_stopping) {
        taskEXIT_CRITICAL(&s_start_mux);
        return ESP_OK;
    }
    s_stopping = true;
    s_running = false;  /* UI can clear the active state as stop begins. */
    taskEXIT_CRITICAL(&s_start_mux);

    /* Генератор гасим первым: даже если AT32 не ответит, звук уже не идёт. */
    omnia_audio_set_test_generator(false, s_freq_hz, s_dbfs);

    const omnia_cmd_mute_t mute = { .ramp_ms = 50U, .hard_xsmt = 1U };
    const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute),
                                                   TONE_CMD_TIMEOUT_MS);

    taskENTER_CRITICAL(&s_start_mux);
    s_stopping = false;
    s_pending_seconds = 0U;
    taskEXIT_CRITICAL(&s_start_mux);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MUTE не подтверждён (%s): отключите питание, XSMT мог остаться включённым",
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Тон остановлен, AT32 подтвердил MUTE");
    }
    return err;
}

static bool ensure_at32_unmuted(const omnia_cmd_mute_t *unmute)
{
    for (uint8_t attempt = 0U; attempt < 2U; ++attempt) {
        const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, unmute,
                                                        sizeof(*unmute), TONE_CMD_TIMEOUT_MS);
        if (err != ESP_OK) return false;

        for (uint32_t waited = 0U; waited < TONE_UNMUTE_WAIT_MS; waited += 10U) {
            omnia_at32_status_t st;
            if (omnia_at32_get_recent_status(&st, TONE_STATUS_MAX_AGE_MS) && !st.muted) {
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(10U));
        }
    }
    return false;
}

omnia_tone_err_t omnia_tone_start(float freq_hz, float level_dbfs, uint8_t seconds)
{
    /* Атомарный захват: только один старт одновременно (httpd + консоль). */
    taskENTER_CRITICAL(&s_start_mux);
    const bool busy = s_running || s_starting || s_stopping;
    if (!busy) {
        s_starting = true;
        s_pending_seconds = seconds;
    }
    taskEXIT_CRITICAL(&s_start_mux);
    if (busy) {
        return OMNIA_TONE_ERR_ALREADY_RUNNING;
    }
    if (!(freq_hz >= 20.0f && freq_hz <= 20000.0f) ||       /* !(a&&b) ловит NaN */
        !(level_dbfs >= -96.0f && level_dbfs <= -1.0f) ||
        seconds < OMNIA_TONE_MIN_SECONDS || seconds > OMNIA_TONE_MAX_SECONDS) {
        release_start_claim();
        return OMNIA_TONE_ERR_BAD_ARG;
    }

    omnia_at32_status_t st;
    if (!omnia_at32_get_recent_status(&st, TONE_STATUS_MAX_AGE_MS) ||
        st.amp_pwr_enabled || st.dc_fault_tripped) {
        /* Проверка статуса не заменяет физическое отключение K2 и динамиков. */
        ESP_LOGE(TAG, "Тон запрещён: нет свежего статуса AT32, включён K2 или DC-авария");
        release_start_claim();
        return OMNIA_TONE_ERR_UNSAFE;
    }

    s_freq_hz = freq_hz;
    s_dbfs    = level_dbfs;

    const omnia_cmd_mute_t mute   = { .ramp_ms = 50U, .hard_xsmt = 1U };
    const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
    const omnia_bypass_mask_t bypass = {
        .active_mask = OMNIA_DSP_ALL_BYPASSED, .ramp_ms = 35U,
    };

    esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute),
                                             TONE_CMD_TIMEOUT_MS);
    if (err == ESP_OK) {
        err = omnia_at32_send_cmd_sync(OMNIA_CMD_SET_BYPASS_MASK, &bypass,
                                       sizeof(bypass), TONE_CMD_TIMEOUT_MS);
    }
    if (err == ESP_OK) err = omnia_at32_set_input_source(OMNIA_SRC_ESP32_I2S);
    /* I2S has been running from boot, but explicitly prime its DMA queue with
     * silence before enabling the -12 dBFS generator or opening DAC XSMT. */
    if (err == ESP_OK) err = omnia_audio_i2s_prime_zeros();
    if (err == ESP_OK) {
        omnia_audio_set_test_generator(true, s_freq_hz, s_dbfs);
        if (!ensure_at32_unmuted(&unmute)) err = ESP_ERR_TIMEOUT;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Старт тона не подтверждён (%s); глушим тракт", esp_err_to_name(err));
        omnia_audio_set_test_generator(false, s_freq_hz, s_dbfs);
        release_start_claim();
        (void)omnia_tone_stop();
        return OMNIA_TONE_ERR_LINK;
    }

    taskENTER_CRITICAL(&s_start_mux);
    s_running = true;
    s_starting = false;
    s_pending_seconds = 0U;
    s_deadline_us = esp_timer_get_time() + (int64_t)seconds * 1000000;
    taskEXIT_CRITICAL(&s_start_mux);
    ESP_LOGW(TAG, "ТОН %.0f Гц, %u с (%.0f dBFS). Только стенд без усилителя!",
             (double)s_freq_hz, (unsigned)seconds, (double)s_dbfs);
    return OMNIA_TONE_OK;
}

void omnia_tone_poll(void)
{
    taskENTER_CRITICAL(&s_start_mux);
    const bool running = s_running;
    const int64_t deadline_us = s_deadline_us;
    taskEXIT_CRITICAL(&s_start_mux);
    if (!running) return;

    const int64_t now = esp_timer_get_time();
    /* PING здесь БОЛЬШЕ НЕ ШЛЁМ: keepalive переехал в at32_bridge.c и работает
     * всегда, а не только при активном тоне. Два независимых источника PING
     * давали бы лишний трафик и гонку за g_tx_mutex. */

    omnia_at32_status_t st;
    if (now >= deadline_us ||
        !omnia_at32_get_recent_status(&st, TONE_STATUS_MAX_AGE_MS) ||
        st.amp_pwr_enabled || st.dc_fault_tripped) {
        (void)omnia_tone_stop();
    }
}
