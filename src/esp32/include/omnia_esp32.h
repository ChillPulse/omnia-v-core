/**
 * @file    omnia_esp32.h
 * @brief   Внутренние интерфейсы хост-ядра ESP32-S3-N16R8 (ESP-IDF v5.x, без Arduino)
 */

#ifndef OMNIA_ESP32_H
#define OMNIA_ESP32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "omnia_pins.h"
#include "omnia_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Возможности этой сборки: выключенные входы не показываются в UI вовсе.
 * Держим флаги на стороне ESP32 (UI живёт здесь), а не в AT32-заголовке.
 * При включении модуля Bluetooth / USB-DAC поменять здесь — UI подхватит сам. */
#ifndef OMNIA_UI_ENABLE_BT
#define OMNIA_UI_ENABLE_BT       0   /* BTM334/BT401 ещё не идентифицирован */
#endif
#ifndef OMNIA_UI_ENABLE_USB_DAC
#define OMNIA_UI_ENABLE_USB_DAC  0   /* UAC1 не проверен на клоках/USB */
#endif

/* Жёстко закреплённые пулы памяти без динамической фрагментации (ТЗ v2.0 Раздел 6.1) */
#define OMNIA_COMPRESSED_RING_BYTES     (1536U * 1024U) /* 1.5 МБ Octal PSRAM под сжатый поток */
#define OMNIA_PCM_RING_BYTES            (2560U * 1024U) /* 2.5 МБ Octal PSRAM под 32-bit PCM */
#define OMNIA_DMA_DESC_COUNT            13U
/* Стабилизация 24/7: 13 * 512 * 8 байт = 52 КБ Internal SRAM
 * (~139 мс при 44,1 кГц / ~151 мс при 48 кГц автономного запаса DMA —
 * окно «140-160 мс» против 64-мс задержек шины MSPI без прежних 80 КБ).
 * Освобожденные ~28 КБ внутренней SRAM уходят стекам задач и буферам
 * (дефицит 19 КБ закрыт), число дескрипторов выросло, чтобы частые
 * короткие подачи не съедали латентность. */
#define OMNIA_DMA_FRAMES_PER_DESC       512U

typedef struct {
    uint8_t *compressed_ring;
    size_t   compressed_size;
    uint8_t *pcm_ring;
    size_t   pcm_size;
    size_t   pcm_wr;
    size_t   pcm_rd;
    size_t   pcm_filled;
} omnia_static_pools_t;

/* Callback горячего события от AT32 (например, подключение кабеля ПК/Android в USB-C) */
typedef void (*omnia_vbus_event_cb_t)(bool vbus_present, uint8_t active_usb_port);

/* ── Мост управления ESP32-S3 <-> AT32F403 (UART1 @ 921600 + CRC16 + Retry) ── */
esp_err_t omnia_at32_bridge_init(omnia_vbus_event_cb_t vbus_cb);
esp_err_t omnia_at32_send_cmd_sync(uint8_t cmd, const void *payload, uint16_t len, uint32_t timeout_ms);
esp_err_t omnia_at32_query_sys_info(omnia_sys_info_t *out_info, uint32_t timeout_ms);
esp_err_t omnia_at32_set_volume(float vol_db, float replaygain_db, float balance, uint16_t ramp_ms);
/* Disabled: not yet atomic/safe; always ESP_ERR_NOT_SUPPORTED. */
esp_err_t omnia_at32_switch_sample_rate_atomic(uint32_t new_fs_hz);
esp_err_t omnia_at32_set_bit_perfect(bool bit_perfect_direct);
esp_err_t omnia_at32_set_ab_compare(bool bypass_compare);
esp_err_t omnia_at32_load_default_studio_profile(void);
esp_err_t omnia_at32_set_input_source(omnia_i2s_source_t src);
esp_err_t omnia_at32_set_usb_trigger_cfg(const omnia_usb_trigger_cfg_t *cfg, bool save_nvs);
void      omnia_at32_get_usb_trigger_cfg(omnia_usb_trigger_cfg_t *out_cfg);
esp_err_t omnia_at32_sync_usb_trigger_to_at32(void);
esp_err_t omnia_at32_set_amp_ctrl_cfg(const omnia_amp_ctrl_cfg_t *cfg, bool save_nvs);
void      omnia_at32_get_amp_ctrl_cfg(omnia_amp_ctrl_cfg_t *out_cfg);
esp_err_t omnia_at32_sync_amp_ctrl_to_at32(void);
esp_err_t omnia_at32_send_bt_ctrl(omnia_bt_action_t action, uint8_t param);
/* Управление выходом MCLK 256*Fs на PA3 (OMNIA_CMD_MCLK_CFG).
 * AT32 принимает команду только при MUTE в тракте (иначе ERR_NOT_MUTED),
 * перестройка I2S2 останавливает поток — UI должен предупредить пользователя. */
