/**
 * @file    at32_bridge.c
 * @brief   Драйвер мастера протокола OMNIA v2 (ESP32-S3 UART1 GPIO7/8 @ 921600 бод):
 *          ACK и до 3 попыток при тайм-ауте/ошибке CRC; доставка не гарантирована,
 *          экспериментальную смену Fs и приём телеметрии VU / VBUS от AT32F403.
 */

#include "omnia_esp32.h"
#include "omnia_bridge_protocol.h"
#include <string.h>
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "omnia_at32_link";

#define BRIDGE_UART_PORT        UART_NUM_1
#define BRIDGE_RX_BUF_SIZE      2048
#define BRIDGE_TX_BUF_SIZE      1024
#define BRIDGE_MAX_RETRIES      3
/* Громкость: AT32 отвечает ACK сразу после смены цели (сам слив идёт в ISR),
 * поэтому ответ приходит за единицы миллисекунд. */
#define BRIDGE_VOLUME_TIMEOUT_MS 60U
#define BRIDGE_RX_PARTIAL_TIMEOUT_MS 250U /* experimental; processing gap */
/* Keepalive. AT32 глушит тракт, если 3 с не видел НИ ОДНОГО кадра от ESP32
 * (uart_link.c: OMNIA_UART_WATCHDOG_TIMEOUT_MS 3000). Раньше PING слал только
 * omnia_tone — и при обычном стриминге (вход «Стример») тишина в UART длилась
 * дольше 3 с: звук пропадал и возвращался рывками.
 * 700 мс — с запасом: даже пара потерянных PING не доходят до порога. */
#define BRIDGE_KEEPALIVE_MS     700U
#define BRIDGE_KEEPALIVE_TIMEOUT_MS 150U   /* PING не критичен: не ждём долго */

static SemaphoreHandle_t     g_tx_mutex       = NULL;
static SemaphoreHandle_t     g_reply_sem      = NULL;
static SemaphoreHandle_t     g_state_lock     = NULL;

static uint8_t               g_seq_counter    = 1U;
/* g_transaction and the reply signal are protected by g_state_lock.
 * g_tx_mutex permits only one sender/query operation at a time. */
static omnia_bridge_transaction_t g_transaction;
static omnia_at32_status_t     g_cached_status;
static bool                    g_status_mclk_known = false; /* AT32 >= 2.4.9 присылает mclk_en */
static int64_t                 g_status_rx_us = 0;
static omnia_signal_meters_t   g_cached_meters;
static omnia_bt_meta_evt_t     g_cached_bt_meta;
static uint8_t                 g_prev_vbus      = 0xFFU;
static omnia_vbus_event_cb_t   g_vbus_cb        = NULL;
static TaskHandle_t            g_keepalive_task = NULL;
static volatile bool           g_keepalive_run  = false;
/* Признак «сейчас идёт команда»: пока он взведён, keepalive молчит, чтобы не
 * занимать g_tx_mutex и не задерживать ответ на действие пользователя. */
static volatile bool           g_cmd_in_flight  = false;

/* Сохраняемая в NVS настройка включаемой Триггер-функции звуковой карты USB-DAC */
static omnia_usb_trigger_cfg_t g_usb_trig_cfg = {
    .enable_auto_switch   = 0U,     /* По умолчанию ВЫКЛ до проверки на стенде */
    .wake_from_standby    = 1U,     /* Пробуждать стример при подаче +5V от ТВ-приставки / ПК    */
    .auto_return_prev_src = 1U,     /* Автовозврат на предыдущий вход при выключении ТВ-бокса    */
    .prefer_vbus_pin      = 1U,     /* Детектор пина PB9 VBUS_DET (+ резерв по пакетам USB SOF)  */
    .debounce_on_ms       = 150U,
    .debounce_off_ms      = 800U
};

