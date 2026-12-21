/**
 * @file    main.c
 * @brief   Точка входа флагманского стримера OMNIA на ESP32-S3-N16R8 (ESP-IDF v5.x, без Arduino):
 *          выделение статических пулов в Octal PSRAM, подъём ведомого I2S0 на Core 1,
 *          связь с DSP-мастером AT32F403 по UART1 (921600 бод) и фоновый мониторинг.
 */

#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "omnia_esp32.h"
#include "lcd_st7789.h"
#include "omnia_diag.h"
#include "omnia_tone.h"
#include "omnia_web.h"
#include "omnia_wifi.h"
#include "omnia_radio.h"

static const char *TAG = "omnia_main";

static omnia_static_pools_t g_static_pools;

/* Этап 2.1 (автозапуск): возобновление последнего эфира после подачи питания.
 * Отдельная задача — строка URL до 1024 Б не должна жить в стеке app_main.
 * Условия: переключатель «Автозапуск» включён, последний источник — ESP32
 * (радио играет именно через него; Bluetooth/USB-DAC восстанавливает источник,
 * но не эфир), станция сохранена. Ждём STA-коннект Wi-Fi до ~60 с, затем Play;
 * в AP-режиме (нет STA) молча выходим — «эфир в никуда» не включаем. */
static void autoplay_task(void *arg)
{
    (void)arg;
    if (!omnia_web_autoplay_enabled()) {
        vTaskDelete(NULL);
        return;
    }
    if (omnia_web_last_source() != (uint8_t)OMNIA_SRC_ESP32_I2S) {
        vTaskDelete(NULL);
        return;
    }

    char url[OMNIA_RADIO_URL_CAP];
    char name[OMNIA_RADIO_STATION_CAP];
    omnia_radio_get_last(url, sizeof(url), name, sizeof(name));
    if (url[0] == '\0') {
        vTaskDelete(NULL);
        return;
    }

    for (int i = 0; i < 120; ++i) {          /* до ~60 с на STA/DHCP */
        omnia_wifi_status_t wifi;
        omnia_wifi_get_status(&wifi);
        if (wifi.sta_connected) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    omnia_wifi_status_t wifi;
    omnia_wifi_get_status(&wifi);
    if (!wifi.sta_connected) {
        ESP_LOGW(TAG, "Автозапуск: Wi-Fi (STA) не подключился — эфир не возобновляем");
        vTaskDelete(NULL);
        return;
    }
    if (omnia_radio_play(url, name) == ESP_OK)
        ESP_LOGI(TAG, "Автозапуск: возобновляем эфир «%s»", name);
    vTaskDelete(NULL);
    return;
}

static void on_usb_vbus_hotplug(bool vbus_present, uint8_t active_usb_port)
{
    if (vbus_present && active_usb_port == 1U) {
        ESP_LOGI(TAG, "Автопереход USB «на лету»: активирован вход USB-C DAC (UAC1 Async)");
        omnia_rgb_ring_set_mode(OMNIA_LED_MODE_TUBE_AMBER, 0.30f);
    } else {
        ESP_LOGI(TAG, "Автопереход USB «на лету»: USB-DAC не выбран или VBUS отключён");
        omnia_rgb_ring_set_mode(OMNIA_LED_MODE_OBSIDIAN_CYAN, 0.30f);
    }
}

static void allocate_static_audio_pools(void)
{
    memset(&g_static_pools, 0, sizeof(g_static_pools));

    g_static_pools.compressed_ring = heap_caps_malloc(
        OMNIA_COMPRESSED_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_static_pools.pcm_ring = heap_caps_malloc(
        OMNIA_PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (g_static_pools.compressed_ring && g_static_pools.pcm_ring) {
        g_static_pools.compressed_size = OMNIA_COMPRESSED_RING_BYTES;
        g_static_pools.pcm_size        = OMNIA_PCM_RING_BYTES;
        ESP_LOGI(TAG, "Статические пулы Octal PSRAM выделены: Compressed=%u КБ, PCM=%u КБ",
                 (unsigned)(g_static_pools.compressed_size / 1024U),
                 (unsigned)(g_static_pools.pcm_size / 1024U));
    } else {
        /* Безопасный стендовый откат для отладки без активированной PSRAM */
        if (g_static_pools.compressed_ring) free(g_static_pools.compressed_ring);
        if (g_static_pools.pcm_ring)        free(g_static_pools.pcm_ring);
        g_static_pools.compressed_size = 32U * 1024U;
        g_static_pools.pcm_size        = 64U * 1024U;
        g_static_pools.compressed_ring = heap_caps_malloc(g_static_pools.compressed_size, MALLOC_CAP_8BIT);
        g_static_pools.pcm_ring        = heap_caps_malloc(g_static_pools.pcm_size, MALLOC_CAP_8BIT);
        ESP_LOGW(TAG, "Octal PSRAM не обнаружена: активирован стендовый SRAM-пул (%u КБ PCM)",
                 (unsigned)(g_static_pools.pcm_size / 1024U));
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "==========================================================");
    ESP_LOGI(TAG, "  OMNIA Flagship Streamer & Studio DSP v2.0 (ESP-IDF 5.x) ");
    ESP_LOGI(TAG, "==========================================================");

    /* 1. Инициализация энергонезависимого хранилища NVS (пресеты, Wi-Fi, обученные пульты ИК) */
    esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS init: %s. Автостирание отключено, данные необходимо сохранить и проверить.", esp_err_to_name(ret));
        return;
    }

    /* 2. Выделение неразрывных статических аудио-колец без фрагментации кучи */
    allocate_static_audio_pools();

    /* 3. Подъём подсветки 12x WS2812 (Obsidian Cyan / Standby lub-dub) на GPIO48 */
    ESP_ERROR_CHECK(omnia_rgb_ring_init());
    omnia_rgb_ring_set_mode(OMNIA_LED_MODE_OBSIDIAN_CYAN, 0.28f);

    /* VS1838B: диагностика NEC и сохранение кода, действия не назначены. */
    ret = omnia_ir_receiver_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "ИК-диагностика недоступна: %s", esp_err_to_name(ret));

    /* 4. Подъём ведомого I2S0 Slave TX (32-bit Phillips) на Core 1 */
    ESP_ERROR_CHECK(omnia_audio_i2s_init(&g_static_pools, 48000U));
    /* Восстанавливаем глубину сетевого буфера радио из NVS на внутреннем
     * стеке app_main (до старта задач радио в PSRAM). */
    const uint16_t saved_buf_ms = omnia_web_radio_buffer_ms();
    omnia_audio_set_prebuffer_ms(saved_buf_ms);

    /* 5. Подъём протокольного моста с DSP-процессором AT32F403ACGU7 (UART1 @ 921600 бод) */
    ESP_ERROR_CHECK(omnia_at32_bridge_init(on_usb_vbus_hotplug));

    /* Интернет-радио использует уже выделенные PSRAM-кольца и Core-1 I2S feeder. */
    ret = omnia_radio_init(&g_static_pools);
    if (ret != ESP_OK) ESP_LOGW(TAG, "Радио-плеер не запущен: %s", esp_err_to_name(ret));

    /* 6. Опрос паспорта AT32F403 (проверка 224 КБ SRAM и опциональной SPI NOR Flash) */
    omnia_sys_info_t at32_info;
    if (omnia_at32_query_sys_info(&at32_info, 250U) == ESP_OK) {
        ESP_LOGI(TAG, "AT32F403 на связи: FW %u.%u.%u, SYSCLK=%lu МГц, SRAM=%u КБ",
                 at32_info.fw_major, at32_info.fw_minor, at32_info.fw_patch,
                 (unsigned long)(at32_info.sysclk_hz / 1000000UL),
                 at32_info.sram_size_kb);
        if (at32_info.ext_flash_present) {
            ESP_LOGI(TAG, "Обнаружена внешняя SPI NOR Flash на AT32 (шина #%u): JEDEC=0x%06lX, объём=%lu КБ",
                     at32_info.ext_flash_present,
                     (unsigned long)at32_info.ext_flash_jedec,
                     (unsigned long)(at32_info.ext_flash_bytes / 1024UL));
        } else {
            ESP_LOGI(TAG, "SPI Flash и хранение пресетов AT32 отключены до проверки схемы и защиты Flash");
        }

        /* Синхронизируем сохранённую настройку Триггера звуковой карты USB-DAC из NVS */
        (void)omnia_at32_sync_usb_trigger_to_at32();
        /* Без ранее подтверждённой конфигурации питание усилителя заблокировано. */
        ret = omnia_at32_sync_amp_ctrl_to_at32();
        if (ret != ESP_OK) ESP_LOGW(TAG, "Конфигурация усилителя отсутствует/не принята: %s", esp_err_to_name(ret));

        /* Загружаем стартовый студийный профиль AETHER + ISO 226 и ВОССТАНАВЛИВАЕМ
         * последнюю громкость из NVS — строго ДО автозапуска (источник и эфир),
         * чтобы холодный старт не выстрелил дефолтной громкостью AT32 до прихода
         * команды. Без сохранённого значения — безопасный -30 дБ (дефолт
         * AT32-движка, см. omnia_dsp_init). */
        (void)omnia_at32_load_default_studio_profile();
        const float boot_vol_db = omnia_web_volume_db();
        (void)omnia_at32_set_volume(boot_vol_db, 0.0f, 0.0f, 40U);
        ESP_LOGI(TAG, "Громкость из NVS: %.1f дБ — отправлена на AT32 до автозапуска",
                 (double)boot_vol_db);
        /* До явной стендовой команды DAC_XSMT остаётся в mute. */

        /* Этап 2.1 (автозапуск): возвращаем последний активный источник — OMNIA
         * стартует в том же тракте, что была выключена (ESP32 / Bluetooth /
         * USB-DAC). Служебные «тишина» и «тон» не восстанавливаем. */
        const uint8_t autoplay_src = omnia_web_last_source();
        if (omnia_web_autoplay_enabled() &&
            (autoplay_src == (uint8_t)OMNIA_SRC_ESP32_I2S ||
             autoplay_src == (uint8_t)OMNIA_SRC_BT_I2S3_ASRC ||
             autoplay_src == (uint8_t)OMNIA_SRC_USB_DAC_UAC1)) {
            const omnia_cmd_source_t src_cmd = {
                .source = autoplay_src,
                .tone_freq_hz = 1000.0f,
                .tone_level_dbfs = -12.0f,
            };
            if (omnia_at32_send_cmd_sync(OMNIA_CMD_SET_I2S_SOURCE, &src_cmd,
                                         (uint16_t)sizeof(src_cmd), 400U) == ESP_OK) {
                ESP_LOGI(TAG, "Автозапуск: источник #%u восстановлен из NVS",
                         (unsigned)autoplay_src);
            }
        }
    } else {
        ESP_LOGW(TAG, "Ожидание подключения платы AT32F403 по UART1 (GPIO7/GPIO8)...");
    }

    /* Временная консоль для безопасной стендовой диагностики, без УМЗЧ. */
    ret = omnia_bench_console_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "Стендовая консоль недоступна: %s", esp_err_to_name(ret));

    /* Wi-Fi + Web-UI: управление с телефона/ПК без кнопок и энкодера.
     * Порядок важен: сначала сеть (AP или STA), затем сервер — иначе /api/state
     * не узнает IP, а в AP-режиме пользователь не найдёт страницу. */
    ret = omnia_wifi_start();
    if (ret == ESP_OK) {
        ret = omnia_web_start();
        if (ret != ESP_OK) ESP_LOGW(TAG, "Web-UI не запущен: %s", esp_err_to_name(ret));
        /* Этап 2.1: возобновление последней станции при автозапуске (задача
         * сама выходит, если автозапуск выключен или станции нет). */
        if (xTaskCreate(autoplay_task, "omnia_autoplay", 4096, NULL, 2, NULL) != pdPASS) {
            ESP_LOGW(TAG, "Задача автозапуска не создана");
        }
    } else {
        ESP_LOGW(TAG, "Wi-Fi не запущен: %s", esp_err_to_name(ret));
    }

    /* Телеметрия [DIAG]: задача 250 мс стартует всегда, но печатает только
     * при включённом тумблере «Подробный UART-лог буферов» (NVS, /api/diag/uart). */
    omnia_diag_start();

    /* Дисплей ST7789 (8080-8P) + PCF8574T. Без расширителя экран не сбросить:
     * ошибка не фатальна — прошивка продолжает работу без LCD, доступна консоль и UART-мост. */
    ret = omnia_lcd_init();
    if (ret == ESP_OK) {
        omnia_lcd_show_test_pattern();
        ESP_LOGI(TAG, "TFT ST7789 запущен");
    } else {
        ESP_LOGW(TAG, "TFT ST7789 недоступен: %s", esp_err_to_name(ret));
    }

    ESP_LOGI(TAG, "Память после init: INTERNAL=%u КБ (min=%u КБ), DMA=%u КБ (max_blk=%u КБ), PSRAM=%u КБ",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024U),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024U),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024U));

    /* Главный цикл супервизора Core 0 */
    while (1) {
        /* Тон: таймаут и аварийное глушение. PING живёт в at32_bridge.c
         * (keepalive работает всегда, а не только при активном тоне). */
        omnia_tone_poll();
        /* LUFS Flash Crash (§Часть1.1): запись trim-слота из калибровки
         * декодера (PSRAM-стек) — во Flash только отсюда, стек app_main
         * во внутренней SRAM. Тик 100 мс, без работы — мгновенный выход. */
        omnia_radio_lufs_flush_pending();
        vTaskDelay(pdMS_TO_TICKS(100));

        /* Лог и экран — раз в 5 с, чтобы не забивать UART0 и не гонять кадр LCD. */
        static uint32_t slow_ticks = 0U;
        if (++slow_ticks < 50U) {
            continue;
        }
        slow_ticks = 0U;

        omnia_at32_status_t st;
        omnia_at32_get_latest_status(&st);
        if (st.sample_rate_hz > 0U) {
            ESP_LOGI(TAG, "Статус тракта: Fs=%lu Гц | Vol=%.1f дБ | BitPerfect=%u | CPU AT32=%u%% | Clips=%u",
                     (unsigned long)st.sample_rate_hz,
                     (double)st.current_vol_db,
                     st.bit_perfect_mode,
                     st.cpu_load_percent,
                     st.clip_events);
            /* Экран обновляем только при изменении значимых полей, чтобы не гонять
             * 150 КБ по 8080-шине каждые 5 с впустую. */
            static uint32_t lcd_fs = 0U;
            static int      lcd_vol10 = 0;
            static int      lcd_muted = -1;
            const int vol10 = (int)(st.current_vol_db * 10.0f);
            if (st.sample_rate_hz != lcd_fs || vol10 != lcd_vol10 || (int)st.muted != lcd_muted) {
                lcd_fs = st.sample_rate_hz;
                lcd_vol10 = vol10;
                lcd_muted = (int)st.muted;
                omnia_lcd_update_status(st.sample_rate_hz, st.current_vol_db);
                omnia_lcd_set_mute(st.muted != 0U);
            }
        }
    }
}
