/** @file lcd_st7789.h
 *  @brief Минимальный драйвер TENSTAR 2.8" ST7789 через 8-битную шину 8080 (esp_lcd_i80_bus).
 *         Только для стендовой проверки экрана; полноценный LVGL UI — отдельный этап.
 *
 *         Медленные линии: LCD_CS / LCD_RST / SD_CS — через PCF8574T @ 0x27 (I2C).
 *         Подсветка: GPIO17 через аппаратный LEDC (плавная яркость 0..100 %).
 *         Шина данных: D0..D7 = GPIO9..16, WR = GPIO38, DC = GPIO2.
 *         Кадровый буфер 240x320 RGB565 (~150 КБ) выделяется во внутренней SRAM (DMA).
 *
 *         ВНИМАНИЕ: модуль питается от 3.3 В, ESP32-S3 GPIO после сброса — Hi-Z;
 *         линии D0..D7/WR/DC/RD подключать через буфер 74HC245 (VCC=3.3 В, OE=GND).
 */

#ifndef LCD_ST7789_H
#define LCD_ST7789_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Инициализация I2C/PCF8574T, 8080-шины и панели ST7789. Вызывается из app_main().
 * Возвращает ESP_ERR_INVALID_STATE/ESP_ERR_NOT_FOUND, если PCF8574T не отвечает —
 * без расширителя панель не сбросить, приложение должно продолжать работу без LCD. */
esp_err_t omnia_lcd_init(void);

/* Тестовый паттерн: рамка, логотип OMNIA и заглушки Fs/Vol. */
void omnia_lcd_show_test_pattern(void);

/* Обновление строки статуса (Fs и Vol) из телеметрии AT32. */
void omnia_lcd_update_status(uint32_t fs_hz, float vol_db);

/* Индикация MUTE (перерисовывает только при изменении состояния). */
void omnia_lcd_set_mute(bool muted);

/* Подсветка: 0..100 % через ШИМ (LEDC, GPIO17). 0 = полностью погашено.
 * До omnia_lcd_init() вернёт ESP_ERR_INVALID_STATE (ШИМ ещё не настроен). */
esp_err_t omnia_lcd_set_backlight(uint8_t percent);

/* Текущая заданная яркость 0..100 % (для Web-UI). */
uint8_t omnia_lcd_get_backlight(void);

/* Готов ли канал ШИМ подсветки (экран подключён и настроен). Если false,
 * set_backlight() запоминает значение, но применить его пока некуда. */
bool omnia_lcd_backlight_ready(void);

/* Прямое управление выводом PCF8574T (например, LCD_CS). */
esp_err_t omnia_lcd_pcf_set(uint8_t pin, bool high);

/* Вывести кадровый буфер на панель и дождаться завершения DMA. */
esp_err_t omnia_lcd_flush(void);

/* Мини-API рисования в буфер (для будущего UI; вызывать затем omnia_lcd_commit). */
void omnia_lcd_fill(uint16_t color);
void omnia_lcd_rect(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint16_t color);
void omnia_lcd_text(int16_t x, int16_t y, const char *ascii, uint16_t color, uint8_t scale);
void omnia_lcd_commit(void);

#ifdef __cplusplus
}
#endif

#endif /* LCD_ST7789_H */