/* Сохраняемые в NVS настройки Сервисного меню для реле питания УМЗЧ (PB2) и Mute TPA3116/3221 (PB4) */
static bool g_amp_cfg_saved = false;
static omnia_amp_ctrl_cfg_t g_amp_ctrl_cfg = {
    .mute_pin_mode        = (uint8_t)OMNIA_AMP_MUTE_ACTIVE_LOW_PP, /* PB4: 0=Act-LOW PP, 1=Act-LOW OD, 2=Act-HIGH PP */
    .amp_pwr_active_high  = 1U,     /* PB2: 1 = HIGH включает реле питания УМЗЧ (VT2 NPN / SSR) */
    .amp_pwr_auto_standby = 1U,     /* 1 = обесточивать БП УМЗЧ при уходе стримера в Standby    */
    .reserved             = 0U,
    .warmup_delay_ms      = 500U,   /* 500 мс прогрев БП УМЗЧ при зажатом Mute до открытия PB4  */
    .mute_to_pwr_off_ms   = 80U     /* 80 мс удержания Mute перед снятием питания с БП УМЗЧ     */
};

static void nvs_load_hw_service_cfgs(void)
{
    nvs_handle_t h;
    if (nvs_open("omnia_cfg", NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(g_usb_trig_cfg);
        (void)nvs_get_blob(h, "usb_trig", &g_usb_trig_cfg, &sz);
        size_t asz = sizeof(g_amp_ctrl_cfg);
        g_amp_cfg_saved = (nvs_get_blob(h, "amp_cfg", &g_amp_ctrl_cfg, &asz) == ESP_OK && asz == sizeof(g_amp_ctrl_cfg));
        nvs_close(h);
    }
}

static void nvs_save_usb_trigger_cfg(const omnia_usb_trigger_cfg_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open("omnia_cfg", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, "usb_trig", cfg, sizeof(*cfg)) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
}

static esp_err_t nvs_save_amp_ctrl_cfg(const omnia_amp_ctrl_cfg_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("omnia_cfg", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, "amp_cfg", cfg, sizeof(*cfg));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Хук «состояние изменилось» для Web-UI. Слабый символ: at32_bridge не тянет
 * web-слой, а хост-тесты моста собираются без него. */
__attribute__((weak)) void omnia_ws_notify(void);

static void on_status_updated(void)
{
    if (omnia_ws_notify) {
        omnia_ws_notify();
    }
}

static void handle_at32_frame(const omnia_frame_hdr_t *hdr, const uint8_t *payload)
{
    const uint8_t flags = OMNIA_GET_FLAGS(hdr->ver_flags);

    if (hdr->cmd == OMNIA_EVT_ACK_NACK || hdr->cmd == OMNIA_EVT_SYS_INFO) {
        xSemaphoreTake(g_state_lock, portMAX_DELAY);
        if (omnia_bridge_accept(&g_transaction, hdr, payload)) {
            /* Give while locked: cancellation/drain cannot race a late give.
             * xSemaphoreGive does not wait; no UART call while holding lock. */
            xSemaphoreGive(g_reply_sem);
        }
        xSemaphoreGive(g_state_lock);
        return;
    }

    if (hdr->cmd == OMNIA_EVT_STATUS && flags == 0U &&
        omnia_at32_status_len_is_compatible(hdr->payload_len)) {
        omnia_at32_status_t st;
        bool mclk_known = false;
        (void)omnia_at32_status_from_wire(payload, hdr->payload_len, &st, &mclk_known);
        /* I2S is a slave and follows AT32's clocks; the local tone oscillator
         * must use that same current Fs for its phase increment. */
        const esp_err_t fs_err = omnia_audio_set_sample_rate(st.sample_rate_hz);
        if (fs_err != ESP_OK && fs_err != ESP_ERR_INVALID_ARG) {
            ESP_LOGE(TAG, "Синхронизация Fs I2S TX не удалась: %s", esp_err_to_name(fs_err));
        }

        xSemaphoreTake(g_state_lock, portMAX_DELAY);
        g_cached_status = st;
        g_status_mclk_known = mclk_known;
        g_status_rx_us = esp_timer_get_time();
        xSemaphoreGive(g_state_lock);

        /* Свежий статус — повод отправить его в WebSocket. Хук только взводит
         * флаг: сокеты трогает задача HTTP-сервера, не UART-поток. */
        on_status_updated();

        if (st.usb_vbus_detected != g_prev_vbus) {
            g_prev_vbus = st.usb_vbus_detected;
            ESP_LOGI(TAG, "Детектор входа USB-DAC: vbus=%u, активен USB-DAC=%u",
                     st.usb_vbus_detected, st.usb_active_port);
            if (g_vbus_cb) {
                g_vbus_cb(st.usb_vbus_detected != 0U, st.usb_active_port);
            }
        }
        return;
    }

    if (hdr->cmd == OMNIA_EVT_SIGNAL_METERS && hdr->payload_len == sizeof(omnia_signal_meters_t)) {
        xSemaphoreTake(g_state_lock, portMAX_DELAY);
        memcpy(&g_cached_meters, payload, sizeof(g_cached_meters));
        xSemaphoreGive(g_state_lock);
        return;
    }

    if (hdr->cmd == OMNIA_EVT_BT_META && hdr->payload_len == sizeof(omnia_bt_meta_evt_t)) {
        xSemaphoreTake(g_state_lock, portMAX_DELAY);
        memcpy(&g_cached_bt_meta, payload, sizeof(g_cached_bt_meta));
        xSemaphoreGive(g_state_lock);
        ESP_LOGI(TAG, "BT AVRCP Meta: conn=%u codec=%u (%ubit/%luHz) '%s' — '%s'",
                 g_cached_bt_meta.connected,
                 g_cached_bt_meta.codec_id,
                 g_cached_bt_meta.bit_depth,
                 (unsigned long)g_cached_bt_meta.sample_rate_hz,
                 g_cached_bt_meta.artist,
                 g_cached_bt_meta.title);
        return;
    }

    if (hdr->cmd == OMNIA_EVT_USB_TRIGGER && hdr->payload_len == sizeof(omnia_usb_trigger_evt_t)) {
        omnia_usb_trigger_evt_t ev;
        memcpy(&ev, payload, sizeof(ev));
        ESP_LOGI(TAG, "Сработал триггер USB-DAC: vbus=%u, вход=%u (пред=%u), wake=%u, Fs=%lu Гц",
                 ev.vbus_active,
                 ev.active_source,
                 ev.previous_source,
                 ev.woke_from_standby,
                 (unsigned long)ev.usb_host_sample_rate);
        if (g_vbus_cb) {
            g_vbus_cb(ev.vbus_active != 0U, (ev.active_source == OMNIA_SRC_USB_DAC_UAC1) ? 1U : 0U);
        }
    }
}

/* Keepalive: PING каждые BRIDGE_KEEPALIVE_MS, пока не идёт другая команда.
 *
 * Почему отдельной задачей, а не из главного цикла: главный цикл может
 * залипнуть на LCD/логе, а AT32 при этом уже считает свои 3 с.
 * Почему PING, а не просто «что-нибудь»: AT32 на любой валидный кадр сбрасывает
 * watchdog, а PING — самая дешёвая команда без payload. */
static void keepalive_task(void *arg)
{
    (void)arg;
    while (g_keepalive_run) {
        if (!g_cmd_in_flight) {
            (void)omnia_at32_send_cmd_sync(OMNIA_CMD_PING, NULL, 0U,
                                           BRIDGE_KEEPALIVE_TIMEOUT_MS);
        }
        vTaskDelay(pdMS_TO_TICKS(BRIDGE_KEEPALIVE_MS));
    }
    g_keepalive_task = NULL;
    vTaskDelete(NULL);
}

static void uart_rx_task(void *arg)
{
    (void)arg;
    omnia_proto_parser_t parser;
    uint8_t rx_chunk[256];
    uint32_t last_byte_ms = 0U;
    bool have_byte = false;

    omnia_proto_parser_init(&parser);

    while (1) {
        const int n = uart_read_bytes(BRIDGE_UART_PORT, rx_chunk, sizeof(rx_chunk), pdMS_TO_TICKS(20));
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (have_byte) (void)omnia_proto_parser_expire(&parser, now_ms, last_byte_ms, BRIDGE_RX_PARTIAL_TIMEOUT_MS);
        if (n > 0) {
            last_byte_ms = now_ms;
            have_byte = true;
        }
        for (int i = 0; i < n; ++i) {
            if (omnia_proto_parser_feed(&parser, rx_chunk[i])) {
                handle_at32_frame(&parser.hdr, parser.payload);
            }
        }
    }
}

esp_err_t omnia_at32_bridge_init(omnia_vbus_event_cb_t vbus_cb)
{
    g_vbus_cb    = vbus_cb;
    g_tx_mutex   = xSemaphoreCreateMutex();
    g_reply_sem  = xSemaphoreCreateBinary();
    g_state_lock = xSemaphoreCreateMutex();

    if (!g_tx_mutex || !g_reply_sem || !g_state_lock) {
        return ESP_ERR_NO_MEM;
    }

    nvs_load_hw_service_cfgs();

    const uart_config_t uart_cfg = {
        .baud_rate  = OMNIA_UART_DEFAULT_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(BRIDGE_UART_PORT, BRIDGE_RX_BUF_SIZE, BRIDGE_TX_BUF_SIZE, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(BRIDGE_UART_PORT, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_pin(BRIDGE_UART_PORT,
                                 OMNIA_ESP_AT32_TX_GPIO,
                                 OMNIA_ESP_AT32_RX_GPIO,
                                 UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));

    /* Привязываем приёмник протокола к Core 0 (ядро управления и UI).
     * Стек в Octal PSRAM (EXT_RAM_BSS_ATTR): задача не обращается к NVS/flash
     * (только uart_read_bytes, мьютекс, ws_notify и callback VBUS) — это
     * экономит 4 КиБ внутренней DMA-SRAM под будущий ST7789 + LVGL 60 FPS. */
    static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t s_uart_rx_stack[4096];
    static StaticTask_t s_uart_rx_tcb;
    if (!xTaskCreateStaticPinnedToCore(uart_rx_task, "at32_uart_rx",
                                       sizeof(s_uart_rx_stack) / sizeof(StackType_t),
                                       NULL, 12, s_uart_rx_stack, &s_uart_rx_tcb, 0)) {
        ESP_LOGE(TAG, "Не удалось создать задачу UART RX");
        return ESP_ERR_NO_MEM;
    }
    /* Keepalive: без него AT32 глушит звук через 3 с тишины в UART. */
    static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t s_keepalive_stack[3072];
    static StaticTask_t s_keepalive_tcb;
    g_keepalive_run = true;
    if (!xTaskCreateStaticPinnedToCore(keepalive_task, "at32_keepalive",
                                       sizeof(s_keepalive_stack) / sizeof(StackType_t),
                                       NULL, 5, s_keepalive_stack, &s_keepalive_tcb, 0)) {
        g_keepalive_run = false;
        ESP_LOGE(TAG, "Не удалось создать задачу keepalive — AT32 будет глушить звук");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Канал связи с AT32F403 запущен (UART1 TX=GPIO%d, RX=GPIO%d @ %u бод, PING %u мс)",
             OMNIA_ESP_AT32_TX_GPIO, OMNIA_ESP_AT32_RX_GPIO,
             (unsigned)OMNIA_UART_DEFAULT_BAUD, (unsigned)BRIDGE_KEEPALIVE_MS);
    return ESP_OK;
}

/* The caller holds g_tx_mutex. Drain and arm under the same mutex used by RX. */
static void bridge_arm(omnia_bridge_phase_t phase, uint8_t seq, uint8_t command)
{
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    (void)xSemaphoreTake(g_reply_sem, 0);
    omnia_bridge_begin(&g_transaction, phase, seq, command);
    xSemaphoreGive(g_state_lock);
}

/* Snapshot and disarm under the RX lock. If the wait timed out concurrently
 * with a valid reply, accept the already-completed snapshot; otherwise fail. */
static omnia_bridge_transaction_t bridge_finish(void)
{
    omnia_bridge_transaction_t snapshot;
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    snapshot = g_transaction;
    omnia_bridge_cancel(&g_transaction);
    (void)xSemaphoreTake(g_reply_sem, 0);
    xSemaphoreGive(g_state_lock);
    return snapshot;
}

esp_err_t omnia_at32_send_cmd_sync(uint8_t cmd, const void *payload, uint16_t len, uint32_t timeout_ms)
{
    uint8_t frame[OMNIA_PROTO_MAX_FRAME_SIZE];
    /* PING от keepalive не считается «командой пользователя»: иначе флаг
     * мигал бы каждые 700 мс и keepalive блокировал бы сам себя. */
    const bool mark_busy = (cmd != OMNIA_CMD_PING);
    if (mark_busy) {
        g_cmd_in_flight = true;
    }
    xSemaphoreTake(g_tx_mutex, portMAX_DELAY);
    const uint8_t seq = g_seq_counter++;
    const size_t frame_bytes = omnia_proto_build_frame(
        frame, sizeof(frame), OMNIA_FLAG_ACK_REQ, seq, cmd, payload, len);
    if (frame_bytes == 0U) {
        xSemaphoreGive(g_tx_mutex);
        if (mark_busy) g_cmd_in_flight = false;
        return ESP_ERR_INVALID_SIZE;
    }

    /* Громкость — идемпотентная команда «поставить цель», и UI всё равно шлёт
     * только последнее значение ползунка. Ретраи ей не нужны: три попытки по
     * 400 мс занимали мост на 1.2 с, и следующая команда (в том числе MUTE)
     * ждала в очереди — пользователь видел «залипание». Одна попытка + свежая
     * команда вместо старой — и по задержке, и по смыслу лучше. */
    const int max_attempts = (cmd == OMNIA_CMD_SET_VOLUME) ? 1 : BRIDGE_MAX_RETRIES;
    esp_err_t result = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        bridge_arm(OMNIA_BRIDGE_WAIT_ACK, seq, cmd);
        const int sent = uart_write_bytes(BRIDGE_UART_PORT, frame, frame_bytes);
        if (sent != (int)frame_bytes) {
            (void)bridge_finish();
            result = ESP_FAIL;
            break;
        }
        (void)xSemaphoreTake(g_reply_sem, pdMS_TO_TICKS(timeout_ms));
        const omnia_bridge_transaction_t completed = bridge_finish();
        if (completed.phase == OMNIA_BRIDGE_COMPLETE_ACK) {
            if (completed.ack_status == OMNIA_STATUS_OK) {
                result = ESP_OK;
                break;
            }
            if (completed.ack_status != OMNIA_STATUS_ERR_CRC) {
                ESP_LOGW(TAG, "AT32 вернул отказ NACK=%u на команду 0x%02X", completed.ack_status, cmd);
                result = ESP_ERR_INVALID_STATE;
                break;
            }
        }
        ESP_LOGW(TAG, "Повтор отправки команды 0x%02X (попытка %d/%d)", cmd,
                 attempt + 1, max_attempts);
    }
    xSemaphoreGive(g_tx_mutex);
    if (mark_busy) {
        g_cmd_in_flight = false;
    }
    return result;
}

esp_err_t omnia_at32_query_sys_info(omnia_sys_info_t *out_info, uint32_t timeout_ms)
{
    uint8_t frame[32];
    xSemaphoreTake(g_tx_mutex, portMAX_DELAY);
    const uint8_t seq = g_seq_counter++;
    const size_t n = omnia_proto_build_frame(frame, sizeof(frame), OMNIA_FLAG_ACK_REQ,
                                             seq, OMNIA_CMD_GET_SYS_INFO, NULL, 0U);
    bridge_arm(OMNIA_BRIDGE_WAIT_INFO, seq, OMNIA_CMD_GET_SYS_INFO);
    const int sent = uart_write_bytes(BRIDGE_UART_PORT, frame, n);
    if (sent == (int)n) (void)xSemaphoreTake(g_reply_sem, pdMS_TO_TICKS(timeout_ms));
    const omnia_bridge_transaction_t completed = bridge_finish();
    if (sent == (int)n && completed.phase == OMNIA_BRIDGE_COMPLETE_INFO && out_info) {
        *out_info = completed.info;
    }
    xSemaphoreGive(g_tx_mutex);
    if (sent != (int)n) return ESP_FAIL;
    return completed.phase == OMNIA_BRIDGE_COMPLETE_INFO ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t omnia_at32_set_volume(float vol_db, float replaygain_db, float balance, uint16_t ramp_ms)
{
    const omnia_cmd_volume_t v = {
        .volume_db     = vol_db,
        .replaygain_db = replaygain_db,
        .balance       = balance,
        .ramp_ms       = ramp_ms
    };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_SET_VOLUME, &v, sizeof(v),
                                    BRIDGE_VOLUME_TIMEOUT_MS);
}

/* Historical API retained for source compatibility. Automatic MUTE -> Fs ->
 * UNMUTE is deliberately disabled until block-boundary mute confirmation,
 * transaction ownership and recovery after partial failure are implemented.
 * Direct AT32 SET_FS remains experimental and is only for an unloaded bench. */
esp_err_t omnia_at32_switch_sample_rate_atomic(uint32_t new_fs_hz)
{
    (void)new_fs_hz;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t omnia_at32_set_bit_perfect(bool bit_perfect_direct)
{
    if (bit_perfect_direct) {
        (void)omnia_at32_set_volume(0.0f, 0.0f, 0.0f, 20U);
    }
    const omnia_bypass_mask_t bm = {
        .active_mask = bit_perfect_direct ? OMNIA_DSP_ALL_BYPASSED
                                          : (OMNIA_DSP_BIT_SUBSONIC_HPF |
                                             OMNIA_DSP_BIT_HEADROOM |
                                             OMNIA_DSP_BIT_AETHER |
                                             OMNIA_DSP_BIT_LOUDNESS |
                                             OMNIA_DSP_BIT_LIMITER),
        .ramp_ms = 35U
    };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_SET_BYPASS_MASK, &bm, sizeof(bm), 40U);
}

esp_err_t omnia_at32_set_ab_compare(bool bypass_compare)
{
    const omnia_cmd_ab_compare_t ab = {
        .compare_bypass_en = bypass_compare ? 1U : 0U
    };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_AB_COMPARE, &ab, sizeof(ab), 40U);
}

esp_err_t omnia_at32_load_default_studio_profile(void)
{
    const omnia_aether_params_t aether_studio = {
        .enable           = 1U,
        .bass_keep_mono   = 1U,
        .side_hpf_en      = 1U,
        .crossfeed_en     = 0U,
        .master_blend     = 0.55f,
        .width            = 1.28f,
        .center_anchor_db = 0.8f,
        .bass_xover_hz    = 95.0f,
        .side_hpf_hz      = 135.0f,
        .air_gain_db      = 2.2f,
        .air_freq_hz      = 11200.0f,
        .air_q            = 0.72f,
        .de_harsh         = 0.35f,
        .depth_amount     = 0.22f,
        .stage_size_ms    = 6.4f,
        .triode_warmth    = 0.14f,
        .crossfeed_level  = 0.0f,
        .crossfeed_fc_hz  = 700.0f
    };

    const omnia_loudness_params_t loud_cfg = {
        .enable            = 1U,
        .ref_volume_db     = -18.0f,
        .max_bass_boost_db = 6.5f,
        .max_high_boost_db = 3.0f
    };

    esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_LOAD_AETHER, &aether_studio, sizeof(aether_studio), 50U);
    if (err != ESP_OK) {
        return err;
    }
    return omnia_at32_send_cmd_sync(OMNIA_CMD_LOAD_LOUDNESS, &loud_cfg, sizeof(loud_cfg), 50U);
}

void omnia_at32_get_latest_status(omnia_at32_status_t *out_status)
{
    if (!out_status || !g_state_lock) {
        return;
    }
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    *out_status = g_cached_status;
    xSemaphoreGive(g_state_lock);
}

bool omnia_at32_status_mclk_known(void)
{
    if (!g_state_lock) return false;
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    const bool known = g_status_mclk_known;
    xSemaphoreGive(g_state_lock);
    return known;
}

bool omnia_at32_get_recent_status(omnia_at32_status_t *out_status, uint32_t max_age_ms)
{
    if (!out_status || !g_state_lock) return false;
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    const int64_t received_us = g_status_rx_us;
    *out_status = g_cached_status;
    xSemaphoreGive(g_state_lock);
    const int64_t now = esp_timer_get_time();
    return received_us > 0 && now >= received_us &&
           (now - received_us) <= (int64_t)max_age_ms * 1000;
}

void omnia_at32_get_latest_meters(omnia_signal_meters_t *out_meters)
{
    if (!out_meters || !g_state_lock) {
        return;
    }
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    *out_meters = g_cached_meters;
    xSemaphoreGive(g_state_lock);
}

void omnia_at32_get_latest_bt_meta(omnia_bt_meta_evt_t *out_meta)
{
    if (!out_meta || !g_state_lock) {
        return;
    }
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    *out_meta = g_cached_bt_meta;
    xSemaphoreGive(g_state_lock);
}

esp_err_t omnia_at32_set_input_source(omnia_i2s_source_t src)
{
    const omnia_cmd_source_t req = {
        .source          = (uint8_t)src,
        .tone_freq_hz    = 1000.0f,
        .tone_level_dbfs = -12.0f
    };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_SET_I2S_SOURCE, &req, sizeof(req), 45U);
}

