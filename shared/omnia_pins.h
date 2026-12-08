/**
 * @file    omnia_pins.h
 * @brief   Проектная карта пинов OMNIA v2.2 (24-Bit Direct).
 *          Требуется сверка конкретных плат, GPIO при сбросе и периферийных ремапов;
 *          таблица не является проверенной монтажной схемой.
 *
 *  КЛЮЧЕВЫЕ ОСОБЕННОСТИ РАЗВОДКИ v2.2:
 *    - Полный отказ от внешних мультиплексоров: каждый интерфейс подключён к своему выделенному
 *      аппаратному контроллеру МК напрямую (сквозной 24-битный тракт в 32-битных слотах I2S).
 *    - Планируемый USB Host MSC ESP32-S3 на GPIO19/20; штатный USB-C YD уже на этих линиях,
 *      топология внешнего USB-A, VBUS и защита требуют отдельной разработки.
 *    - Выделенный порт USB-DAC UAC1 Async 24-bit (48 / 44.1 кГц) на AT32F403 (PA11/PA12)
 *      с включаемым Авто-триггером +5V (PB9 + контроль пакетов USB SOF).
 *    - Прямой 24-битный вход Bluetooth (SJR-BTM334 QCC3034 aptX-HD / BT401) на порту I2S3 Slave RX
 *      (PA15/PB3/PB5) + студийный ресемплер Farrow ASRC + мост метаданных UART4 (PA0/PA1) + PA2 Reset.
 *    - Раздельное полноценное управление усилителем мощности (УМЗЧ) и линейным выходом ЦАПа:
 *        * PB0 = DAC_XSMT      — цифровой Soft-Mute ЦАПа PCM5102A;
 *        * PB8 = AUDIO_RELAY   — сигнальное реле Anti-Pop (K1) линейного выхода ЦАПа;
 *        * PB2 = AMP_PWR_RELAY — отдельное реле включения питания УМЗЧ / БП усилителя (K2 / SSR);
 *        * PB4 = AMP_MUTE_OUT  — отдельный пин управления входом MUTE / CMUTE / SDZ
 *                                плат TPA3116D2 / TPA3221 (настраивается в Сервисном меню:
 *                                Active-LOW Push-Pull, Active-LOW Open-Drain или Active-HIGH Push-Pull!).
 *    - Опциональная SPI NOR Flash предусмотрена в ТЗ; распиновка U3 не подтверждена.
 *      Автоопрос и запись пресетов отключены до проверки схемы и защиты Flash.
 */

#ifndef OMNIA_PINS_H
#define OMNIA_PINS_H

/* ========================================================================== *
 *  ЧАСТЬ 1. ESP32-S3-N16R8 DevKitC-1 (44-pin, Octal PSRAM 8 МБ = GPIO35..37)
 *  ЗАПРЕЩЁННЫЕ ПИНЫ (Octal PSRAM + SPI Flash): GPIO26 .. GPIO37 (НЕ ТРОГАТЬ!)
 * ========================================================================== */

/* --- Выделенный порт USB-A Host MSC (флешки / внешние диски FAT32/exFAT) --- */
#define OMNIA_ESP_USB_DM_GPIO           19      /* USB D-; уже подключён к штатному USB-C YD */
#define OMNIA_ESP_USB_DP_GPIO           20      /* USB D+; отдельный USB-A требует решения топологии */

/* --- Экран TENSTAR 2.8\" ST7789 (параллельная шина 8080 8-bit I80 LCD_CAM DMA) --- */
/* Подключение по 8-битной шине 8080 через разъём 8080-8P на плате дисплея.
 * Перемычки IM0/IM1/IM2 установлены в положение P8 (IM0=1, IM1=0, IM2=0).
 * RD завязан на 3.3V (чтение не используется). */
#define OMNIA_ESP_LCD_D0_GPIO           9       /* D0  -> GPIO9  */
#define OMNIA_ESP_LCD_D1_GPIO           10      /* D1  -> GPIO10 */
#define OMNIA_ESP_LCD_D2_GPIO           11      /* D2  -> GPIO11 */
#define OMNIA_ESP_LCD_D3_GPIO           12      /* D3  -> GPIO12 */
#define OMNIA_ESP_LCD_D4_GPIO           13      /* D4  -> GPIO13 */
#define OMNIA_ESP_LCD_D5_GPIO           14      /* D5  -> GPIO14 */
#define OMNIA_ESP_LCD_D6_GPIO           15      /* D6  -> GPIO15 (было SD_MOSI, SD отключён) */
#define OMNIA_ESP_LCD_D7_GPIO           16      /* D7  -> GPIO16 (было SD_SCK, SD отключён) */
#define OMNIA_ESP_LCD_WR_GPIO           38      /* WR  -> GPIO38 (строб записи, до 20 МГц DMA) */
#define OMNIA_ESP_LCD_DC_GPIO           2       /* DC  -> GPIO2  (было I2C SDA, I2C перенесён) */
#define OMNIA_ESP_LCD_RST_GPIO          39      /* RST -> GPIO39 (было I2C SCL, I2C перенесён) */
#define OMNIA_ESP_LCD_BL_GPIO           21      /* BL  -> GPIO21 (ШИМ подсветки, не strapping) */
#define OMNIA_ESP_LCD_CS_GPIO           17      /* CS  -> GPIO17 (было SD_CS, SD отключён) */
/* RD -> 3.3V (подтяжка к питанию, чтение не используется) */

/* Слот MicroSD отключён (опциональная будущая функция, прошивка чтения не реализована).
 * Пины GPIO15-18 перераспределены под дисплей и I2C. */

/* --- Шина I2C (датчик освещённости BH1750, адрес 0x23) --- */
/* Перенесена с GPIO2/39 на GPIO18/47 в пользу 8-битной шины дисплея. */
#define OMNIA_ESP_I2C_SDA_GPIO          18      /* SDA -> GPIO18 (было SD_MISO, SD отключён) */
#define OMNIA_ESP_I2C_SCL_GPIO          47      /* SCL -> GPIO47 (было LCD D7, D7 перенесён на GPIO16)
