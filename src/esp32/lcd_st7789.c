/** @file lcd_st7789.c
 *  @brief Минимальный драйвер TENSTAR 2.8" ST7789 через 8-битную шину 8080 (esp_lcd_i80_bus).
 *
 *         Назначение — стендовая проверка экрана до реализации LVGL-интерфейса.
 *         Медленные управляющие линии (RST, CS, SD_CS) выведены на PCF8574T @ 0x27 по I2C,
 *         чтобы освободить прямые GPIO под MicroSD (SPI3).
 *         Подсветка — прямой GPIO17 через аппаратный LEDC (плавная яркость 0..100 %).
 *
 *         Совместимость: ESP-IDF v5.3 (CI, esp-idf-ci-action) и v5.4 (PlatformIO 6.10.0).
 *         Используются только стабильные поля esp_lcd_i80_bus_config_t /
 *         esp_lcd_panel_io_i80_config_t; в вызовах применяются designated initializers,
 *         поэтому обязательные pclk_hz / trans_queue_depth / dc_levels заданы явно.
 *
 *         Текст рисуется встроенным шрифтом 5x7 (заглавная латиница, цифры, символы)
 *         во внутренний кадровый буфер и выводится одним DMA-транзакцией на панель,
 *         что даёт корректный и быстрый вывод вместо попиксельного draw_bitmap.
 */

#include "lcd_st7789.h"
#include "omnia_pins.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "lcd_st7789";

#define LCD_H_RES           240
#define LCD_V_RES           320
#define LCD_BPP             16
/* Передача в I80 полосами по 16 строк (240×16×2 = 7680 Б во внутренней DMA):
 * полный кадровый буфер 150 КБ лежит в PSRAM и не съедает внутреннюю SRAM
 * (экономия 142.5 КБ, запас под Wi-Fi/lwIP/TLS и будущий LVGL 60 FPS). */
#define LCD_STRIP_LINES     16
#define LCD_STRIP_BYTES     (LCD_H_RES * LCD_STRIP_LINES * (LCD_BPP / 8))

/* Тактирование: I2S LCD_CAM даёт PCLK = 160 МГц / (2 * (2 * pclk_prescale)).
 * 160 МГц / 16 = 10 МГц — надёжно для ESP32-S3 + ST7789 через буфер;
 * при коротких проводах и 74HC245 с 3.3 В можно поднять до 20 МГц (prescale = 4). */
#define LCD_DEFAULT_PCLK_HZ (10 * 1000 * 1000)

#define LCD_CS_SETUP_MS     50      /* пауза после CS=LOW, чтобы линии стабилизировались */

/* Цвета RGB565 */
#define COLOR_BLACK     0x0000
#define COLOR_WHITE     0xFFFF
#define COLOR_RED       0xF800
#define COLOR_GREEN     0x07E0
#define COLOR_CYAN      0x07FF
#define COLOR_YELLOW    0xFFE0
#define COLOR_ORANGE    0xFD20

/* ============================================================================
 *  Шрифт 5x7 (по 7 строк на символ, старшие 5 бит = колонки).
 *  Буквы с кириллицей, не имеющие латинского аналога, добавлены в конец (см. glyph()).
 * ========================================================================== */
