/* Временная стендовая консоль, не интерфейс готового изделия.
 * Только для проверки без подключённого усилителя, K2 и динамиков. */
#include "omnia_esp32.h"
#include "omnia_bench_cmd.h"
#include "omnia_tone.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include <string.h>

static const char *TAG = "omnia_bench";

static void execute_line(const char *line)
{
    const omnia_bench_command_t cmd = omnia_bench_parse(line);
    switch (cmd.action) {
    case OMNIA_BENCH_HELP:
        ESP_LOGI(TAG, "HELP | STATUS | TONE NOAMP 1..30 | STOP | IR LEARN ИМЯ | IR GET ИМЯ | IR DEL ИМЯ. Имя: A-Z, 0-9, _. Перед TONE отключите УМЗЧ, K2 и динамики.");
        break;
    case OMNIA_BENCH_STATUS: {
        omnia_at32_status_t st;
        if (!omnia_at32_get_recent_status(&st, 2500U)) {
            ESP_LOGW(TAG, "Нет свежей телеметрии AT32.");
        } else {
            ESP_LOGI(TAG, "Fs=%lu mute=%u source=%u K2=%u DC=%u mode=%u tone=%u",
                     (unsigned long)st.sample_rate_hz, st.muted, st.active_i2s_src,
                     st.amp_pwr_enabled, st.dc_fault_tripped, st.amp_mute_mode,
                     omnia_tone_is_running() ? 1U : 0U);
        }
        break;
    }
    case OMNIA_BENCH_STOP:
        (void)omnia_tone_stop();
        break;
    case OMNIA_BENCH_TONE: {
        const omnia_tone_err_t terr =
            omnia_tone_start(OMNIA_TONE_DEFAULT_HZ, OMNIA_TONE_DEFAULT_DBFS, cmd.seconds);
        if (terr != OMNIA_TONE_OK) {
            ESP_LOGE(TAG, "TONE: %s", omnia_tone_err_name(terr));
        }
        break;
    }
    case OMNIA_BENCH_IR_LEARN: {
        const esp_err_t err = omnia_ir_learn_nec(cmd.name);
        if (err == ESP_OK) ESP_LOGI(TAG, "Нажмите кнопку NEC: %s, ожидание 30 с; запись заменит прежний код.", cmd.name);
        else ESP_LOGW(TAG, "IR LEARN %s: %s", cmd.name, esp_err_to_name(err));
        break;
    }
    case OMNIA_BENCH_IR_GET: {
        uint32_t code;
        const esp_err_t err = omnia_ir_get_nec(cmd.name, &code);
        if (err == ESP_OK) ESP_LOGI(TAG, "IR %s = 0x%08lX; действие пока не назначено.", cmd.name, (unsigned long)code);
        else ESP_LOGW(TAG, "IR GET %s: %s", cmd.name, esp_err_to_name(err));
        break;
    }
    case OMNIA_BENCH_IR_DELETE: {
        const esp_err_t err = omnia_ir_delete_nec(cmd.name);
        if (err == ESP_OK) ESP_LOGI(TAG, "IR %s удалён.", cmd.name);
        else ESP_LOGW(TAG, "IR DEL %s: %s", cmd.name, esp_err_to_name(err));
        break;
    }
    default:
        ESP_LOGW(TAG, "Неизвестная команда. Введите HELP заглавными буквами.");
        break;
    }
}

static void bench_task(void *arg)
{
    (void)arg;
    char line[48];
    size_t len = 0U;
    bool overflow = false;
    ESP_LOGI(TAG, "Стендовая консоль UART0 115200: HELP (Bluetooth и УМЗЧ не подключать).");
    while (1) {
        uint8_t ch;
        int n = uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(50));
        if (n == 1) {
            if (ch == '\r' || ch == '\n') {
                if (overflow) ESP_LOGW(TAG, "Команда слишком длинная.");
                else if (len > 0U) {
                    line[len] = '\0';
                    execute_line(line);
                }
                len = 0U;
                overflow = false;
            } else if (!overflow && len + 1U < sizeof(line)) {
                line[len++] = (char)ch;
            } else {
                overflow = true;
            }
        }
    }
}

esp_err_t omnia_bench_console_init(void)
{
#if CONFIG_ESP_CONSOLE_UART_DEFAULT
    /* Параметры UART0 уже настроены загрузчиком / ESP-IDF. Не меняем скорость логов. */
    if (!uart_is_driver_installed(UART_NUM_0)) {
        esp_err_t err = uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);
        if (err != ESP_OK) return err;
    }
    return xTaskCreatePinnedToCore(bench_task, "omnia_bench", 4096, NULL, 5, NULL, 0) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
#else
    ESP_LOGW(TAG, "Стендовая консоль требует стандартный UART0; текущая консоль не поддержана.");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
