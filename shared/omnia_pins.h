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

/* --- Экран TENSTAR 2.8" ST7789 (параллельная шина 8080 8-bit I80 LCD_CAM DMA) --- *
 * Быстрые линии — напрямую на GPIO:
 *   D0..D7 = GPIO9..16 (непрерывный блок, максимальная частота LCD_CAM);
 *   WR     = GPIO38 (строб PCLK, до 20 МГц); DC/RS = GPIO2.
 * Медленные линии — через PCF8574T @ 0x27 по I2C (SDA=GPIO18, SCL=GPIO21):
 *   P0 = LCD_RST (active low), P1 = LCD_CS (active low), P4 = SD_CS (active low).
 * 16-контактный разъём 8080-8P: RD (#11) — на +3.3V, VCC (#15) = +3.3V, GND (#16).
 *
 * ВАЖНО (сверка с TI SN74LVC245A / datasheet модуля): модуль TENSTAR питается от 3.3 В,
 * а GPIO ESP32-S3 после сброса — Hi-Z. Поэтому линии D0..D7/WR/DC/RD должны идти через
 * буфер 74HC245 (VCC = 3.3 В, DIR = 3.3 В постоянной перемычкой, OE = GND), ESP — в сторону A.
 * Транзистор подсветки на модуле уже есть, внешний ключ не нужен.
 *
 * ПОДСВЕТКА (2.4.9): LCD_BL больше не через PCF8574T — PCF не умеет ШИМ, поэтому
 * яркость регулировалась только «вкл/выкл». Теперь подсветка на прямом GPIO17
 * (OMNIA_ESP_LCD_BL_PWM_GPIO) через аппаратный LEDC: плавная регулировка 0..100 %.
 * GPIO17 освободился переносом SD_CS на PCF8574T P4. Транзистор подсветки на плате
 * дисплея уже распаян, поэтому GPIO17 работает как обычный выход ШИМ (без внешнего ключа).
 */
#define OMNIA_ESP_LCD_D0_GPIO           9       /* D0  -> GPIO9  */
#define OMNIA_ESP_LCD_D1_GPIO           10      /* D1  -> GPIO10 */
#define OMNIA_ESP_LCD_D2_GPIO           11      /* D2  -> GPIO11 */
#define OMNIA_ESP_LCD_D3_GPIO           12      /* D3  -> GPIO12 */
#define OMNIA_ESP_LCD_D4_GPIO           13      /* D4  -> GPIO13 */
#define OMNIA_ESP_LCD_D5_GPIO           14      /* D5  -> GPIO14 */
#define OMNIA_ESP_LCD_D6_GPIO           15      /* D6  -> GPIO15 */
#define OMNIA_ESP_LCD_D7_GPIO           16      /* D7  -> GPIO16 */
#define OMNIA_ESP_LCD_WR_GPIO           38      /* WR  -> GPIO38 (строб записи, до 20 МГц DMA) */
#define OMNIA_ESP_LCD_DC_GPIO           2       /* DC/RS -> GPIO2 (Data/Command) */
/* LCD_CS -> PCF8574T P1, LCD_RST -> PCF8574T P0, LCD_BL -> PCF8574T P3 (см. ниже) */
/* RD -> +3.3V (чтение не используется) */

/* --- PCF8574T I2C-расширитель медленных линий дисплея (адрес 0x27: A0-A2 = 0) --- */
#define OMNIA_PCF8574T_ADDR             0x27
#define OMNIA_PCF8574T_PIN_LCD_RST      0U      /* P0 -> LCD_RST (active low) */
#define OMNIA_PCF8574T_PIN_LCD_CS       1U      /* P1 -> LCD_CS  (active low) */
#define OMNIA_PCF8574T_PIN_LCD_BL       3U      /* P3 -> свободен (подсветка ушла на GPIO17) */
#define OMNIA_PCF8574T_PIN_SD_CS        4U      /* P4 -> SD_CS  (active low); перенесён с GPIO17 */

/* --- Подсветка дисплея: аппаратный ШИМ (LEDC) вместо «вкл/выкл» через PCF8574T --- */
/* GPIO17 ранее был SD_CS; теперь это выход ШИМ на затвор транзистора подсветки
 * (транзистор уже на плате ST7789). 11-битная разрядность LEDC даёт 2048 шагов. */
