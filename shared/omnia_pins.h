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
/* Быстрая шина данных: D0-D7 = GPIO9-16, WR = GPIO38, DC = GPIO2 (прямые, быстрые).
 * Медленные управляющие линии через PCF8574T @ 0x27 по I2C (GPIO18 SDA, GPIO21 SCL):
 *   P0 = LCD_RST, P1 = LCD_CS, P3 = LCD_BL.
 * LCD_CS на PCF P1 (переключается один раз при инициализации, не нужен прямой GPIO).
 * RD завязан на 3.3V (чтение не используется). */
#define OMNIA_ESP_LCD_D0_GPIO           9       /* D0  -> GPIO9  */
#define OMNIA_ESP_LCD_D1_GPIO           10      /* D1  -> GPIO10 */
#define OMNIA_ESP_LCD_D2_GPIO           11      /* D2  -> GPIO11 */
#define OMNIA_ESP_LCD_D3_GPIO           12      /* D3  -> GPIO12 */
#define OMNIA_ESP_LCD_D4_GPIO           13      /* D4  -> GPIO13 */
#define OMNIA_ESP_LCD_D5_GPIO           14      /* D5  -> GPIO14 */
#define OMNIA_ESP_LCD_D6_GPIO           15      /* D6  -> GPIO15 */
#define OMNIA_ESP_LCD_D7_GPIO           16      /* D7  -> GPIO16 */
#define OMNIA_ESP_LCD_WR_GPIO           38      /* WR  -> GPIO38 (строб записи, до 20 МГц DMA) */
#define OMNIA_ESP_LCD_DC_GPIO           2       /* DC  -> GPIO2  (Data/Command) */
/* LCD_CS -> PCF8574T P1 (нет прямого GPIO, CS управляется через I2C-расширитель) */
/* LCD_RST -> PCF8574T P0, LCD_BL -> PCF8574T P3 (через I2C) */
/* RD -> 3.3V (подтяжка к питанию, чтение не используется) */

/* --- PCF8574T I2C-расширитель (адрес 0x27, перемычки A0-A2 разомкнуты, питание 3.3V) --- */
/* Подключён к I2C: SDA=GPIO18, SCL=GPIO21. Выводит медленные управляющие линии дисплея. */
#define OMNIA_PCF8574T_ADDR             0x27    /* Адрес PCF8574T (A0-A2 = 0) */
#define OMNIA_PCF8574T_PIN_LCD_RST      0U      /* P0 -> LCD_RST (active low) */
#define OMNIA_PCF8574T_PIN_LCD_CS       1U      /* P1 -> LCD_CS  (опционально, активен низким уровнем) */
#define OMNIA_PCF8574T_PIN_LCD_BL       3U      /* P3 -> LCD_BL  (high = подсветка вкл) */

/* --- Шина I2C (PCF8574T @ 0x27, BH1750 @ 0x23 в будущем) --- */
#define OMNIA_ESP_I2C_SDA_GPIO          18      /* SDA -> GPIO18 (PCF8574T) */
#define OMNIA_ESP_I2C_SCL_GPIO          21      /* SCL -> GPIO21 (PCF8574T) */

/* --- Слот MicroSD (SPI3, 4-проводный) --- */
/* Возвращён после освобождения GPIO39, GPIO47 (были LCD RST/BL, теперь на PCF).
 * GPIO17 освобождён (был LCD_CS, теперь на PCF P1) и используется для SD_CS. */
#define OMNIA_ESP_SD_MOSI_GPIO          39      /* MOSI -> GPIO39 (был LCD_RST, теперь на PCF P0) */
#define OMNIA_ESP_SD_MISO_GPIO          3       /* MISO -> GPIO3  (слабая подтяжка вверх на SD не мешает старту) */
#define OMNIA_ESP_SD_SCK_GPIO           47      /* SCK  -> GPIO47 (был LCD D7, теперь D7 на GPIO16) */
#define OMNIA_ESP_SD_CS_GPIO            17      /* CS   -> GPIO17 (был LCD_CS, теперь на PCF P1) */

/* --- Цифровой аудиовыход 24-bit в 32-bit слотах I2S Slave TX (напрямую в AT32 PB14) --- */
#define OMNIA_ESP_I2S_BCK_GPIO          4       /* Вход BCLK от мастера AT32 PB13 */
#define OMNIA_ESP_I2S_DOUT_GPIO         5       /* Выход SDATA напрямую на вход AT32 PB14 (I2S2EXT_SD) */
#define OMNIA_ESP_I2S_WS_GPIO           6       /* Вход LRCK/WS от мастера AT32 PB12 */

/* --- Высокоскоростной канал управления и Smart Dual-OTA с AT32F403 (UART1 @ 921600/2M) --- */
#define OMNIA_ESP_AT32_TX_GPIO          7       /* -> AT32 PA10 (USART1_RX) */
#define OMNIA_ESP_AT32_RX_GPIO          8       /* <- AT32 PA9  (USART1_TX) */

/* --- Пользовательские органы управления, ИК, свет и адресное кольцо 12x WS2812B --- */
#define OMNIA_ESP_BTN_ADC_GPIO          1       /* ADC1_CH0: резистивная лестница на 7 кнопок */
#define OMNIA_ESP_ENC_A_GPIO            41      /* Аппаратный квадратурный счётчик PCNT (фаза A) */
#define OMNIA_ESP_ENC_B_GPIO            42      /* Аппаратный квадратурный счётчик PCNT (фаза B) */
#define OMNIA_ESP_ENC_SW_GPIO           0       /* Нажатие валкодера (внутр. pull-up, не зажимать при подаче питания) */
#define OMNIA_ESP_IR_RX_GPIO            40      /* VS1838B OUT (питание 3.3 В) -> RMT RX */
#define OMNIA_ESP_I2C_SDA_GPIO          18      /* SDA -> GPIO18 (PCF8574T, I2C перенесён в пользу дисплея) */
#define OMNIA_ESP_I2C_SCL_GPIO          21      /* SCL -> GPIO21 (PCF8574T, I2C перенесён в пользу дисплея) */
#define OMNIA_ESP_RGB_RING_GPIO         48      /* YD: встроенный RGB через перемычку; внешний буфер и кольцо спроектировать */
#define OMNIA_RGB_RING_LED_COUNT        12      /* Число адресных светодиодов кольца подсветки */

/* Заводской порт прошивки и логов ESP-IDF: UART0 (GPIO43 TX, GPIO44 RX) — неприкосновенен! */

#endif /* OMNIA_PINS_H */

