/*
 * omnia_diag.c — задача телеметрии [DIAG] (250 мс) и события [DIAG-EVT].
 *
 * Правила памяти/безопасности:
 *  - задача omnia_diag (стек 4096 → PSRAM при ALWAYSINTERNAL=2048) НЕ
 *    трогает NVS/flash: только чтение флага, счётчиков и ESP_LOGI;
 *  - NVS только в omnia_diag_set_enabled() (httpd-задача) и
 *    omnia_diag_start() (app_main);
 *  - общий стейт NET/DEC под коротким spinlock (s_diag_mux), строка
 *    собирается и печатается УЖЕ вне критической секции.
 */
#include "omnia_diag.h"

#include <stdarg.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "omnia_esp32.h"

static const char *TAG = "DIAG";

#define DIAG_NVS_NS     "omnia_cfg"
#define DIAG_NVS_KEY    "diag_uart"
#define DIAG_PERIOD_MS  250U
#define DIAG_EVT_CAP    160U
#define DIAG_STACK_BYTES 4096U

static volatile bool s_diag_on;
static bool s_diag_started;
static TaskHandle_t s_diag_task_handle;
static portMUX_TYPE s_diag_mux = portMUX_INITIALIZER_UNLOCKED;

/* NET: пуш из HTTP-задачи радио (omnia_diag_net_update, ~4 Гц). */
static uint32_t s_net_used;
static uint32_t s_net_total;
static uint32_t s_net_rate;
static const char *s_net_state = "—";

/* DEC: пуш из задачи декодера после каждого кадра; окно сбрасывается
 * при каждой печати [DIAG]. */
static char s_dec_codec[12] = "—";
static uint64_t s_dec_sum_us;
static uint32_t s_dec_max_us;
static uint32_t s_dec_frames;

static void diag_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(DIAG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t saved = 0;
        if (nvs_get_u8(h, DIAG_NVS_KEY, &saved) == ESP_OK) {
            s_diag_on = (saved != 0U);
        }
        nvs_close(h);
    }
}

bool omnia_diag_enabled(void)
{
    return s_diag_on;
}