esp_err_t omnia_at32_set_usb_trigger_cfg(const omnia_usb_trigger_cfg_t *cfg, bool save_nvs)
{
    if (!cfg || !g_state_lock) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    g_usb_trig_cfg = *cfg;
    xSemaphoreGive(g_state_lock);

    if (save_nvs) {
        nvs_save_usb_trigger_cfg(cfg);
    }
    return omnia_at32_send_cmd_sync(OMNIA_CMD_USB_TRIGGER_CFG, cfg, sizeof(*cfg), 45U);
}

void omnia_at32_get_usb_trigger_cfg(omnia_usb_trigger_cfg_t *out_cfg)
{
    if (!out_cfg || !g_state_lock) {
        return;
    }
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    *out_cfg = g_usb_trig_cfg;
    xSemaphoreGive(g_state_lock);
}

esp_err_t omnia_at32_sync_usb_trigger_to_at32(void)
{
    omnia_usb_trigger_cfg_t cfg;
    omnia_at32_get_usb_trigger_cfg(&cfg);
    return omnia_at32_send_cmd_sync(OMNIA_CMD_USB_TRIGGER_CFG, &cfg, sizeof(cfg), 45U);
}

esp_err_t omnia_at32_set_amp_ctrl_cfg(const omnia_amp_ctrl_cfg_t *cfg, bool save_nvs)
{
    if (!cfg || !g_state_lock || cfg->mute_pin_mode > OMNIA_AMP_MUTE_ACTIVE_HIGH_PP ||
        cfg->amp_pwr_active_high != 1U || cfg->amp_pwr_auto_standby > 1U ||
        cfg->warmup_delay_ms < 50U || cfg->warmup_delay_ms > 5000U ||
        cfg->mute_to_pwr_off_ms < 20U || cfg->mute_to_pwr_off_ms > 2000U) return ESP_ERR_INVALID_ARG;
    esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_AMP_CTRL_CFG, cfg, sizeof(*cfg), 100U);
    if (err != ESP_OK) return err;
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    g_amp_ctrl_cfg = *cfg;
    xSemaphoreGive(g_state_lock);
    if (save_nvs) {
        err = nvs_save_amp_ctrl_cfg(cfg);
        if (err == ESP_OK) g_amp_cfg_saved = true;
    }
    return err;
}

