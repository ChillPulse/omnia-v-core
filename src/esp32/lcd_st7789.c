/** @file lcd_st7789.c
 *  @brief Минимальный драйвер TENSTAR 2.8" ST7789 через 8-битную шину 8080 (esp_lcd_i80_bus).
 *         Медленные управляющие линии (RST, BL) выводятся через PCF8574T @ 0x27 по I2C,
 *         чтобы освободить прямые GPIO под MicroSD SPI3.
 *         Рисование текста — встроенный 5x7 шрифт (только заглавные латиница и цифры).
 *         Предназначен для стендовой проверки экрана до реализации полноценного LVGL UI.
 */

#include "lcd_st7789.h"
#include "omnia_pins.h"

#include <string.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "lcd_st7789";

#define LCD_H_RES      240
#define LCD_V_RES      320
#define LCD_BPP        16

/* Цвета RGB565 */
#define COLOR_BLACK    0x0000
#define COLOR_BLUE     0x001F
#define COLOR_GREEN    0x07E0
#define COLOR_RED      0xF800
#define COLOR_CYAN     0x07FF
#define COLOR_MAGENTA  0xF81F
#define COLOR_YELLOW   0xFFE0
#define COLOR_WHITE    0xFFFF
#define COLOR_ORANGE   0xFD20
#define COLOR_DARKBLUE 0x000F

/* ============================================================================
 *  Mini 5x7 bitmap font (A-Z, 0-9, space, dot, colon, minus, slash, equals)
 *  Каждый символ — 5 колонок по 7 строк. Бит 1 = пиксель цвета текста.
 * ========================================================================== */
