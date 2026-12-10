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

/* Критическая секция портируется на многоядерный ESP32-S3: taskENTER_CRITICAL
 * здесь требует portMUX_TYPE (в отличие от одноядерного FreeRTOS). */
static portMUX_TYPE s_start_mux = portMUX_INITIALIZER_UNLOCKED;
static bool     s_running;
/* «Захват» на время старта: между решением запустить и фактическим стартом
 * (5 команд AT32) UI не должен запустить второй тон. */
static volatile bool s_starting;
static int64_t  s_deadline_us;
static float    s_freq_hz = OMNIA_TONE_DEFAULT_HZ;
static float    s_dbfs    = OMNIA_TONE_DEFAULT_DBFS;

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
    return s_running || s_starting;
}

uint32_t omnia_tone_remaining_s(void)
{
    if (!s_running) return 0U;
    const int64_t left = s_deadline_us - esp_timer_get_time();
    return (left > 0) ? (uint32_t)(left / 1000000LL) : 0U;
}

esp_err_t omnia_tone_stop(void)
{
    /* Генератор гасим первым: даже если AT32 не ответит, звук уже не идёт. */
    omnia_audio_set_test_generator(false, s_freq_hz, s_dbfs);

    const omnia_cmd_mute_t mute = { .ramp_ms = 50U, .hard_xsmt = 1U };
    const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute), 80U);

    s_running = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MUTE не подтверждён (%s): отключите питание, XSMT мог остаться включённым",
                 esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Тон остановлен, AT32 подтвердил MUTE");
    }
    return err;
}

omnia_tone_err_t omnia_tone_start(float freq_hz, float level_dbfs, uint8_t seconds)
{
    /* Атомарный захват: только один старт одновременно (httpd + консоль). */
    taskENTER_CRITICAL(&s_start_mux);
    const bool busy = s_running || s_starting;
    if (!busy) {
        s_starting = true;
    }
    taskEXIT_CRITICAL(&s_start_mux);
    if (busy) {
        return OMNIA_TONE_ERR_ALREADY_RUNNING;
    }
    if (!(freq_hz >= 20.0f && freq_hz <= 20000.0f) ||       /* !(a&&b) ловит NaN */
        !(level_dbfs >= -96.0f && level_dbfs <= -1.0f) ||
        seconds < OMNIA_TONE_MIN_SECONDS || seconds > OMNIA_TONE_MAX_SECONDS) {
        s_starting = false;
        return OMNIA_TONE_ERR_BAD_ARG;
    }

    omnia_at32_status_t st;
    if (!omnia_at32_get_recent_status(&st, TONE_STATUS_MAX_AGE_MS) ||
        st.amp_pwr_enabled || st.dc_fault_tripped) {
        /* Проверка статуса не заменяет физическое отключение K2 и динамиков. */
        ESP_LOGE(TAG, "Тон запрещён: нет свежего статуса AT32, включён K2 или DC-авария");
        s_starting = false;
        return OMNIA_TONE_ERR_UNSAFE;
    }

    s_freq_hz = freq_hz;
    s_dbfs    = level_dbfs;

    const omnia_cmd_mute_t mute   = { .ramp_ms = 50U, .hard_xsmt = 1U };
    const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
    const omnia_bypass_mask_t bypass = {
        .active_mask = OMNIA_DSP_ALL_BYPASSED, .ramp_ms = 35U,
    };

    esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute), 80U);
    if (err == ESP_OK) {
        err = omnia_at32_send_cmd_sync(OMNIA_CMD_SET_BYPASS_MASK, &bypass,
                                       sizeof(bypass), 80U);
    }
    if (err == ESP_OK) err = omnia_at32_set_input_source(OMNIA_SRC_ESP32_I2S);
    /* I2S has been running from boot, but explicitly prime its DMA queue with
     * silence before enabling the -12 dBFS generator or opening DAC XSMT. */
    if (err == ESP_OK) err = omnia_audio_i2s_prime_zeros();
    if (err == ESP_OK) {
        omnia_audio_set_test_generator(true, s_freq_hz, s_dbfs);
        err = omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, &unmute, sizeof(unmute), 80U);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Старт тона не подтверждён (%s); глушим тракт", esp_err_to_name(err));
        (void)omnia_tone_stop();
        s_starting = false;
        return OMNIA_TONE_ERR_LINK;
    }

    s_running      = true;
    s_starting     = false;
    s_deadline_us  = esp_timer_get_time() + (int64_t)seconds * 1000000;
    ESP_LOGW(TAG, "ТОН %.0f Гц, %u с (%.0f dBFS). Только стенд без усилителя!",
             (double)s_freq_hz, (unsigned)seconds, (double)s_dbfs);
    return OMNIA_TONE_OK;
}

void omnia_tone_poll(void)
{
    if (!s_running) {
        return;
    }

    const int64_t now = esp_timer_get_time();
    /* PING здесь БОЛЬШЕ НЕ ШЛЁМ: keepalive переехал в at32_bridge.c и работает
     * всегда, а не только при активном тоне. Два независимых источника PING
     * давали бы лишний трафик и гонку за g_tx_mutex. */

    omnia_at32_status_t st;
    if (now >= s_deadline_us ||
        !omnia_at32_get_recent_status(&st, TONE_STATUS_MAX_AGE_MS) ||
        st.amp_pwr_enabled || st.dc_fault_tripped) {
        (void)omnia_tone_stop();
    }
}
