/** @file lcd_st7789.c
 *  @brief Минимальный драйвер TENSTAR 2.8" ST7789 через 8-битную шину 8080 (esp_lcd_i80_bus).
 *         Рисование текста — встроенный 5x7 шрифт (только заглавные латиница и цифры).
 *         Предназначен для стендовой проверки экрана до реализации полноценного LVGL UI.
 */

#include "lcd_st7789.h"
#include "omnia_pins.h"

#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_i80_bus.h"
#include "driver/gpio.h"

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
    /* 0x49 I     */ {0x00,0x11,0x00,0x11,0x00,0x11,0x00}, /* simplified */
    /* 0x4A J     */ {0x01,0x01,0x01,0x01,0x11,0x11,0x0E},
    /* 0x4B K     */ {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* simplified */
    /* 0x4C L     */ {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    /* 0x4D M     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x11}, /* simplified */
    /* 0x4E N     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x11}, /* simplified */
    /* 0x4F O     */ {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x50 P     */ {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    /* 0x51 Q     */ {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* simplified */
    /* 0x52 R     */ {0x1E,0x11,0x11,0x1E,0x11,0x11,0x11}, /* simplified */
    /* 0x53 S     */ {0x0E,0x11,0x10,0x0E,0x01,0x11,0x0E},
    /* 0x54 T     */ {0x00,0x11,0x00,0x11,0x00,0x11,0x00}, /* simplified */
    /* 0x55 U     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* 0x56 V     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* simplified */
    /* 0x57 W     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* simplified */
    /* 0x58 X     */ {0x11,0x11,0x11,0x11,0x11,0x11,0x00}, /* simplified */
    /* 0x59 Y     */ {0x11,0x11,0x11,0x0E,0x00,0x00,0x00}, /* simplified */
    /* 0x5A Z     */ {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
};

/* 'z' (0x7A) */
#define FONT_Z_IDX (0x7A - 0x20)

static esp_lcd_panel_io_handle_t s_io_handle   = NULL;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;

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
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > LCD_H_RES) x1 = LCD_H_RES; if (y1 > LCD_V_RES) y1 = LCD_V_RES;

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
        x += 6;  /* 5 пикселей символ + 1 интервал */
        str++;
    }
}

/*----------------------------------------------------------------------------*/
static void lcd_draw_logo(void)
{
    /* "OMNIA"large letters at top center */
    const char *logo = "OMNIA";
    int x = (LCD_H_RES - 5 * 6 * (int)strlen(logo)) / 2;
    int y = 20;
    lcd_draw_text(x, y, logo, COLOR_WHITE);

    /* Подчеркивание */
    lcd_fill_rect(x, y + 9, x + 5 * 6 * (int)strlen(logo), y + 10, COLOR_CYAN);
}

static void lcd_draw_status(void)
{
    char buf[32];

    /* Fs */
    snprintf(buf, sizeof(buf), "Fs=%u Hz", s_fs_hz);
    lcd_draw_text(10, 80, buf, COLOR_GREEN);

    /* Vol */
    snprintf(buf, sizeof(buf), "Vol=%.1f dB", s_vol_db);
    lcd_draw_text(10, 100, buf, COLOR_YELLOW);

    /* Статус шины */
    lcd_draw_text(10, 120, "8080-8P: OK", COLOR_CYAN);
    lcd_draw_text(10, 135, "ST7789: ACTIVE", COLOR_GREEN);
}

/*----------------------------------------------------------------------------*/
esp_err_t omnia_lcd_init(void)
{
    ESP_LOGI(TAG, "Инициализация ST7789 через 8080-шину (D0-D7=GPIO9-16, WR=GPIO38, DC=GPIO2, RST=GPIO39, CS=GPIO17, BL=GPIO21)");

    /* 1. Конфигурация шины I80 */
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
        .max_transfer_sz = LCD_H_RES * LCD_BPP / 8,  /* одна строка */
        .psram_trans_align = 64,
        .sram_trans_align = 4,
    };
    ESP_ERROR_CHECK(esp_lcd_new_i80_bus(&i80_config, &i80_bus));

    /* 2. Конфигурация IO панели */
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = OMNIA_ESP_LCD_CS_GPIO,
        .dc_gpio_num = OMNIA_ESP_LCD_DC_GPIO,
        .spi_mode = 0,
        .pclk_hz = 20 * 1000 * 1000,  /* 20 МГц, как указано в спецификации шины */
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i80(i80_bus, &io_config, &s_io_handle));

    /* 3. Конфигурация панели ST7789 */
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = OMNIA_ESP_LCD_RST_GPIO,
        .color_space = ESP_LCD_COLOR_SPACE_RGB565,
        .bits_per_pixel = LCD_BPP,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(s_io_handle, &panel_config, &s_panel_handle));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel_handle, true));  /* ST7789 часто требует инверсию */
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel_handle, true, false)); /*зеркалим по X при необходимости*/
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel_handle, true));

    /* 4. Подсветка BL на GPIO21 (PWM можно добавить позже, пока просто HIGH) */
    gpio_config_t bl_conf = {
        .pin_bit_mask = 1ULL << OMNIA_ESP_LCD_BL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&bl_conf);
    gpio_set_level(OMNIA_ESP_LCD_BL_GPIO, 1);

    ESP_LOGI(TAG, "ST7789 инициализирован: %dx%d, 8080-шина 20 МГц", LCD_H_RES, LCD_V_RES);
    return ESP_OK;
}

void omnia_lcd_show_test_pattern(void)
{
    if (!s_panel_handle) return;

    /* 1. Заливка чёрным */
    lcd_fill_rect(0, 0, LCD_H_RES, LCD_V_RES, COLOR_BLACK);

    /* 2. Граница */
    lcd_fill_rect(0, 0, LCD_H_RES, 3, COLOR_RED);
    lcd_fill_rect(0, LCD_V_RES - 3, LCD_H_RES, LCD_V_RES, COLOR_RED);
    lcd_fill_rect(0, 0, 3, LCD_V_RES, COLOR_RED);
    lcd_fill_rect(LCD_H_RES - 3, 0, LCD_H_RES, LCD_V_RES, COLOR_RED);

    /* 3. Логотип OMNIA */
    lcd_draw_logo();

    /* 4. Текущий статус */
    lcd_draw_status();

    ESP_LOGI(TAG, "Тестовый паттерн на экране выведен");
}

void omnia_lcd_update_status(uint32_t fs_hz, float vol_db)
{
    s_fs_hz   = fs_hz;
    s_vol_db  = vol_db;
    omnia_lcd_show_test_pattern();  /* Перерисовываем с новыми значениями */
}
