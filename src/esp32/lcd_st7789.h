/** @file lcd_st7789.h
 *  @brief Минимальный драйвер TENSTAR 2.8" ST7789 через 8-битную шину 8080 (esp_lcd_i80_bus).
 *         Только для стендовой проверки экрана; полноценный LVGL UI — отдельный этап.
 */

#ifndef LCD_ST7789_H
#define LCD_ST7789_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Инициализация 8080-шины и панели ST7789. Вызывается из app_main() на Core 0. */
esp_err_t omnia_lcd_init(void);

/* Тестовый паттерн: цветные полосы + надпись OMNIA + заглушки Fs/Vol. */
void omnia_lcd_show_test_pattern(void);

/* Обновление строки статуса (Fs и Vol) из статуса AT32. */
void omnia_lcd_update_status(uint32_t fs_hz, float vol_db);

#ifdef __cplusplus
}
#endif

#endif /* LCD_ST7789_H */