esp_err_t omnia_at32_set_mclk(bool enable);
void      omnia_at32_get_latest_status(omnia_at32_status_t *out_status);
/* true, если прошивка AT32 >= 2.4.9 и присылает поле mclk_en в статусе.
 * При false UI обязан показывать состояние MCLK как «неизвестно». */
bool      omnia_at32_status_mclk_known(void);
bool      omnia_at32_get_recent_status(omnia_at32_status_t *out_status, uint32_t max_age_ms);
esp_err_t omnia_bench_console_init(void);
esp_err_t omnia_ir_receiver_init(void);
esp_err_t omnia_ir_learn_nec(const char *name);
esp_err_t omnia_ir_get_nec(const char *name, uint32_t *out_code);
esp_err_t omnia_ir_delete_nec(const char *name);
void      omnia_at32_get_latest_meters(omnia_signal_meters_t *out_meters);
void      omnia_at32_get_latest_bt_meta(omnia_bt_meta_evt_t *out_meta);

/* ── Ведомый аудио-движок I2S Slave TX на Core 1 (32-bit Phillips Stereo) ─── */
esp_err_t omnia_audio_i2s_init(omnia_static_pools_t *pools, uint32_t initial_fs_hz);
/* Смена Fs без пересоздания канала: очистка PCM-ring и 100 мс нулей в I2S,
 * пока AT32 перестраивает свою I2S2. */
esp_err_t omnia_audio_set_sample_rate(uint32_t fs_hz);
void      omnia_audio_set_test_generator(bool enable, float freq_hz, float level_dbfs);
size_t    omnia_audio_pcm_write(const int32_t *interleaved_lr, size_t stereo_frames);
void      omnia_audio_pcm_clear(void);
/* Flush the PCM ring and atomically enable/disable producer writes for a radio epoch. */
void      omnia_audio_pcm_stream_reset(bool accept_writes);
/* Естественный EOF конечного трека: доиграть хвост PCM/I2S без ложного underrun. */
void      omnia_audio_pcm_mark_eof(void);
void      omnia_audio_pcm_release_eof_gate(void);
bool      omnia_audio_pcm_is_buffering(void);
/* Неблокирующая проверка PCM-гейта (0-тиковый trylock): false — лок занят,
 * out_buffering не изменён (вызывающий может взять кэшированное значение). */
bool      omnia_audio_pcm_is_buffering_try(bool *out_buffering);
/* Текущее заполнение PCM-кольца в стерео-кадрах (диагностика buffering-стадий). */
size_t    omnia_audio_pcm_filled_frames(void);
/* Настраиваемый стартовый/восстановительный порог PCM-буфера (600/1500/2500 мс)
 * либо авто-режим OMNIA_PCM_PREBUFFER_AUTO_MS (0): базу по кодеку/битрейту
 * потока тогда задаёт радио через set_prebuffer_auto_ms(). */
void      omnia_audio_set_prebuffer_ms(uint32_t ms);
void      omnia_audio_set_prebuffer_auto_ms(uint32_t ms);
/* Подсказка Lossless-потока (>700 kbps) для авто-режима: первый underrun
 * PCM-кольца сразу поднимает порог до ms (0 — выключить). Задаёт радио
 * из задачи декодера по кодеку/битрейту кадра. */
void      omnia_audio_set_prebuffer_flac_ms(uint32_t ms);
bool      omnia_audio_prebuffer_is_auto(void);
uint32_t  omnia_audio_get_prebuffer_ms(void);

/* ── Телеметрия тракта для [DIAG] (omnia_diag.c, UART каждые 250 мс) ─────── */
typedef struct {
    bool     buffering;   /* true = REBUF: гейт закрыт, идёт буферизация */
    uint32_t target_ms;   /* текущий целевой порог (с адаптацией после underrun) */
    uint32_t underruns;   /* счётчик реальных опустошений PCM-кольца */
    uint32_t fill_ms;     /* заполнение PCM-кольца в мс при текущей Fs */
} omnia_audio_pcm_diag_t;
void      omnia_audio_pcm_get_diag(omnia_audio_pcm_diag_t *out);
/* Оценка заполнения I2S DMA в мс (байты, отданные драйверу, минус
 * проигранное по стене времени; потолок — весь DMA-пул 52 КиБ). */
uint32_t  omnia_audio_i2s_fill_ms(void);

/* ── Адресная подсветка 12x WS2812 и кардиоритм Standby «lub-dub» (RMT TX) ── */
typedef enum {
    OMNIA_LED_MODE_OBSIDIAN_CYAN = 0,
    OMNIA_LED_MODE_TUBE_AMBER    = 1,
    OMNIA_LED_MODE_STANDBY_HEART = 2,
    OMNIA_LED_MODE_OFF           = 3
} omnia_led_mode_t;

esp_err_t omnia_rgb_ring_init(void);
void      omnia_rgb_ring_set_mode(omnia_led_mode_t mode, float master_brightness_0_1);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_ESP32_H */