void omnia_at32_get_amp_ctrl_cfg(omnia_amp_ctrl_cfg_t *out_cfg)
{
    if (!out_cfg || !g_state_lock) return;
    xSemaphoreTake(g_state_lock, portMAX_DELAY);
    *out_cfg = g_amp_ctrl_cfg;
    xSemaphoreGive(g_state_lock);
}

esp_err_t omnia_at32_sync_amp_ctrl_to_at32(void)
{
    omnia_amp_ctrl_cfg_t cfg;
    if (!g_state_lock) return ESP_ERR_INVALID_STATE;
    if (!g_amp_cfg_saved) return ESP_ERR_NOT_FOUND;
    omnia_at32_get_amp_ctrl_cfg(&cfg);
    return omnia_at32_set_amp_ctrl_cfg(&cfg, false);
}

esp_err_t omnia_at32_send_bt_ctrl(omnia_bt_action_t action, uint8_t param)
{
    const omnia_bt_ctrl_cmd_t cmd = {
        .action = (uint8_t)action,
        .param  = param
    };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_BT_CTRL, &cmd, sizeof(cmd), 45U);
}

esp_err_t omnia_at32_set_mclk(bool enable)
{
    const omnia_mclk_cmd_t cmd = { .mclk_enable = enable ? 1U : 0U };
    return omnia_at32_send_cmd_sync(OMNIA_CMD_MCLK_CFG, &cmd, sizeof(cmd), 150U);
}