#define OMNIA_ESP_LCD_BL_PWM_GPIO       17
#define OMNIA_ESP_LCD_BL_PWM_LEDC_TIMER LEDC_TIMER_1
#define OMNIA_ESP_LCD_BL_PWM_LEDC_CH    LEDC_CHANNEL_1
#define OMNIA_ESP_LCD_BL_PWM_HZ         5000U   /* 5 кГц: без слышимого писка и без мерцания */
#define OMNIA_ESP_LCD_BL_PWM_BITS       LEDC_TIMER_11_BIT  /* 0..2047 */

/* --- Слот MicroSD (SPI3, до 40 МГц; пины освобождены переносом LCD на GPIO9..16) --- */
/* Прошивка MicroSD ещё не реализована — пины зарезервированы, не занимать.
 * SD_CS живёт на PCF8574T P4, потому что GPIO17 отдан под ШИМ подсветки. */
#define OMNIA_ESP_SD_MOSI_GPIO          39
#define OMNIA_ESP_SD_SCK_GPIO           47
#define OMNIA_ESP_SD_MISO_GPIO          3
/* CS см. OMNIA_PCF8574T_PIN_SD_CS — прямого GPIO больше нет */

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
/* I2C-шина: PCF8574T @ 0x27 (дисплей), в будущем BH1750 @ 0x23 (освещённость) */
#define OMNIA_ESP_I2C_SDA_GPIO          18      /* SDA -> GPIO18 (PCF8574T) */
#define OMNIA_ESP_I2C_SCL_GPIO          21      /* SCL -> GPIO21 (PCF8574T) */
#define OMNIA_ESP_RGB_RING_GPIO         48      /* YD: встроенный RGB через перемычку; внешний буфер и кольцо спроектировать */
#define OMNIA_RGB_RING_LED_COUNT        12      /* Число адресных светодиодов кольца подсветки */

/* Заводской порт прошивки и логов ESP-IDF: UART0 (GPIO43 TX, GPIO44 RX) — неприкосновенен! */