void omnia_diag_set_enabled(bool on)
{
    s_diag_on = on;
    nvs_handle_t h;
    if (nvs_open(DIAG_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u8(h, DIAG_NVS_KEY, on ? 1U : 0U) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
    if (on && s_diag_task_handle) {
        xTaskNotifyGive(s_diag_task_handle); /* первый [DIAG] без задержки */
    }
}

void omnia_diag_event(const char *fmt, ...)
{
    if (!s_diag_on || !fmt) return;
    char msg[DIAG_EVT_CAP];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "[DIAG-EVT] %s", msg);
}

void omnia_diag_net_update(uint32_t used_bytes, uint32_t total_bytes,
                           uint32_t rate_bytes_s, const char *state)
{
    if (!s_diag_on) return;
    portENTER_CRITICAL(&s_diag_mux);
    s_net_used = used_bytes;
    s_net_total = total_bytes;
    s_net_rate = rate_bytes_s;
    if (state && state[0]) s_net_state = state;
    portEXIT_CRITICAL(&s_diag_mux);
}

void omnia_diag_dec_frame(const char *codec, uint32_t duration_us)
{
    if (!s_diag_on) return;
    portENTER_CRITICAL(&s_diag_mux);
    if (codec && codec[0]) {
        size_t i = 0;
        for (; i + 1U < sizeof(s_dec_codec) && codec[i]; ++i) {
            s_dec_codec[i] = codec[i];
        }
        s_dec_codec[i] = '\0';
    }
    s_dec_sum_us += duration_us;
    if (duration_us > s_dec_max_us) s_dec_max_us = duration_us;
    ++s_dec_frames;
    portEXIT_CRITICAL(&s_diag_mux);
}

void omnia_diag_dec_reset(void)
{
    if (!s_diag_on) return;
    portENTER_CRITICAL(&s_diag_mux);
    /* «—» (em-dash, UTF-8) — тот же плейсхолдер, что по умолчанию. */
    s_dec_codec[0] = '\xe2';
    s_dec_codec[1] = '\x80';
    s_dec_codec[2] = '\x94';
    s_dec_codec[3] = '\0';
    s_dec_sum_us = 0U;
    s_dec_max_us = 0U;
    s_dec_frames = 0U;
    portEXIT_CRITICAL(&s_diag_mux);
}

/* Собирает снапшот всех звеньев тракта и печатает одну строку [DIAG]. */
static void diag_print_line(void)
{
    omnia_diag_snapshot_t s;
    memset(&s, 0, sizeof(s));

    /* 1. Критическая секция — только копирование и сброс окна DEC/NET. */
    char codec[12];
    uint64_t dec_sum;
    uint32_t dec_max, dec_frames, net_used, net_total, net_rate;
    const char *net_state;
    portENTER_CRITICAL(&s_diag_mux);
    memcpy(codec, s_dec_codec, sizeof(codec));
    dec_sum = s_dec_sum_us;
    dec_max = s_dec_max_us;
    dec_frames = s_dec_frames;
    s_dec_sum_us = 0;
    s_dec_max_us = 0;
    s_dec_frames = 0;
    net_used = s_net_used;
    net_total = s_net_total;
    net_rate = s_net_rate;
    net_state = s_net_state;
    portEXIT_CRITICAL(&s_diag_mux);

    /* 2. Общие звенья (мьютекс/счётчики кучи) — уже вне spinlock. */
    omnia_audio_pcm_diag_t pcm;
    omnia_audio_pcm_get_diag(&pcm);

    s.net_used_kb = net_used / 1024U;
    s.net_pct = (net_total > 0U)
        ? (uint32_t)(((uint64_t)net_used * 100U) / net_total) : 0U;
    s.net_rate_kbs = net_rate / 1024U;
    s.net_state = net_state;
    s.dec_codec = codec;
    s.dec_avg_us = (dec_frames > 0U) ? (uint32_t)(dec_sum / dec_frames) : 0U;
    s.dec_max_us = dec_max;
    s.dec_frames = dec_frames;
    s.pcm_fill_ms = pcm.fill_ms;
    s.pcm_target_ms = pcm.target_ms;
    s.pcm_gate = pcm.buffering ? "REBUF" : "OPEN";
    s.pcm_underruns = pcm.underruns;
    s.i2s_dma_ms = omnia_audio_i2s_fill_ms();
    s.internal_kb = (uint32_t)(heap_caps_get_free_size(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U);
    s.dma_kb = (uint32_t)(heap_caps_get_free_size(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024U);

    char line[256];
    (void)omnia_diag_format_line(&s, line, sizeof(line));
    ESP_LOGI(TAG, "%s", line);
}

static void diag_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_diag_on) {
            /* Выключен: спим до тумблера (notify) или до секунды-тики. */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        const int64_t t0 = esp_timer_get_time();
        diag_print_line();
        int64_t sleep_us = (int64_t)DIAG_PERIOD_MS * 1000 -
                           (esp_timer_get_time() - t0);
        if (sleep_us < 1000) sleep_us = 1000;
        if (sleep_us > (int64_t)DIAG_PERIOD_MS * 1000) {
            sleep_us = (int64_t)DIAG_PERIOD_MS * 1000;
        }
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((uint32_t)(sleep_us / 1000)));
    }
}

void omnia_diag_start(void)
{
    if (s_diag_started) return;
    diag_load_nvs(); /* app_main: внутренний стек, NVS разрешён */
    if (xTaskCreate(diag_task, "omnia_diag", DIAG_STACK_BYTES, NULL, 2,
                    &s_diag_task_handle) != pdPASS) {
        ESP_LOGW(TAG, "задача [DIAG] не создана — телеметрия выключена");
        return;
    }
    s_diag_started = true;
    ESP_LOGI(TAG, "телеметрия [DIAG] готова: %s (шаг %u мс), события [DIAG-EVT] %s",
             s_diag_on ? "включена" : "выключена",
             (unsigned)DIAG_PERIOD_MS,
             s_diag_on ? "активны" : "ждут тумблера");
}