static const uint8_t font5x7[][7] = {
    /* A */ {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* B */ {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    /* C */ {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
    /* D */ {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},
    /* E */ {0x1F, 0x10, 0x10, 0x1C, 0x10, 0x10, 0x1F},
    /* F */ {0x1F, 0x10, 0x10, 0x1C, 0x10, 0x10, 0x10},
    /* G */ {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E},
    /* H */ {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    /* I */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F},
    /* J */ {0x01, 0x01, 0x01, 0x01, 0x11, 0x11, 0x0E},
    /* K */ {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
    /* L */ {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    /* M */ {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
    /* N */ {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
    /* O */ {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* P */ {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    /* Q */ {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
    /* R */ {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    /* S */ {0x0E, 0x11, 0x10, 0x0E, 0x01, 0x11, 0x0E},
    /* T */ {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    /* U */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
    /* V */ {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    /* W */ {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},
    /* X */ {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    /* Y */ {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
    /* Z */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    /* 0 */ {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
    /* 1 */ {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    /* 2 */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
    /* 3 */ {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    /* 4 */ {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
    /* 5 */ {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    /* 6 */ {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
    /* 7 */ {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    /* 8 */ {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
    /* 9 */ {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    /* . */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},
    /* , */ {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08},
    /* : */ {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},
    /* - */ {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
    /* + */ {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
    /* / */ {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    /* % */ {0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13},
    /* = */ {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
    /* _ */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
    /* ( */ {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
    /* ) */ {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    /* ! */ {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
    /* ? */ {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
    /* space */ {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
};
/* Индексы начала блоков: A..Z (26), 0..9 (10), затем A+36.. — пунктуация. */
#define GLYPH_LETTERS   26
#define GLYPH_DIGITS    10
#define GLYPH_PUNCT_OFF (GLYPH_LETTERS + GLYPH_DIGITS)
#define GLYPH_SPACE     ((int)(sizeof(font5x7) / sizeof(font5x7[0])) - 1)

/*----------------------------------------------------------------------------*/
static i2c_master_bus_handle_t   s_i2c_bus   = NULL;
static i2c_master_dev_handle_t   s_pcf_dev   = NULL;
static uint8_t                   s_pcf_state = 0xFFU;   /* все выходы в Hi-Z/вход */
static bool                      s_pcf_ready = false;

static esp_lcd_panel_io_handle_t s_io_handle    = NULL;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;

/* Кадровый буфер 240x320 RGB565 в Octal PSRAM (~150 КБ) + буфер полосы DMA
 * (7.5 КБ во внутренней SRAM) для передачи по шине I80. */
static uint16_t *s_fb        = NULL;
static uint16_t *s_dma_strip = NULL;
static size_t    s_fb_len    = 0U;
static SemaphoreHandle_t s_flush_done = NULL;

static uint32_t s_fs_hz      = 0U;
static float    s_vol_db     = -24.0f;
static bool     s_muted      = true;
static uint8_t  s_lcd_bl_pct = 100U;  /* запрошенная яркость 0..100 % */
static bool     s_bl_pwm_ready = false;

/*----------------------------------------------------------------------------*/
static esp_err_t pcf_write_u8(uint8_t val)
{
    if (!s_pcf_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit(s_pcf_dev, &val, 1, -1);
}

/* Панель CS активна низким уровнем. Экран должен держать CS=LOW уже при старте
 * инициализации: PCF после включения питания читается как 0xFF (LED/CS Hi-Z),
 * поэтому сначала явно выставляем все линии в известное состояние. */
esp_err_t omnia_lcd_pcf_set(uint8_t pin, bool high)
{
    if (!s_pcf_ready || pin > 7U) return ESP_ERR_INVALID_ARG;
    if (high) s_pcf_state |=  (uint8_t)(1U << pin);
    else      s_pcf_state &= (uint8_t)~(1U << pin);
    return pcf_write_u8(s_pcf_state);
}

/* Подсветка на GPIO17 через LEDC. PCF8574T ШИМ не умеет — поэтому линия
 * перенесена на прямой вывод (транзистор подсветки уже на плате дисплея). */
static esp_err_t bl_pwm_init(void)
{
    const ledc_timer_config_t tcfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = OMNIA_ESP_LCD_BL_PWM_BITS,
        .timer_num       = OMNIA_ESP_LCD_BL_PWM_LEDC_TIMER,
        .freq_hz         = OMNIA_ESP_LCD_BL_PWM_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&tcfg);
    if (err != ESP_OK) return err;

    const ledc_channel_config_t ccfg = {
        .gpio_num   = OMNIA_ESP_LCD_BL_PWM_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = OMNIA_ESP_LCD_BL_PWM_LEDC_CH,
        .timer_sel  = OMNIA_ESP_LCD_BL_PWM_LEDC_TIMER,
        .duty       = 0,          /* старт с погашенной подсветкой */
        .hpoint     = 0,
        .intr_type  = LEDC_INTR_DISABLE,
    };
    err = ledc_channel_config(&ccfg);
    if (err == ESP_OK) s_bl_pwm_ready = true;
    return err;
}

esp_err_t omnia_lcd_set_backlight(uint8_t percent)
{
    if (percent > 100U) percent = 100U;
    s_lcd_bl_pct = percent;
    if (!s_bl_pwm_ready) {
        /* До инициализации ШИМ — не ошибка: яркость применится после init. */
        return ESP_ERR_INVALID_STATE;
    }
    /* 0..100 % -> 0..(2^bits - 1). Яркость 0 = полностью погашено. */
    const uint32_t max_duty = (1UL << 11) - 1UL;
    const uint32_t duty = ((uint32_t)percent * max_duty) / 100U;
    return ledc_set_duty(LEDC_LOW_SPEED_MODE, OMNIA_ESP_LCD_BL_PWM_LEDC_CH, duty) == ESP_OK
               ? ledc_update_duty(LEDC_LOW_SPEED_MODE, OMNIA_ESP_LCD_BL_PWM_LEDC_CH)
               : ESP_FAIL;
}

uint8_t omnia_lcd_get_backlight(void)
{
    return s_lcd_bl_pct;
}

bool omnia_lcd_backlight_ready(void)
{
    return s_bl_pwm_ready;
}

/*----------------------------------------------------------------------------*/
static const uint8_t *glyph_for(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return font5x7[c - 'A'];
    if (c >= '0' && c <= '9') return font5x7[GLYPH_LETTERS + (c - '0')];
    switch (c) {
    case ' ': return font5x7[GLYPH_SPACE];
    case '.': return font5x7[GLYPH_PUNCT_OFF + 0];
    case ',': return font5x7[GLYPH_PUNCT_OFF + 1];
    case ':': return font5x7[GLYPH_PUNCT_OFF + 2];
    case '-': return font5x7[GLYPH_PUNCT_OFF + 3];
    case '+': return font5x7[GLYPH_PUNCT_OFF + 4];
    case '/': return font5x7[GLYPH_PUNCT_OFF + 5];
    case '%': return font5x7[GLYPH_PUNCT_OFF + 6];
    case '=': return font5x7[GLYPH_PUNCT_OFF + 7];
    case '_': return font5x7[GLYPH_PUNCT_OFF + 8];
    case '(': return font5x7[GLYPH_PUNCT_OFF + 9];
    case ')': return font5x7[GLYPH_PUNCT_OFF + 10];
    case '!': return font5x7[GLYPH_PUNCT_OFF + 11];
    case '?': return font5x7[GLYPH_PUNCT_OFF + 12];
    default:  return font5x7[GLYPH_SPACE];
    }
}

static void fb_fill_rect(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color)
{
    if (!s_fb) return;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LCD_H_RES) x1 = LCD_H_RES;
    if (y1 > LCD_V_RES) y1 = LCD_V_RES;
    for (int y = y0; y < y1; ++y) {
        uint16_t *row = &s_fb[(size_t)y * LCD_H_RES + x0];
        for (int x = x0; x < x1; ++x) *row++ = color;
    }
}

static void fb_put_pixel(int16_t x, int16_t y, uint16_t color)
{
    if (!s_fb || x < 0 || y < 0 || x >= LCD_H_RES || y >= LCD_V_RES) return;
    s_fb[(size_t)y * LCD_H_RES + x] = color;
}

static void fb_text(int16_t x, int16_t y, const char *str, uint16_t color, uint8_t scale)
{
    if (!str || scale == 0U) return;
    for (const char *p = str; *p; ++p) {
        const uint8_t *g = glyph_for(*p);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (g[row] & (1U << (4 - col))) {
                    for (int dy = 0; dy < scale; ++dy) {
                        for (int dx = 0; dx < scale; ++dx) {
                            fb_put_pixel((int16_t)(x + col * scale + dx),
                                         (int16_t)(y + row * scale + dy), color);
                        }
                    }
                }
            }
        }
        x = (int16_t)(x + 6 * scale);
    }
}

/*----------------------------------------------------------------------------*/
static bool on_flush_done(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata,
                          void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_flush_done) xSemaphoreGiveFromISR(s_flush_done, &woken);
    return woken == pdTRUE;
}

esp_err_t omnia_lcd_flush(void)
{
    if (!s_panel_handle || !s_fb || !s_dma_strip) return ESP_ERR_INVALID_STATE;
    if (s_flush_done) (void)xSemaphoreTake(s_flush_done, 0);
    for (int y = 0; y < LCD_V_RES; y += LCD_STRIP_LINES) {
        const int lines = (y + LCD_STRIP_LINES <= LCD_V_RES)
            ? LCD_STRIP_LINES : (LCD_V_RES - y);
        const size_t bytes = (size_t)LCD_H_RES * (size_t)lines * sizeof(uint16_t);
        memcpy(s_dma_strip, s_fb + (size_t)y * LCD_H_RES, bytes);
        esp_err_t err = esp_lcd_panel_draw_bitmap(
            s_panel_handle, 0, y, LCD_H_RES, y + lines, s_dma_strip);
        if (err != ESP_OK) return err;
        /* Ждём DMA-транзакцию полосы до следующей копии из PSRAM. */
        if (s_flush_done &&
            xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(500)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

/*----------------------------------------------------------------------------*/
static void render_screen(void)
{
    fb_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, COLOR_BLACK);
    fb_fill_rect(0, 0, LCD_H_RES, 3, COLOR_RED);
    fb_fill_rect(0, LCD_V_RES - 3, LCD_H_RES, LCD_V_RES, COLOR_RED);
    fb_fill_rect(0, 0, 3, LCD_V_RES, COLOR_RED);
    fb_fill_rect(LCD_H_RES - 3, 0, LCD_H_RES, LCD_V_RES, COLOR_RED);

    fb_text(20, 16, "OMNIA", COLOR_WHITE, 4);
    fb_fill_rect(20, 48, LCD_H_RES - 20, 50, COLOR_CYAN);

    char line[40];
    snprintf(line, sizeof(line), "DISP 240X320 8080-8P");
    fb_text(12, 64, line, COLOR_CYAN, 1);
    fb_text(12, 84, "ST7789 OK", COLOR_GREEN, 1);
    fb_text(12, 104, "RST CS = PCF, BL = PWM", COLOR_ORANGE, 1);

    if (s_fs_hz > 0U) snprintf(line, sizeof(line), "FS %" PRIu32 " HZ", s_fs_hz);
    else              snprintf(line, sizeof(line), "FS -- WAIT AT32");
    fb_text(12, 200, line, COLOR_YELLOW, 2);

    snprintf(line, sizeof(line), "VOL %.1f DB", (double)s_vol_db);
    fb_text(12, 240, line, COLOR_WHITE, 2);
    fb_text(12, 288, s_muted ? "STATE: MUTE" : "STATE: PLAY",
            s_muted ? COLOR_RED : COLOR_GREEN, 2);
}

/*----------------------------------------------------------------------------*/
esp_err_t omnia_lcd_init(void)
{
    if (s_panel_handle) return ESP_OK;
    ESP_LOGI(TAG, "ST7789 8080-8P: D0-D7=GPIO%d..%d, WR=GPIO%d, DC=GPIO%d",
             OMNIA_ESP_LCD_D0_GPIO, OMNIA_ESP_LCD_D7_GPIO,
             OMNIA_ESP_LCD_WR_GPIO, OMNIA_ESP_LCD_DC_GPIO);
    ESP_LOGI(TAG, "RST/CS/BL через PCF8574T @0x%02X (I2C SDA=GPIO%d, SCL=GPIO%d)",
             OMNIA_PCF8574T_ADDR, OMNIA_ESP_I2C_SDA_GPIO, OMNIA_ESP_I2C_SCL_GPIO);

    /* 1. I2C-шина и PCF8574T */
    const i2c_master_bus_config_t i2c_bus_cfg = {
        .i2c_port  = I2C_NUM_0,                /* отдельный контроллер под PCF8574T */
        .sda_io_num = OMNIA_ESP_I2C_SDA_GPIO,
        .scl_io_num = OMNIA_ESP_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&i2c_bus_cfg, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C init: %s (PCF8574T без питания/не подключён?)", esp_err_to_name(err));
        return err;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = OMNIA_PCF8574T_ADDR,
        .scl_speed_hz    = 100000,
    };
    err = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_pcf_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCF8574T add: %s", esp_err_to_name(err));
        return err;
    }

    /* Проверяем, что расширитель отвечает на шине, иначе панель не сбросить.
     * i2c_master_probe (IDF 5.3+) делает address+R/W и проверяет ACK — безопаснее чтения PCF. */
    err = i2c_master_probe(s_i2c_bus, OMNIA_PCF8574T_ADDR, 50);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCF8574T @0x%02X не отвечает: %s (проверьте A0-A2, питание и подтяжки I2C)",
                 OMNIA_PCF8574T_ADDR, esp_err_to_name(err));
        return err;
    }
    s_pcf_state = 0xFFU;   /* после включения PCF читается как 0xFF (линии — входы) */
    s_pcf_ready = true;

    /* 2. ШИМ подсветки поднимаем ДО включения панели: при старте 0 %, чтобы
     *    не было вспышки белым на неинициализированном экране. */
    esp_err_t bl_err = bl_pwm_init();
    if (bl_err != ESP_OK) {
        ESP_LOGW(TAG, "ШИМ подсветки GPIO%d: %s (экран будет без регулировки яркости)",
                 (int)OMNIA_ESP_LCD_BL_PWM_GPIO, esp_err_to_name(bl_err));
    }

    /* 3. Захват панели: CS=LOW (активна), RST=LOW, подсветка пока выключена. */
    ESP_RETURN_ON_ERROR(omnia_lcd_pcf_set(OMNIA_PCF8574T_PIN_LCD_CS, false), TAG, "LCD_CS");
    if (s_bl_pwm_ready) {
        (void)omnia_lcd_set_backlight(0U);
    }
    ESP_RETURN_ON_ERROR(omnia_lcd_pcf_set(OMNIA_PCF8574T_PIN_LCD_RST, false), TAG, "LCD_RST");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(omnia_lcd_pcf_set(OMNIA_PCF8574T_PIN_LCD_RST, true), TAG, "LCD_RST");
    vTaskDelay(pdMS_TO_TICKS(LCD_CS_SETUP_MS));

    /* 3. Шина I80. max_transfer_bytes = кадр целиком, чтобы отдать его одним DMA-транзакцией. */
    esp_lcd_i80_bus_handle_t i80_bus = NULL;
    const esp_lcd_i80_bus_config_t bus_cfg = {
        .dc_gpio_num = OMNIA_ESP_LCD_DC_GPIO,
        .wr_gpio_num = OMNIA_ESP_LCD_WR_GPIO,
        .clk_src     = LCD_CLK_SRC_DEFAULT,
        .data_gpio_nums = {
            OMNIA_ESP_LCD_D0_GPIO, OMNIA_ESP_LCD_D1_GPIO,
            OMNIA_ESP_LCD_D2_GPIO, OMNIA_ESP_LCD_D3_GPIO,
            OMNIA_ESP_LCD_D4_GPIO, OMNIA_ESP_LCD_D5_GPIO,
            OMNIA_ESP_LCD_D6_GPIO, OMNIA_ESP_LCD_D7_GPIO,
        },
        .bus_width          = 8,
        .max_transfer_bytes = LCD_STRIP_BYTES,
        .psram_trans_align  = 64,
        .sram_trans_align   = 4,
    };
    err = esp_lcd_new_i80_bus(&bus_cfg, &i80_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I80 bus: %s", esp_err_to_name(err));
        return err;
    }

    /* 4. IO панели. CS на PCF8574T -> cs_gpio_num = -1 (шина занята одним устройством).
     *    DC: команда = 0, данные = 1. pclk_hz и trans_queue_depth обязательны в v5.3/v5.4. */
    s_flush_done = xSemaphoreCreateBinary();
    if (!s_flush_done) return ESP_ERR_NO_MEM;

    const esp_lcd_panel_io_i80_config_t io_cfg = {
        .cs_gpio_num       = -1,
        .pclk_hz           = LCD_DEFAULT_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_flush_done,
        .user_ctx          = NULL,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
        .dc_levels = {
            .dc_idle_level  = 0,
            .dc_cmd_level   = 0,
            .dc_dummy_level = 0,
            .dc_data_level  = 1,
        },
    };
    err = esp_lcd_new_panel_io_i80(i80_bus, &io_cfg, &s_io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I80 panel io: %s", esp_err_to_name(err));
        return err;
    }

    /* 5. Панель ST7789. Сброс уже выполнен через PCF -> reset_gpio_num = -1.
     *    Для TENSTAR 2.8" нужны mirror(true,false) и invert_color(true). */
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = LCD_BPP,
    };
    err = esp_lcd_new_panel_st7789(s_io_handle, &panel_cfg, &s_panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ST7789 panel: %s", esp_err_to_name(err));
        return err;
    }

    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel_handle), TAG, "panel_init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel_handle, true), TAG, "invert");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(s_panel_handle, true, false), TAG, "mirror");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel_handle, true), TAG, "disp_on");

    /* 6. Полный кадровый буфер — в PSRAM (150 КБ), короткий DMA-буфер полосы
     *    (7.5 КБ) — во внутренней DMA-SRAM (I80 читает напрямую из DMA). */
    s_fb_len = (size_t)LCD_H_RES * LCD_V_RES;
    s_fb = heap_caps_malloc(s_fb_len * sizeof(uint16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb) {
        ESP_LOGE(TAG, "Нет %u КБ PSRAM под кадровый буфер",
                 (unsigned)(s_fb_len * sizeof(uint16_t) / 1024U));
        return ESP_ERR_NO_MEM;
    }
    s_dma_strip = heap_caps_malloc(LCD_STRIP_BYTES,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (!s_dma_strip) {
        ESP_LOGE(TAG, "Нет %u Б внутренней DMA SRAM под полосу LCD",
                 (unsigned)LCD_STRIP_BYTES);
        heap_caps_free(s_fb);
        s_fb = NULL;
        return ESP_ERR_NO_MEM;
    }
    for (size_t i = 0; i < s_fb_len; ++i) s_fb[i] = COLOR_BLACK;

    /* 7. Подсветка */
    if (s_bl_pwm_ready) {
        (void)omnia_lcd_set_backlight(100U);
    }

    ESP_LOGI(TAG, "ST7789 %dx%d запущен: PCLK=%d МГц, кадр %u КБ (PSRAM), DMA-полоса %u Б",
             LCD_H_RES, LCD_V_RES, LCD_DEFAULT_PCLK_HZ / 1000000,
             (unsigned)(s_fb_len * sizeof(uint16_t) / 1024U),
             (unsigned)LCD_STRIP_BYTES);
    return ESP_OK;
}

/*----------------------------------------------------------------------------*/
void omnia_lcd_show_test_pattern(void)
{
    if (!s_panel_handle || !s_fb) return;
    render_screen();
    esp_err_t err = omnia_lcd_flush();
    if (err != ESP_OK) ESP_LOGW(TAG, "flush: %s", esp_err_to_name(err));
    ESP_LOGI(TAG, "Тестовый паттерн выведен");
}

void omnia_lcd_update_status(uint32_t fs_hz, float vol_db)
{
    s_fs_hz  = fs_hz;
    s_vol_db = vol_db;
    omnia_lcd_show_test_pattern();
}

void omnia_lcd_set_mute(bool muted)
{
    if (s_muted == muted) return;
    s_muted = muted;
    omnia_lcd_show_test_pattern();
}

/* ============================================================================
 *  Публичный мини-API для будущего UI (до внедрения LVGL).
 *  Все функции рисуют в кадровый буфер; на экран вывод вызовет omnia_lcd_flush()
 *  или omnia_lcd_commit() (flush с защитой от отсутствия панели).
 * ========================================================================== */
void omnia_lcd_fill(uint16_t color)
{
    fb_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, color);
}

void omnia_lcd_rect(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color)
{
    fb_fill_rect(x0, y0, x1, y1, color);
}

void omnia_lcd_text(int16_t x, int16_t y, const char *utf8, uint16_t color, uint8_t scale)
{
    fb_text(x, y, utf8, color, scale);
}

void omnia_lcd_commit(void)
{
    if (s_panel_handle && s_fb) (void)omnia_lcd_flush();
}