static const uint8_t font5x7[95][7] = {
    /* 0x20 space */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x21 !     */ {0x00,0x00,0x2A,0x00,0x00,0x2A,0x00},
    /* 0x22 "     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x23 #     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x24 $     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x25 %     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x26 &     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x27 '     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x28 (     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x29 )     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x2A *     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x2B +     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x2C ,     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x2D -     */ {0x00,0x00,0x00,0x08,0x00,0x00,0x00},
    /* 0x2E .     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x2F /     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x30 0     */ {0x1E,0x2A,0x2A,0x2A,0x2A,0x2A,0x1E},
    /* 0x31 1     */ {0x08,0x18,0x28,0x08,0x08,0x08,0x3E},
    /* 0x32 2     */ {0x3E,0x02,0x02,0x3E,0x20,0x20,0x3E},
    /* 0x33 3     */ {0x3E,0x02,0x02,0x1E,0x02,0x02,0x3E},
    /* 0x34 4     */ {0x2A,0x2A,0x2A,0x3E,0x02,0x02,0x02},
    /* 0x35 5     */ {0x3E,0x20,0x20,0x3E,0x02,0x02,0x3E},
    /* 0x36 6     */ {0x3E,0x20,0x20,0x3E,0x2A,0x2A,0x3E},
    /* 0x37 7     */ {0x3E,0x02,0x02,0x04,0x08,0x08,0x08},
    /* 0x38 8     */ {0x3E,0x2A,0x2A,0x3E,0x2A,0x2A,0x3E},
    /* 0x39 9     */ {0x3E,0x2A,0x2A,0x3E,0x02,0x02,0x3E},
    /* 0x3A :     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x3B ;     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x3C <     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x3D =     */ {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00},
    /* 0x3E >     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x3F ?     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x40 @     */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x41 A     */ {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},
    /* 0x42 B     */ {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
    /* 0x43 C     */ {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},
    /* 0x44 D     */ {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},
    /* 0x45 E     */ {0x1F,0x10,0x10,0x1C,0x10,0x10,0x1F},
    /* 0x46 F     */ {0x1F,0x10,0x10,0x1C,0x10,0x10,0x10},
    /* 0x47 G     */ {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E},
    /* 0x48 H     */ {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    /* 0x49 I     */ {0x00,0x11,0x00,0x11,0x00,0x11,0x00},
    /* 0x4A J     */ {0x01,0x01,0x01,0x01,0x11,0x11,0x0E},
    /* 0x4B K     */ {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    /* 0x4C L     */ {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    /* 0x4D M     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x11},
    /* 0x4E N     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x11},
    /* 0x4F O     */ {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x50 P     */ {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    /* 0x51 Q     */ {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x52 R     */ {0x1E,0x11,0x11,0x1E,0x11,0x11,0x11},
    /* 0x53 S     */ {0x0E,0x11,0x10,0x0E,0x01,0x11,0x0E},
    /* 0x54 T     */ {0x00,0x11,0x00,0x11,0x00,0x11,0x00},
    /* 0x55 U     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x56 V     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x57 W     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x58 X     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x00},
    /* 0x59 Y     */ {0x11,0x11,0x11,0x0E,0x00,0x00,0x00},
    /* 0x5A Z     */ {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
};

/* PCF8574T I2C-расширитель для медленных линий дисплея */
static i2c_master_bus_handle_t  s_i2c_bus   = NULL;
static i2c_master_dev_handle_t  s_pcf_dev   = NULL;
static uint8_t                  s_pcf_state = 0xFF;  /* Все выходы вначале high (отключены) */

static esp_err_t pcf_write(uint8_t val)
{
    return i2c_master_transmit(s_pcf_dev, &val, 1, -1);
}

static esp_err_t pcf_pin_set(uint8_t pin, bool high)
{
    if (high)
        s_pcf_state |=  (1U << pin);
    else
        s_pcf_state &= ~(1U << pin);
    return pcf_write(s_pcf_state);
}

/* ============================================================================
 *  LCD Panel handles
 * ============================================================================ */
static esp_lcd_panel_io_handle_t  s_io_handle   = NULL;
static esp_lcd_panel_handle_t     s_panel_handle = NULL;

/* Буфер для одной строки пикселей (RGB565) */
static uint16_t s_line_buf[LCD_H_RES];

/* Текущие значения статуса */
static uint32_t s_fs_hz   = 0U;
static float    s_vol_db  = -24.0f;

/*----------------------------------------------------------------------------*/
static void lcd_draw_pixel(int16_t x, int16_t y, uint16_t color)
{
    if (x < 0 || x >= LCD_H_RES || y < 0 || y >= LCD_V_RES) return;
    esp_lcd_panel_draw_bitmap(s_panel_handle, x, y, x + 1, y + 1, &color);
}

static void lcd_fill_rect(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color)
{
    if (x0 > x1) { int16_t t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int16_t t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LCD_H_RES) x1 = LCD_H_RES;
    if (y1 > LCD_V_RES) y1 = LCD_V_RES;

    int w = x1 - x0;
    if (w <= 0) return;
    for (int i = 0; i < w; i++) s_line_buf[i] = color;
    for (int y = y0; y < y1; y++) {
        esp_lcd_panel_draw_bitmap(s_panel_handle, x0, y, x1, y + 1, s_line_buf);
    }
}

static void lcd_draw_char(int16_t x, int16_t y, char c, uint16_t color)
{
    if (c < 0x20 || c > 0x7A) return;
    const uint8_t *glyph = font5x7[c - 0x20];
    for (int row = 0; row < 7; row++) {
        uint8_t line = glyph[row];
        for (int col = 0; col < 5; col++) {
            if (line & (1 << (4 - col))) {
                lcd_draw_pixel(x + col, y + row, color);
            }
        }
    }
}

static void lcd_draw_text(int16_t x, int16_t y, const char *str, uint16_t color)
{
    while (*str) {
        lcd_draw_char(x, y, *str, color);
        x += 6;
        str++;
    }
}

/*----------------------------------------------------------------------------*/
static void lcd_draw_logo(void)
{
    const char *logo = "OMNIA";
    int x = (LCD_H_RES - 5 * 6 * (int)strlen(logo)) / 2;
    int y = 20;
    lcd_draw_text(x, y, logo, COLOR_WHITE);
    lcd_fill_rect(x, y + 9, x + 5 * 6 * (int)strlen(logo), y + 10, COLOR_CYAN);
}

static void lcd_draw_status(void)
{
    char buf[32];

    snprintf(buf, sizeof(buf), "Fs=%" PRIu32 " Hz", s_fs_hz);
    lcd_draw_text(10, 80, buf, COLOR_GREEN);

    snprintf(buf, sizeof(buf), "Vol=%.1f dB", s_vol_db);
    lcd_draw_text(10, 100, buf, COLOR_YELLOW);

    lcd_draw_text(10, 120, "8080-8P: OK", COLOR_CYAN);
    lcd_draw_text(10, 135, "ST7789: ACTIVE", COLOR_GREEN);
}

/*----------------------------------------------------------------------------*/
esp_err_t omnia_lcd_init(void)
{
    ESP_LOGI(TAG, "Инициализация ST7789 через 8080-шину (D0-D7=GPIO9-16, WR=GPIO38, DC=GPIO2, CS=GPIO17)");
    ESP_LOGI(TAG, "Управление RST/BL через PCF8574T @ 0x27 (I2C: SDA=GPIO18, SCL=GPIO21)");

    /* 1. I2C-шина для PCF8574T */
    i2c_master_bus_config_t i2c_bus_cfg = {
        .i2c_port = 0,
        .sda_io_num = OMNIA_ESP_I2C_SDA_GPIO,
        .scl_io_num = OMNIA_ESP_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &s_i2c_bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = OMNIA_PCF8574T_ADDR,
        .scl_speed_hz    = 100000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_pcf_dev));

    /* 2. LCD_CS через PCF8574T P1 — активен низким уровнем (выбираем дисплей) */
    ESP_ERROR_CHECK(pcf_pin_set(OMNIA_PCF8574T_PIN_LCD_CS, false));

    /* 3. Сброс дисплея через PCF8574T P0 (active low) */
    ESP_ERROR_CHECK(pcf_pin_set(OMNIA_PCF8574T_PIN_LCD_RST, false));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_ERROR_CHECK(pcf_pin_set(OMNIA_PCF8574T_PIN_LCD_RST, true));
    vTaskDelay(pdMS_TO_TICKS(10));

    /* 4. Конфигурация шины I80 (DC на прямом GPIO2, CS через PCF P1) */
    esp_lcd_i80_bus_handle_t i80_bus = NULL;
    esp_lcd_i80_bus_config_t i80_config = {
        .wr_gpio_num = OMNIA_ESP_LCD_WR_GPIO,
        .dc_gpio_num = OMNIA_ESP_LCD_DC_GPIO,
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .data_gpio_nums = {
            OMNIA_ESP_LCD_D0_GPIO,
            OMNIA_ESP_LCD_D1_GPIO,
            OMNIA_ESP_LCD_D2_GPIO,
            OMNIA_ESP_LCD_D3_GPIO,
            OMNIA_ESP_LCD_D4_GPIO,
            OMNIA_ESP_LCD_D5_GPIO,
            OMNIA_ESP_LCD_D6_GPIO,
            OMNIA_ESP_LCD_D7_GPIO,
        },
        .bus_width = 8,
        .max_transfer_bytes = LCD_H_RES * LCD_BPP / 8,
        .psram_trans_align = 64,
        .sram_trans_align = 4,
    };
    ESP_ERROR_CHECK(esp_lcd_new_i80_bus(&i80_config, &i80_bus));

    /* 5. Конфигурация IO панели (cs_gpio_num = -1, CS управляется через PCF8574T P1) */
    esp_lcd_panel_io_i80_config_t io_config = {
        .cs_gpio_num = -1,
        .dc_gpio_num = OMNIA_ESP_LCD_DC_GPIO,
        .spi_mode = 0,
        .pclk_hz = 20 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i80(i80_bus, &io_config, &s_io_handle));

    /* 5. Конфигурация панели ST7789 (reset_gpio_num = -1, сброс уже сделан через PCF) */
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1,
        .color_space = ESP_LCD_COLOR_SPACE_RGB,
        .bits_per_pixel = LCD_BPP,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(s_io_handle, &panel_config, &s_panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel_handle, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel_handle, true));

    /* 6. Подсветка через PCF8574T P3 (high = вкл) */
    ESP_ERROR_CHECK(pcf_pin_set(OMNIA_PCF8574T_PIN_LCD_BL, true));

    ESP_LOGI(TAG, "ST7789 инициализирован: %dx%d, 8080-шина 20 МГц, RST/BL через PCF8574T",
             LCD_H_RES, LCD_V_RES);
    return ESP_OK;
}

void omnia_lcd_show_test_pattern(void)
{
    if (!s_panel_handle) return;

    lcd_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, COLOR_BLACK);

    lcd_fill_rect(0, 0, LCD_H_RES, 3, COLOR_RED);
    lcd_fill_rect(0, LCD_V_RES - 3, LCD_H_RES, LCD_V_RES, COLOR_RED);
    lcd_fill_rect(0, 0, 3, LCD_V_RES, COLOR_RED);
    lcd_fill_rect(LCD_H_RES - 3, 0, LCD_H_RES, LCD_V_RES, COLOR_RED);

    lcd_draw_logo();
    lcd_draw_status();

    ESP_LOGI(TAG, "Тестовый паттерн на экране выведен");
}

void omnia_lcd_update_status(uint32_t fs_hz, float vol_db)
{
    s_fs_hz   = fs_hz;
    s_vol_db  = vol_db;
    omnia_lcd_show_test_pattern();
}