/* ========================================================================== *
 *  ЧАСТЬ 2. WeAct AT32F403ACGU7 BlackPill V1.0 (QFN48, 240 МГц, 224 КБ SRAM)
 *  Предварительное распределение: проверить плату, резерв и конфликт со штатной периферией.
 * ========================================================================== *
 *
 *  1) Главная шина ЦАПа и стримера (I2S2 Master Full-Duplex, 24-bit в 32-bit слотах):
 *     PB12 = I2S2_WS     (LRCK Master Out -> PCM5102A LCK + ESP32 GPIO6)
 *     PB13 = I2S2_CK     (BCLK Master Out -> PCM5102A BCK + ESP32 GPIO4)
 *     PB14 = I2S2EXT_SD  (Full-Duplex RX  <- напрямую от ESP32 GPIO5!)
 *     PB15 = I2S2_SD     (Full-Duplex TX  -> напрямую в PCM5102A DIN!)
 *     PA3  = I2S2_MCK    (MCLK 256*Fs Out -> задел под внешние Hi-End ЦАПы; ремап SPI2_GMUX_0001)
 *
 *  2) Прямой 24-битный вход Bluetooth (I2S3 Slave RX + Farrow ASRC -> SJR-BTM334 aptX-HD / BT401):
 *     Активируется через SWJTAG_GMUX_010 (отладка SWD PA13/PA14 остаётся полностью рабочей!) + SPI3_GMUX_0010:
 *     PA15 = I2S3_WS     (Slave LRCK In <- BTM334 Pin 4 PIO17 / BT401 PB1)
 *     PB3  = I2S3_CK     (Slave BCLK In <- BTM334 Pin 5 PIO16 / BT401 PB0)
 *     PB5  = I2S3_SD     (Slave DATA In <- BTM334 Pin 3 PIO18 / BT401 PB2)
 *
 *  3) Двусторонний канал команд и метаданных Bluetooth AVRCP 1.6 (UART4 @ 115200 бод):
 *     Активируется через ремап UART4_GMUX_0010:
 *     PA0  = UART4_TX    (-> BTM334 UART_RX / BT401 PA3 RX)
 *     PA1  = UART4_RX    (<- BTM334 UART_TX / BT401 PA2 TX — названия треков UTF-8 и кодек!)
 *     PA2  = BT_CTRL_EN  (аппаратный сброс / импульс Pairing для модуля Bluetooth)
 *
 *  4) Встроенная звуковая карта USB-DAC 24-bit UAC1 Async (48 / 44.1 кГц) + Триггер +5V:
 *     PA11 = USBFS1_DM   (гнездо «Вход USB-DAC» D- через 22 Ом, или штатный Type-C на BlackPill)
 *     PA12 = USBFS1_DP   (гнездо «Вход USB-DAC» D+ через 22 Ом, или штатный Type-C на BlackPill)
 *     PB9  = USB_VBUS_DET(делитель 10 кОм к VBUS гнезда + 15 кОм и 100 нФ к GND -> 3.0 В = ВКЛ!)
 *
 *  5) Мост управления с ESP32-S3 (USART1 @ 921600 / 2000000 бод):
 *     PA9  = USART1_TX   (-> ESP32 GPIO8)
 *     PA10 = USART1_RX   (<- ESP32 GPIO7)
 *
 *  6) Опциональная SPI NOR Flash: резерв SPI1 PA4..PA7; U3 не идентифицирована.
 *     Автоопрос/запись отключены до проверки выводов и защиты данных.
 *
 *  7) Экспериментальный секвенсор ЦАПа и УМЗЧ (Service Menu ещё не реализовано):
 *     PB0  = DAC_XSMT       (проверить обвязку модуля PCM5102A: LOW = Mute, HIGH = Play)
 *     PB8  = AUDIO_RELAY_EN (необязательное сигнальное реле K1, схема драйвера требует проверки)
 *     PB2  = AMP_PWR_EN     (заводской 10 кОм к GND на плате BlackPill + каскад VT2 NPN / SSR:
 *                            отдельный пин включения силового реле питания УМЗЧ K2!)
 *     PB4  = AMP_MUTE_OUT   (тип и внешняя обвязка зависят от платы усилителя: отдельный настраиваемый
 *                            пин подачи LOW / HIGH / Open-Drain на вход MUTE / CMUTE / SDZ плат
 *                            TPA3116D2 и TPA3221!)
 *     PC13 = STATUS_LED     (синий светодиод на плате BlackPill, активный LOW)
 */

#define OMNIA_AT32_DAC_XSMT_PORT        GPIOB
#define OMNIA_AT32_DAC_XSMT_PIN         GPIO_PINS_0     /* PB0: Soft-Mute ЦАПа PCM5102A (XSMT)          */

#define OMNIA_AT32_AMP_PWR_PORT         GPIOB
#define OMNIA_AT32_AMP_PWR_PIN          GPIO_PINS_2     /* PB2: Реле включения силового питания УМЗЧ K2 */

#define OMNIA_AT32_AMP_MUTE_PORT        GPIOB
#define OMNIA_AT32_AMP_MUTE_PIN         GPIO_PINS_4     /* PB4: Настраиваемый Mute TPA3116 / TPA3221    */

#define OMNIA_AT32_RELAY_PORT           GPIOB
#define OMNIA_AT32_RELAY_PIN            GPIO_PINS_8     /* PB8: Сигнальное реле Anti-Pop K1 выхода ЦАПа */

#define OMNIA_AT32_VBUS_DET_PORT        GPIOB
#define OMNIA_AT32_VBUS_DET_PIN         GPIO_PINS_9     /* PB9: Детектор +5V от ТВ-бокса / ПК (10k/15k) */

#define OMNIA_AT32_BT_CTRL_PORT         GPIOA
#define OMNIA_AT32_BT_CTRL_PIN          GPIO_PINS_2     /* PA2: Аппаратный Reset / Pairing Bluetooth     */

#define OMNIA_AT32_LED_PORT             GPIOC
#define OMNIA_AT32_LED_PIN              GPIO_PINS_13    /* PC13: Бортовой светодиод BlackPill            */

#endif /* OMNIA_PINS_H */
