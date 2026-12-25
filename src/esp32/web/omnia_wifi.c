/**
 * @file    omnia_wifi.c
 * @brief   Wi-Fi менеджер OMNIA: AP для настройки, STA к роутеру, откат в AP.
 *
 *          Сценарии, которые обязаны работать без компьютера и кнопок:
 *           1. Первый запуск: NVS пуста -> AP «OMNIA-SETUP», телефон подключается
 *              по паролю из MAC, открывает 192.168.4.1 и вводит SSID/пароль дома.
 *           2. Пароль дома сменили -> STA не поднялся за 30 с -> откат в AP,
 *              в UI видно «не удалось, проверьте пароль», конфиг правится.
 *           3. Роутер пропал позже -> esp_wifi сам переподключается; если не смог
 *              за 60 с, снова поднимаем AP, чтобы доступ не потерялся.
 */

#include "omnia_wifi.h"

#include "omnia_wifi_merge.h"
#include "omnia_dlna.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/opt.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"

static const char *TAG = "omnia_wifi";

#define NVS_NS              "wifi_cfg"
#define NVS_KEY_CFG         "cfg"
#define NVS_KEY_AP_PASS     "ap_pass"

#define AP_CHANNEL          6
#define AP_MAX_STA          2

#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1
#define STA_CONNECT_TIMEOUT_MS  30000U    /* сколько ждём роутер перед откатом */
#define STA_LOST_TIMEOUT_MS     60000U    /* сколько терпим пропажу роутера */
/* Пауза перед сменой режима Wi-Fi: HTTP-ответ должен уйти до разрыва сокета. */
#define APPLY_DELAY_MS          300U
/* После GOT_IP не гасим AP мгновенно: браузер должен успеть показать новый
 * адрес и переподключиться, иначе пользователь видит «нет связи» и не понимает,
 * что устройство уже в домашней сети. 18 с — внутри оговорённых 15–20 с. */
#define AP_HOLD_AFTER_IP_MS     18000U

/* Определены ниже, нужны выше: обработчику событий и omnia_wifi_start(). */
static void configure_ap(void);
static void apply_timer_cb(TimerHandle_t t);
static void ap_hold_cb(TimerHandle_t t);

static omnia_wifi_cfg_t    g_cfg;
static omnia_wifi_status_t g_status;
static EventGroupHandle_t  g_events;
static TimerHandle_t       g_watchdog;
static TimerHandle_t       g_apply_timer;
static TimerHandle_t       g_ap_hold_timer;
static char                g_ap_pass[OMNIA_WIFI_AP_PASS_LEN + 1];
static esp_netif_t        *g_ap_netif;
static esp_netif_t        *g_sta_netif;
static bool                g_events_registered;

/* Результат последнего скана. Заполняется в обработчике WIFI_EVENT_SCAN_DONE
 * (задача Wi-Fi), читается из HTTP-задачи под спин-блокировкой: структура
 * маленькая, копирование занимает микросекунды. */
static EXT_RAM_BSS_ATTR omnia_wifi_ap_t g_scan[OMNIA_WIFI_SCAN_MAX];
static uint8_t             g_scan_n;
static volatile uint32_t   g_scan_done_tick;   /* 0 = результата ещё не было */
static volatile uint32_t   g_scan_started_tick;
static volatile uint8_t    g_scan_timed_out;
static portMUX_TYPE        g_scan_mux = portMUX_INITIALIZER_UNLOCKED;

/* Заявка на скан: HTTP-обработчик только взводит её и отвечает, а сам скан
 * запускает фоновая задача. */
static SemaphoreHandle_t   g_scan_wake;
static volatile bool       g_scan_pending;
/* Результат, добытый в обработчике WIFI_EVENT_SCAN_DONE, но ещё не разобранный.
 * Разбор живёт в задаче скана: у sys_evt стек ~3 КБ, и массив
 * wifi_ap_record_t[OMNIA_WIFI_SCAN_MAX] (~2.6 КБ) плюс форматирование лога
 * валили плату в Panic/stack overflow прямо в обработчике события. */
static volatile bool       g_scan_done_pending;
static volatile uint8_t    g_scan_done_status;

#define WIFI_SCAN_TIMEOUT_MS 20000U
/* Пауза между HTTP-ответом «scanning» и реальным esp_wifi_scan_start(): ответ
 * должен уйти в сокет до того, как радио уйдёт в скан (в STA это рвало сессию). */
#define WIFI_SCAN_DELAY_MS   150U

/* A missing driver completion event must not leave the HTTP/UI state busy
 * forever. Stop any orphaned scan and expose a timeout instead of stale APs. */
static void scan_expire_if_stuck(void)
{
    if (!g_status.scan_busy || g_scan_started_tick == 0U) return;
    const uint32_t now = xTaskGetTickCount();
    const uint32_t elapsed_ms = (now - g_scan_started_tick) * portTICK_PERIOD_MS;
    if (elapsed_ms < WIFI_SCAN_TIMEOUT_MS) return;

    (void)esp_wifi_scan_stop();
    g_status.scan_busy = 0U;
    g_scan_timed_out = 1U;
    taskENTER_CRITICAL(&g_scan_mux);
    g_scan_n = 0U;
    taskEXIT_CRITICAL(&g_scan_mux);
    g_scan_done_tick = now;
    g_scan_started_tick = 0U;
    ESP_LOGW(TAG, "Скан Wi-Fi отменён watchdog: WIFI_EVENT_SCAN_DONE не пришёл за %u мс",
             (unsigned)WIFI_SCAN_TIMEOUT_MS);
}

/* ==========================================================================
 *  Причины отказа роутера
 * ========================================================================== */

/* Расшифровка reason из WIFI_EVENT_STA_DISCONNECTED. Числа — из
 * wifi_err_reason_t (esp_wifi_types_generic.h): UI не должен заставлять
 * пользователя гуглить «reason 15». */
static const char *reason_text(uint8_t reason)
{
    switch (reason) {
    case 1:   return "неизвестная причина";
    case 2:   return "истёк таймер авторизации";
    case 4:   return "истёк таймер ассоциации";
    case 5:   return "слишком много клиентов на роутере";
    case 14:  return "ошибка MIC (неверный пароль или шифрование)";
    case 15:  return "таймаут 4-way handshake — чаще всего неверный пароль";
    case 16:  return "таймаут обновления группового ключа";
    case 17:  return "несовпадение параметров шифрования";
    case 18:  return "роутер отверг групповой шифр";
    case 19:  return "роутер отверг парный шифр";
    case 20:  return "роутер отверг AKM (WPA3/SAE?)";
    case 23:  return "отказ 802.1X";
    case 24:  return "набор шифров отвергнут (WPA3?)";
    case 204: return "таймаут handshake — чаще всего неверный пароль";
    case 200: return "пропали beacon-кадры роутера";
    case 201: return "сеть не найдена (SSID/канал/5 ГГц?)";
    case 202: return "роутер отверг авторизацию — проверьте пароль";
    case 203: return "роутер отверг ассоциацию";
    case 205: return "не удалось установить соединение";
    case 210: return "сеть есть, но её защита не поддерживается";
    case 211: return "сеть не найдена из-за порога authmode";
    case 212: return "сеть не найдена из-за порога RSSI";
    default:  return "причина не расшифрована";
    }
}

/* Название защиты для UI. WPA3 не поддерживается только в редких сборках,
 * но пользователю важно видеть, чего ждать до ввода пароля. */
static const char *auth_name(uint8_t authmode)
{
    switch (authmode) {
    case 0:  return "open";
    case 1:  return "wep";
    case 2:  return "wpa";
    case 3:  return "wpa2";
    case 4:  return "wpa/wpa2";
    case 5:  return "enterprise";
    case 6:  return "wpa3";
    case 7:  return "wpa2/wpa3";
    case 8:  return "wapi";
    case 9:  return "owe";
    default: return "unknown";
    }
}

const char *omnia_wifi_auth_name(uint8_t authmode)
{
    return auth_name(authmode);
}

void omnia_wifi_reason_text(uint8_t reason, char *out, size_t out_cap)
{
    if (!out || out_cap == 0U) {
        return;
    }
    if (reason == 0U) {
        snprintf(out, out_cap, "отключений не было");
        return;
    }
    snprintf(out, out_cap, "%s", reason_text(reason));
}

/* ==========================================================================
 *  Скан эфира
 * ========================================================================== */

/* Скан идёт 13 каналов * (40..120 мс). В STA радио занято каналом роутера, и
 * активный скан с блокировкой дольше 120 мс на канал драйвер рвёт. Поэтому:
 *  - первый проход — быстрый ACTIVE (max 120 мс), он же самый информативный;
 *  - если скан не запустился или SCAN_DONE пустой/с ошибкой — один повтор
 *    WIFI_SCAN_TYPE_PASSIVE (слушаем beacon, ничего не передаём);
 *  - последний удачный список живёт в RAM и не затирается неудачей. */
#define WIFI_SCAN_ACTIVE_MIN_MS   40U
#define WIFI_SCAN_ACTIVE_MAX_MS   120U
#define WIFI_SCAN_PASSIVE_MS      360U

typedef enum {
    SCAN_PHASE_ACTIVE = 0,
    SCAN_PHASE_PASSIVE,
} scan_phase_t;

static scan_phase_t     g_scan_phase = SCAN_PHASE_ACTIVE;
static volatile uint8_t g_scan_last_status;   /* scan_done.status для лога/UI */
static char             g_scan_ssid[OMNIA_WIFI_SSID_MAX + 1];

/* Копирование SSID в C-строку. Драйвер отдаёт ровно 32 байта и НЕ гарантирует
 * нуль в конце: имя из 32 символов занимает всё поле ssid[32]. Длину поэтому
 * всегда ограничиваем (cap - 1) и завершающий '\0' ставим безусловно — иначе
 * strcmp/printf читают за границей структуры. */
static void copy_ssid(char *dst, size_t cap, const uint8_t *src, size_t src_len)
{
    if (dst == NULL || cap == 0U) return;
    if (src_len > cap - 1U) src_len = cap - 1U;
    size_t i = 0;
    for (; i < src_len && src[i] != '\0'; ++i) {
        dst[i] = (char)src[i];
    }
    dst[i] = '\0';
}

static void scan_store_ap(uint8_t idx, const char *ssid, int8_t rssi,
                          uint8_t channel, uint8_t authmode)
{
    strncpy(g_scan[idx].ssid, ssid, sizeof(g_scan[idx].ssid) - 1U);
    g_scan[idx].ssid[sizeof(g_scan[idx].ssid) - 1U] = '\0';
    g_scan[idx].rssi     = rssi;
    g_scan[idx].channel  = channel;
    g_scan[idx].authmode = authmode;
    g_scan[idx].secure   = (authmode != 0U);
}

/* Всегда включаем подключённую сеть: скан в STA может пропустить её канал.
 * Если SSID уже найден, сохраняем сильнейший измеренный BSSID. */
static void scan_prepend_current(void)
{
    if (g_status.state != OMNIA_WIFI_STATE_STA_CONNECTED) return;
    wifi_ap_record_t rec;
    if (esp_wifi_sta_get_ap_info(&rec) != ESP_OK) return;
    if (rec.ssid[0] == '\0') return;

    char ssid[OMNIA_WIFI_SSID_MAX + 1];
    copy_ssid(ssid, sizeof(ssid), rec.ssid, sizeof(rec.ssid));
    g_status.rssi = rec.rssi;

    taskENTER_CRITICAL(&g_scan_mux);
    /* Уже есть в кэше (репитер/роутер) — обновляем живой RSSI на месте. */
    for (uint8_t i = 0; i < g_scan_n; ++i) {
        if (strcmp(g_scan[i].ssid, ssid) == 0) {
            /* Keep the strongest observed AP/BSSID; replace it only if the live
             * association currently has a better RSSI than the scan result. */
            if (rec.rssi > g_scan[i].rssi) {
                g_scan[i].rssi = rec.rssi;
                memcpy(g_scan[i].bssid, rec.bssid, sizeof(g_scan[i].bssid));
                g_scan[i].channel = rec.primary;
            }
            taskEXIT_CRITICAL(&g_scan_mux);
            return;
        }
    }
    /* Нет — вставляем первым: это сеть, в которой устройство уже живёт. */
    if (g_scan_n < OMNIA_WIFI_SCAN_MAX) {
        g_scan_n++;
    }
    for (uint8_t i = (uint8_t)(g_scan_n - 1U); i > 0U; --i) {
        g_scan[i] = g_scan[i - 1U];
    }
    scan_store_ap(0U, ssid, rec.rssi, rec.primary, (uint8_t)rec.authmode);
    memcpy(g_scan[0].bssid, rec.bssid, sizeof(g_scan[0].bssid));
    taskEXIT_CRITICAL(&g_scan_mux);
}

/* Забирает результат скана. Вызывается ТОЛЬКО из задачи скана (wifi_scan_task),
 * а не из обработчика события: там стек sys_evt ~3 КБ. Если активный проход не
 * дал ничего — поднимаем флаг, и та же задача делает пассивный повтор
 * (сообщение в задачу, не второй esp_wifi_* вызов). */
static void scan_collect(uint8_t status)
{
    g_scan_last_status = status;

    uint16_t n = 0;
    const esp_err_t num_err = esp_wifi_scan_get_ap_num(&n);   /* n — счётчик драйвера */

    /* esp_wifi_scan_get_ap_records() освобождает внутренний буфер драйвера —
     * вызывать обязательно, иначе следующий скан не начнётся.
     * Буфер статический: 20 записей wifi_ap_record_t — это ~2.6 КБ, держать их
     * на стеке задачи незачем (именно этот массив в sys_evt и валил плату). */
    EXT_RAM_BSS_ATTR static wifi_ap_record_t recs[OMNIA_WIFI_SCAN_MAX];
    uint16_t got = OMNIA_WIFI_SCAN_MAX;
    const esp_err_t rec_err = esp_wifi_scan_get_ap_records(&got, recs);
    if (rec_err != ESP_OK) {
        got = 0U;
    }

    ESP_LOGI(TAG, "Скан завершён: status=%u (%s), точек=%u (num=%s, records=%s), "
                  "тип=%s, SSID STA=%s",
             (unsigned)status, status == 0U ? "OK" : "ошибка драйвера",
             (unsigned)got, esp_err_to_name(num_err), esp_err_to_name(rec_err),
             g_scan_phase == SCAN_PHASE_ACTIVE ? "active" : "passive",
             g_scan_ssid[0] ? g_scan_ssid : "-");

    if (got == 0U || status != 0U) {
        /* Пустой результат — не повод терять прежний список: кэш остаётся. */
        g_scan_timed_out = (status != 0U) ? 1U : 0U;
        scan_prepend_current();
        g_scan_done_tick = xTaskGetTickCount();
        if (g_scan_phase == SCAN_PHASE_ACTIVE) {
            ESP_LOGW(TAG, "Active-скан пуст/с ошибкой — повтор пассивным: "
                          "16 каналов по %u мс, ничего не передаём",
                     (unsigned)WIFI_SCAN_PASSIVE_MS);
            g_scan_phase = SCAN_PHASE_PASSIVE;
            if (g_scan_wake) (void)xSemaphoreGive(g_scan_wake);   /* passive повтор */
        } else {
            ESP_LOGW(TAG, "Passive-скан тоже пуст: в эфире 2,4 ГГц никого");
            g_scan_phase = SCAN_PHASE_ACTIVE;
        }
        return;
    }

    EXT_RAM_BSS_ATTR static omnia_wifi_scan_raw_t raw[OMNIA_WIFI_SCAN_MAX];   /* только задача скана */
    for (uint16_t i = 0; i < got && i < OMNIA_WIFI_SCAN_MAX; ++i) {
        memset(&raw[i], 0, sizeof(raw[i]));
        copy_ssid(raw[i].ssid, sizeof(raw[i].ssid), recs[i].ssid, sizeof(recs[i].ssid));
        raw[i].rssi     = recs[i].rssi;
        raw[i].channel  = recs[i].primary;
        raw[i].authmode = (uint8_t)recs[i].authmode;
        memcpy(raw[i].bssid, recs[i].bssid, sizeof(raw[i].bssid));
    }

    /* Слияние (дедупликация репитеров + сортировка) — чистая функция, покрыта
     * host-тестом: роутер и репитер вещают один SSID с разных BSSID, а в списке
     * нужна одна строка с сильнейшим уровнем. Работаем в локальном буфере, чтобы
     * не держать блокировку во время строковых операций. */
    EXT_RAM_BSS_ATTR static omnia_wifi_scan_ap_t merged[OMNIA_WIFI_SCAN_MAX];  /* только задача скана */
    const uint8_t out_n = omnia_wifi_scan_merge(raw, got, merged, OMNIA_WIFI_SCAN_MAX);

    taskENTER_CRITICAL(&g_scan_mux);
    g_scan_n = out_n;
    for (uint8_t i = 0; i < out_n; ++i) {
        memcpy(g_scan[i].ssid, merged[i].ssid, sizeof(g_scan[i].ssid));
        g_scan[i].rssi     = merged[i].rssi;
        g_scan[i].channel  = merged[i].channel;
        g_scan[i].authmode = merged[i].authmode;
        g_scan[i].secure   = merged[i].secure;
        memcpy(g_scan[i].bssid, merged[i].bssid, sizeof(g_scan[i].bssid));
    }
    taskEXIT_CRITICAL(&g_scan_mux);

    g_scan_timed_out = 0U;
    g_scan_last_status = 0U;
    g_scan_phase = SCAN_PHASE_ACTIVE;
    g_scan_phase = SCAN_PHASE_ACTIVE;
    scan_prepend_current();
    g_scan_done_tick = xTaskGetTickCount();
    ESP_LOGI(TAG, "Список для UI: %u сетей (после объединения повторителей)",
             (unsigned)out_n);
}

/* Заявка на скан — БЕЗ обращения к драйверу: обработчик HTTP обязан ответить
 * мгновенно. Пустой скан-лист отдаётся по WIFI_EVENT_SCAN_DONE. */
esp_err_t omnia_wifi_scan_request(void)
{
    if (g_status.scan_busy || g_scan_pending || !g_scan_wake) {
        return ESP_ERR_INVALID_STATE;
    }
    g_scan_pending = true;
    if (xSemaphoreGive(g_scan_wake) != pdTRUE) {
        g_scan_pending = false;
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/* Один запуск скана с явными параметрами. */
static esp_err_t scan_run(scan_phase_t phase)
{
    wifi_scan_config_t cfg = {0};
    cfg.show_hidden = false;
    if (phase == SCAN_PHASE_ACTIVE) {
        /* Быстрый активный скан: probe request на канал, максимум 120 мс —
         * дольше драйвер в STA не даёт (радио должно вернуться на канал AP). */
        cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
        cfg.scan_time.active.min = WIFI_SCAN_ACTIVE_MIN_MS;
        cfg.scan_time.active.max = WIFI_SCAN_ACTIVE_MAX_MS;
    } else {
        /* Пассивный: только слушаем beacon, эфир не трогаем вообще. */
        cfg.scan_type = WIFI_SCAN_TYPE_PASSIVE;
        cfg.scan_time.passive = WIFI_SCAN_PASSIVE_MS;
    }

    const esp_err_t err = esp_wifi_scan_start(&cfg, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start(%s): %s",
                 phase == SCAN_PHASE_ACTIVE ? "active" : "passive",
                 esp_err_to_name(err));
        return err;
    }
    g_status.scan_busy = 1U;
    g_scan_timed_out = 0U;
    g_scan_started_tick = xTaskGetTickCount();
    if (g_scan_started_tick == 0U) g_scan_started_tick = 1U;
    ESP_LOGI(TAG, "Скан запущен: %s, min=%u max=%u мс",
             phase == SCAN_PHASE_ACTIVE ? "active" : "passive",
             phase == SCAN_PHASE_ACTIVE ? (unsigned)WIFI_SCAN_ACTIVE_MIN_MS
                                        : (unsigned)WIFI_SCAN_PASSIVE_MS,
             phase == SCAN_PHASE_ACTIVE ? (unsigned)WIFI_SCAN_ACTIVE_MAX_MS
                                        : (unsigned)WIFI_SCAN_PASSIVE_MS);
    return ESP_OK;
}

/* Фоновая задача скана: будится заявкой, выдерживает 150 мс (ответ уже ушёл)
 * и только тогда занимает радио. Повтор passive идёт тем же путём. */
static void wifi_scan_task(void *arg)
{
    (void)arg;
    while (1) {
        if (xSemaphoreTake(g_scan_wake, portMAX_DELAY) != pdTRUE) continue;

        /* Готовый результат разбираем здесь, а не в sys_evt. */
        if (g_scan_done_pending) {
            const uint8_t status = g_scan_done_status;
            g_scan_done_pending = false;
            scan_collect(status);
            g_status.scan_busy = 0U;
            continue;   /* заявка (если была) разбудит следующим кругом */
        }

        vTaskDelay(pdMS_TO_TICKS(WIFI_SCAN_DELAY_MS));
        g_scan_pending = false;

        esp_err_t err = scan_run(g_scan_phase);
        if (err != ESP_OK && g_scan_phase == SCAN_PHASE_ACTIVE) {
            /* Драйвер отказал в активном (STA занят каналом) — пассивный. */
            g_scan_phase = SCAN_PHASE_PASSIVE;
            err = scan_run(g_scan_phase);
        }
        if (err != ESP_OK) {
            g_scan_phase = SCAN_PHASE_ACTIVE;
            g_scan_last_status = (uint8_t)err;
            scan_prepend_current();
            g_scan_done_tick = xTaskGetTickCount();
        }
    }
}

uint8_t omnia_wifi_scan_get(omnia_wifi_ap_t *out, uint8_t max)
{
    if (!out || max == 0U) {
        return 0;
    }
    taskENTER_CRITICAL(&g_scan_mux);
    uint8_t n = g_scan_n;
    if (n > max) {
        n = max;
    }
    memcpy(out, g_scan, (size_t)n * sizeof(*out));
    taskEXIT_CRITICAL(&g_scan_mux);
    return n;
}

/* ==========================================================================
 *  NVS
 * ========================================================================== */

static void make_ap_password(void)
{
    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    /* 8 символов: каждая половина байта -> буква A..P. Пароль легко продиктовать
     * голосом и он стабилен между перезагрузками этого же устройства. */
    static const char alphabet[] = "ABCDEFGHIJKLMNOP";
    for (int i = 0; i < 4; ++i) {
        g_ap_pass[i * 2]     = alphabet[(mac[i + 2] >> 4) & 0x0F];
        g_ap_pass[i * 2 + 1] = alphabet[mac[i + 2] & 0x0F];
    }
    g_ap_pass[OMNIA_WIFI_AP_PASS_LEN] = '\0';
}

/* Previous NVS schema, retained for an in-place upgrade. */
typedef struct {
    omnia_wifi_mode_t mode;
    char sta_ssid[OMNIA_WIFI_SSID_MAX + 1];
    char sta_pass[OMNIA_WIFI_PASS_MAX + 1];
    bool ap_always;
} omnia_wifi_cfg_v1_t;

static bool load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;

    size_t sz = 0U;
    esp_err_t err = nvs_get_blob(h, NVS_KEY_CFG, NULL, &sz);
    if (err == ESP_OK && sz == sizeof(g_cfg)) {
        err = nvs_get_blob(h, NVS_KEY_CFG, &g_cfg, &sz);
    } else if (err == ESP_OK && sz == sizeof(omnia_wifi_cfg_v1_t)) {
        omnia_wifi_cfg_v1_t old_cfg;
        err = nvs_get_blob(h, NVS_KEY_CFG, &old_cfg, &sz);
        if (err == ESP_OK) {
            memset(&g_cfg, 0, sizeof(g_cfg));
            g_cfg.mode = old_cfg.mode;
            memcpy(g_cfg.sta_ssid, old_cfg.sta_ssid, sizeof(old_cfg.sta_ssid));
            memcpy(g_cfg.sta_pass, old_cfg.sta_pass, sizeof(old_cfg.sta_pass));
            g_cfg.ap_always = old_cfg.ap_always;
        }
    } else {
        err = ESP_ERR_NVS_INVALID_LENGTH;
    }

    size_t psz = sizeof(g_ap_pass);
    (void)nvs_get_str(h, NVS_KEY_AP_PASS, g_ap_pass, &psz);
    nvs_close(h);

    if (err != ESP_OK || g_cfg.mode > OMNIA_WIFI_MODE_APSTA) return false;
    g_cfg.sta_ssid[OMNIA_WIFI_SSID_MAX] = '\0';
    g_cfg.sta_pass[OMNIA_WIFI_PASS_MAX] = '\0';
    return true;
}

static void save_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "NVS недоступна, конфиг Wi-Fi не сохранён");
        return;
    }
    (void)nvs_set_blob(h, NVS_KEY_CFG, &g_cfg, sizeof(g_cfg));
    (void)nvs_set_str(h, NVS_KEY_AP_PASS, g_ap_pass);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ==========================================================================
 *  События Wi-Fi/IP
 * ========================================================================== */

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
            g_status.sta_connected = 0U;
            g_status.rssi = 0;

            /* Причина пишется в лог ВСЕГДА. Раньше это делалось только при
             * state == STA_CONNECTED, поэтому провал первой попытки (неверный
             * пароль, WPA3, канал) вообще не попадал в лог — оставалось только
             * гадать, почему роутер не пустил. */
            g_status.last_disconnect_reason = d->reason;
            const bool was_connected = (g_status.state == OMNIA_WIFI_STATE_STA_CONNECTED);
            ESP_LOGW(TAG, "STA «%s» отключён: reason %u (%s)%s",
                     g_cfg.sta_ssid, (unsigned)d->reason, reason_text(d->reason),
                     was_connected ? " — роутер пропал, переподключаемся"
                                   : " — подключиться не удалось");
            /* В событии есть точный SSID, который видел STA (длина без мусора).
             * ssid_len — uint8_t из IDF, но в поле ssid всего 32 байта: обрезаем,
             * чтобы %.*s не прочитал за границей структуры даже при мусоре. */
            const unsigned sid_len = (d->ssid_len > 32U) ? 32U : d->ssid_len;
            ESP_LOGI(TAG, "Событие: ssid_len=%u ssid=\"%.*s\" rssi=%d",
                     sid_len, (int)sid_len, (const char *)d->ssid, (int)d->rssi);

            if (was_connected) {
                g_status.state = OMNIA_WIFI_STATE_STA_CONNECTING;
            }
            if ((g_cfg.mode == OMNIA_WIFI_MODE_STA) && !g_cfg.ap_always) {
                /* Чтобы не потерять доступ: AP поднимаем сразу, STA продолжает
                 * переподключаться в фоне — при успехе AP погасим. */
                g_cfg.mode = OMNIA_WIFI_MODE_APSTA;
                const esp_err_t merr = esp_wifi_set_mode(WIFI_MODE_APSTA);
                if (merr != ESP_OK) {
                    ESP_LOGE(TAG, "Режим APSTA не включился: %s", esp_err_to_name(merr));
                }
                /* configure_ap() здесь ОБЯЗАТЕЛЕН: при старте в STA конфиг AP
                 * был отложен (ESP_ERR_WIFI_MODE), и без повторного вызова
                 * softAP поднимается без SSID — именно поэтому «OMNIA-SETUP»
                 * пропадала из списка сетей после отката. */
                configure_ap();
                g_status.state = OMNIA_WIFI_STATE_FALLBACK_AP;
                g_status.fallback_count++;
            }
            esp_wifi_connect();
            if (g_events) xEventGroupClearBits(g_events, WIFI_CONNECTED_BIT);
            break;
        }
        case WIFI_EVENT_SCAN_DONE: {
            /* Обработчик обязан быть КОРОТКИМ: событие приходит в sys_evt-задаче
             * со стеком ~3 КБ. Раньше здесь же вызывался разбор списка с
             * буфером wifi_ap_record_t[20] (~2.6 КБ) и форматированием имён —
             * плата уходила в Panic/stack overflow сразу после
             * «Скан завершён: status=0». Теперь только фиксируем факт и будим
             * задачу скана (стек 6 КБ): забор записей, слияние и лог — в ней. */
            const wifi_event_sta_scan_done_t *sd =
                (const wifi_event_sta_scan_done_t *)data;
            g_scan_done_status  = sd ? (uint8_t)sd->status : 0xFFU;
            g_scan_done_pending = true;
            g_scan_started_tick = 0U;   /* watchdog больше не нужен */
            if (g_scan_wake) (void)xSemaphoreGive(g_scan_wake);
            break;
        }
        case WIFI_EVENT_AP_START:
            ESP_LOGI(TAG, "AP «%s» поднят, пароль: %s", OMNIA_WIFI_AP_SSID, g_ap_pass);
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Подключено к «%s», IP: " IPSTR, g_cfg.sta_ssid, IP2STR(&e->ip_info.ip));
        g_status.sta_connected = 1U;
        g_status.state = OMNIA_WIFI_STATE_STA_CONNECTED;
        wifi_ap_record_t rec;
        if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
            g_status.rssi = rec.rssi;
        }
        /* STA заработал. AP гасим НЕ сразу: 18 с живут оба интерфейса, чтобы
         * браузер получил новый IP и перерисовал страницу. Раньше режим
         * переключался прямо здесь, и открытая вкладка «умирала» молча. */
        if (!g_cfg.ap_always && g_cfg.mode == OMNIA_WIFI_MODE_APSTA) {
            if (g_ap_hold_timer) {
                (void)xTimerChangePeriod(g_ap_hold_timer,
                                         pdMS_TO_TICKS(AP_HOLD_AFTER_IP_MS), 0);
                ESP_LOGI(TAG, "Точка доступа «%s» останется ещё %u с (пока браузер "
                              "переключится на новый адрес)",
                         OMNIA_WIFI_AP_SSID, (unsigned)(AP_HOLD_AFTER_IP_MS / 1000U));
            } else {
                ap_hold_cb(NULL);
            }
        }
        if (g_events) xEventGroupSetBits(g_events, WIFI_CONNECTED_BIT);
        /* SSDP/DLNA: присоединяем multicast 239.255.255.250 на WIFI_STA_DEF,
         * выставляем IP_MULTICAST_IF и рассылаем NOTIFY ssdp:alive с новым IP. */
        omnia_dlna_on_sta_got_ip();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        g_status.sta_connected = 0U;
        g_status.rssi = 0;
        omnia_dlna_on_sta_lost_ip();
    }
}

/* Таймер отката: если за 30 с IP так и не пришёл — поднимаем AP. */
static void watchdog_cb(TimerHandle_t t)
{
    (void)t;
    if (g_status.state == OMNIA_WIFI_STATE_STA_CONNECTING) {
        ESP_LOGW(TAG, "STA не поднялся за %u мс — откат в AP «%s», последняя причина: %u (%s)",
                 (unsigned)STA_CONNECT_TIMEOUT_MS, OMNIA_WIFI_AP_SSID,
                 (unsigned)g_status.last_disconnect_reason,
                 reason_text(g_status.last_disconnect_reason));
        g_status.state = OMNIA_WIFI_STATE_FALLBACK_AP;
        g_status.fallback_count++;
        g_cfg.mode = OMNIA_WIFI_MODE_APSTA;
        const esp_err_t merr = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (merr != ESP_OK) {
            ESP_LOGE(TAG, "Режим APSTA не включился: %s", esp_err_to_name(merr));
        }
        configure_ap();   /* без этого softAP останется без SSID — см. DISCONNECTED */
        esp_wifi_connect();
    }
}

/* ==========================================================================
 *  Инициализация
 * ========================================================================== */

static void configure_ap(void)
{
    if (!g_ap_netif) {
        return;
    }
    wifi_config_t ap = {0};
    strncpy((char *)ap.ap.ssid, OMNIA_WIFI_AP_SSID, sizeof(ap.ap.ssid) - 1U);
    ap.ap.ssid_len = (uint8_t)strlen(OMNIA_WIFI_AP_SSID);   /* поле wifi_config_t */
    strncpy((char *)ap.ap.password, g_ap_pass, sizeof(ap.ap.password) - 1U);
    ap.ap.channel        = AP_CHANNEL;
    ap.ap.max_connection = AP_MAX_STA;
    ap.ap.authmode       = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;
    /* В режиме STA конфиг AP отвергается — это нормально, AP поднимем при откате. */
    const esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Конфиг AP отложен: %s", esp_err_to_name(err));
    }
}

static esp_err_t configure_sta(void)
{
    if (!g_sta_netif || g_cfg.sta_ssid[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_config_t sta = {0};
    strncpy((char *)sta.sta.ssid, g_cfg.sta_ssid, sizeof(sta.sta.ssid) - 1U);
    strncpy((char *)sta.sta.password, g_cfg.sta_pass, sizeof(sta.sta.password) - 1U);
    sta.sta.threshold.authmode = WIFI_AUTH_OPEN;   /* открытые сети тоже допустимы */
    sta.sta.bssid_set = g_cfg.sta_bssid_set;
    if (g_cfg.sta_bssid_set) {
        memcpy(sta.sta.bssid, g_cfg.sta_bssid, sizeof(sta.sta.bssid));
    }
    sta.sta.pmf_cfg.capable    = true;
    sta.sta.pmf_cfg.required   = false;
    return esp_wifi_set_config(WIFI_IF_STA, &sta);
}

static wifi_mode_t mode_to_idf(omnia_wifi_mode_t m)
{
    switch (m) {
    case OMNIA_WIFI_MODE_STA:   return WIFI_MODE_STA;
    case OMNIA_WIFI_MODE_APSTA: return WIFI_MODE_APSTA;
    case OMNIA_WIFI_MODE_AP:
    default:                    return WIFI_MODE_AP;
    }
}

esp_err_t omnia_wifi_start(void)
{
    if (!g_events_registered) {
        g_events = xEventGroupCreate();
        ESP_ERROR_CHECK(esp_netif_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        g_ap_netif  = esp_netif_create_default_wifi_ap();
        g_sta_netif = esp_netif_create_default_wifi_sta();
        /* DHCP-имя STA — «omnia» до первого esp_wifi_connect(): в списке
         * клиентов роутера вместо esp32s3-D01F94, совпадает с omnia.local. */
        if (esp_netif_set_hostname(g_sta_netif, OMNIA_WIFI_MDNS_HOST) != ESP_OK) {
            ESP_LOGW(TAG, "не удалось выставить hostname STA=%s", OMNIA_WIFI_MDNS_HOST);
        }
        /* Стартовая диагностика lwIP: фактические скомпилированные окно приёма
         * (TCP_WND), масштаб (TCP_RCV_SCALE) и глубина mbox (TCPIP_RECVMBOX_SIZE). */
        const int tcp_wnd = (int)TCP_WND;
        const int tcp_mbox = (int)TCPIP_RECVMBOX_SIZE;
#if defined(LWIP_WND_SCALE) && (LWIP_WND_SCALE != 0) && defined(TCP_RCV_SCALE)
        const int tcp_scale = (int)TCP_RCV_SCALE;
        ESP_LOGI(TAG, "lwIP: tcp rx win %d, rcv scale %d, tcpip mbox %d",
                 tcp_wnd, tcp_scale, tcp_mbox);
        if (tcp_wnd < 131072 || tcp_scale <= 0) {
            ESP_LOGW(TAG, "lwIP: TCP window < 128 KiB или scale=0 — удалите устаревший sdkconfig/sdkconfig.esp32s3_omnia и пересоберите");
        }
#elif defined(CONFIG_LWIP_TCP_RCV_SCALE)
        const int tcp_scale = (int)CONFIG_LWIP_TCP_RCV_SCALE;
        ESP_LOGI(TAG, "lwIP: tcp rx win %d, rcv scale %d, tcpip mbox %d",
                 tcp_wnd, tcp_scale, tcp_mbox);
        if (tcp_wnd < 131072 || tcp_scale <= 0) {
            ESP_LOGW(TAG, "lwIP: TCP window < 128 KiB или scale=0 — удалите устаревший sdkconfig/sdkconfig.esp32s3_omnia и пересоберите");
        }
#else
        ESP_LOGI(TAG, "lwIP: tcp rx win %d, window scale OFF, tcpip mbox %d",
                 tcp_wnd, tcp_mbox);
        if (tcp_wnd < 131072) {
            ESP_LOGW(TAG, "lwIP: TCP window < 128 KiB или scale=0 — удалите устаревший sdkconfig/sdkconfig.esp32s3_omnia и пересоберите");
        }
#endif
    
        wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            &on_wifi_event, NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                            &on_wifi_event, NULL, NULL));
        g_events_registered = true;
    }

    /* Аудит колбэков программных таймеров FreeRTOS (Tmr Svc) — ЕДИНСТВЕННЫЕ
     * xTimerCreate в проекте: watchdog_cb / apply_timer_cb / ap_hold_cb.
     * Все выполняются на стеке задачи Tmr Svc (в sdkconfig.defaults поднят
     * до CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=4096 после overflow на
     * дефолтных 2 КБ). Правило: колбэк и его call-chain (reason_text,
     * configure_ap/sta, ESP_LOG) НЕ должны содержать крупных локальных
     * буферов — только wifi_config_t (~256 Б) и мелкие скалярные. Крупные
     * буферы (JSON состояния 2304 Б и т.п.) живут в статике EXT_RAM_BSS. */
    g_watchdog = xTimerCreate("wifi_wd", pdMS_TO_TICKS(STA_CONNECT_TIMEOUT_MS), pdFALSE,
                              NULL, watchdog_cb);
    /* Одноразовый таймер переключения режима: см. apply_timer_cb(). */
    g_apply_timer = xTimerCreate("wifi_apply", pdMS_TO_TICKS(APPLY_DELAY_MS), pdFALSE,
                                 NULL, apply_timer_cb);
    g_ap_hold_timer = xTimerCreate("wifi_hold", pdMS_TO_TICKS(AP_HOLD_AFTER_IP_MS), pdFALSE,
                                   NULL, ap_hold_cb);

    memset(&g_cfg, 0, sizeof(g_cfg));
    memset(&g_status, 0, sizeof(g_status));
    g_scan_n = 0;
    g_scan_done_tick = 0;
    g_scan_started_tick = 0;
    g_scan_timed_out = 0U;
    g_cfg.mode = OMNIA_WIFI_MODE_AP;
    g_status.state = OMNIA_WIFI_STATE_AP;

    const bool have_cfg = load_cfg();
    /* esp_read_mac() для SoftAP отдаёт осмысленный MAC только после esp_wifi_init();
     * он уже вызван выше, поэтому пароль генерируем здесь, а не до старта. */
    if (g_ap_pass[0] == '\0') {
        make_ap_password();
    }
    if (!have_cfg || g_cfg.sta_ssid[0] == '\0') {
        g_cfg.mode = OMNIA_WIFI_MODE_AP;
    }

    strncpy(g_status.ap_ssid, OMNIA_WIFI_AP_SSID, sizeof(g_status.ap_ssid) - 1U);
    strncpy(g_status.sta_ssid, g_cfg.sta_ssid, sizeof(g_status.sta_ssid) - 1U);
    strncpy(g_scan_ssid, g_cfg.sta_ssid, sizeof(g_scan_ssid) - 1U);

    /* Порядок обязателен для IDF: set_mode -> set_config -> start. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  /* NVS ведём сами */
    ESP_ERROR_CHECK(esp_wifi_set_mode(mode_to_idf(g_cfg.mode)));
    configure_ap();
    if (g_cfg.mode != OMNIA_WIFI_MODE_AP) {
        (void)configure_sta();
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Mains-powered streamer: modem sleep also delays idle WebSocket/control
     * traffic. Keep PS disabled for the entire Wi-Fi lifetime, not just Play.
     * STOP, reconnect and AP/STA transitions must never re-enable it. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    if (!g_scan_wake) {
        g_scan_wake = xSemaphoreCreateBinary();
        if (!g_scan_wake ||
            xTaskCreate(wifi_scan_task, "wifi_scan", 6144, NULL, 5, NULL) != pdPASS) {
            ESP_LOGE(TAG, "Не удалось создать задачу скана — скан недоступен");
            g_scan_wake = NULL;
        }
    }

    if (g_cfg.mode == OMNIA_WIFI_MODE_AP) {
        ESP_LOGI(TAG, "Режим AP: сеть «%s», пароль «%s», адрес 192.168.4.1",
                 OMNIA_WIFI_AP_SSID, g_ap_pass);
    } else {
        /* Конфиг STA уже применён до start(); теперь только ждём IP. */
        g_status.state = OMNIA_WIFI_STATE_STA_CONNECTING;
        if (g_watchdog) xTimerStart(g_watchdog, 0);
    }
    save_cfg();   /* фиксируем сгенерированный пароль AP, чтобы он не менялся */
    return ESP_OK;
}

/* Погасить AP, оставив только STA.
 *
 * Важно: при APSTA канал AP подчинён каналу STA (так работает coexistence в
 * IDF), поэтому смена режима НЕ рвёт соединение с роутером — она лишь убирает
 * лишний интерфейс. Пользователь в этот момент уже видит новый IP в UI. */
static void ap_hold_cb(TimerHandle_t t)
{
    (void)t;
    if (g_cfg.ap_always) {
        return;   /* AP держим постоянно — так просил пользователь */
    }
    if (g_status.state != OMNIA_WIFI_STATE_STA_CONNECTED) {
        return;   /* STA отвалился, пока ждали — AP трогать нельзя */
    }
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "STA работает — точка доступа «%s» выключена", OMNIA_WIFI_AP_SSID);
        /* AP выключена — перепривязываем SSDP multicast строго к WIFI_STA_DEF. */
        omnia_dlna_on_sta_got_ip();
    } else {
        /* На некоторых ревизиях IDF AP нельзя погасить без перезапуска STA.
         * Тогда оставляем AP: доступ важнее «чистоты» режима. */
        ESP_LOGW(TAG, "AP не выключилась (%s) — оставляем APSTA", esp_err_to_name(err));
        return;
    }
    g_cfg.mode = OMNIA_WIFI_MODE_STA;
    save_cfg();
}

/* Переключение режима, отложенное на APPLY_DELAY_MS.
 *
 * Зачем откладывать: esp_wifi_set_mode() рвёт текущее соединение, в том числе
 * TCP-сокет, через который пришёл POST /api/wifi. Если переключать режим прямо
 * в обработчике, ответ уходит уже некуда:
 *     httpd_sock_err: error in send : 113   (EHOSTUNREACH)
 * Поэтому HTTP-ответ формируется сразу, а Wi-Fi перестраивается чуть позже —
 * браузер успевает получить 200 OK. */
static void apply_timer_cb(TimerHandle_t t)
{
    (void)t;
    if (g_cfg.mode == OMNIA_WIFI_MODE_AP) {
        const esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Режим AP не включился: %s", esp_err_to_name(err));
        }
        configure_ap();
        g_status.state = OMNIA_WIFI_STATE_AP;
        return;
    }

    /* Стартуем с APSTA: пока STA не получил IP, точка доступа уже доступна,
     * иначе при неверном пароле пользователь потеряет управление. */
    const wifi_mode_t mode = (g_cfg.mode == OMNIA_WIFI_MODE_STA) ? WIFI_MODE_APSTA
                                                                 : mode_to_idf(g_cfg.mode);
    const esp_err_t merr = esp_wifi_set_mode(mode);
    if (merr != ESP_OK) {
        ESP_LOGE(TAG, "Режим APSTA не включился: %s", esp_err_to_name(merr));
    }
    configure_ap();
    if (configure_sta() != ESP_OK) {
        ESP_LOGW(TAG, "Конфиг STA не применён — остаёмся в AP");
        g_status.state = OMNIA_WIFI_STATE_FALLBACK_AP;
        return;
    }
    ESP_LOGI(TAG, "Подключаемся к «%s» (%u байт), пароль %u байт",
             g_cfg.sta_ssid, (unsigned)strlen(g_cfg.sta_ssid),
             (unsigned)strlen(g_cfg.sta_pass));
    g_status.state = OMNIA_WIFI_STATE_STA_CONNECTING;
    if (g_ap_hold_timer) {
        (void)xTimerStop(g_ap_hold_timer, 0);   /* новый конфиг — старый отсчёт неактуален */
    }
    esp_wifi_disconnect();
    esp_wifi_connect();
    /* Отсчёт отката начинаем здесь, а не в момент HTTP-запроса: до срабатывания
     * таймера STA ещё не пытался подключиться. */
    if (g_watchdog) xTimerStart(g_watchdog, 0);
}

esp_err_t omnia_wifi_apply(const omnia_wifi_cfg_t *cfg, bool save_nvs)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t ssid_len = strlen(cfg->sta_ssid);
    const size_t pass_len = strlen(cfg->sta_pass);
    if (ssid_len > OMNIA_WIFI_SSID_MAX || pass_len > OMNIA_WIFI_PASS_MAX) {
        ESP_LOGW(TAG, "Отклонено: SSID %u байт (max %u), пароль %u байт (max %u)",
                 (unsigned)ssid_len, (unsigned)OMNIA_WIFI_SSID_MAX,
                 (unsigned)pass_len, (unsigned)OMNIA_WIFI_PASS_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    /* WPA2 требует минимум 8 символов. Пустой пароль — открытая сеть, это ок;
     * 1..7 символов роутер всё равно отвергнет, лучше сказать сразу. */
    if (pass_len > 0U && pass_len < 8U) {
        ESP_LOGW(TAG, "Пароль короче 8 символов — WPA2 его не примет");
        return ESP_ERR_INVALID_ARG;
    }

    g_cfg = *cfg;
    g_cfg.sta_ssid[OMNIA_WIFI_SSID_MAX] = '\0';
    g_cfg.sta_pass[OMNIA_WIFI_PASS_MAX] = '\0';
    if (g_cfg.mode != OMNIA_WIFI_MODE_AP && g_cfg.sta_ssid[0] == '\0') {
        g_cfg.mode = OMNIA_WIFI_MODE_AP;
    }
    strncpy(g_status.sta_ssid, g_cfg.sta_ssid, sizeof(g_status.sta_ssid) - 1U);
    strncpy(g_scan_ssid, g_cfg.sta_ssid, sizeof(g_scan_ssid) - 1U);

    /* Точный SSID — в лог: в логах пользователя из-за кодировки «,» не читалась,
     * а длину и побайтовое содержимое видно всегда. */
    ESP_LOGI(TAG, "Применение конфига: SSID «%s» (%u байт), режим %d",
             g_cfg.sta_ssid, (unsigned)ssid_len, (int)g_cfg.mode);

    if (save_nvs) {
        save_cfg();
    }

    if (!g_apply_timer) {
        /* Таймера нет (не инициализировались) — применяем синхронно. */
        apply_timer_cb(NULL);
        return ESP_OK;
    }
    /* Ответ на HTTP уйдёт раньше, чем режим сменится. */
    if (xTimerChangePeriod(g_apply_timer, pdMS_TO_TICKS(APPLY_DELAY_MS), 0) != pdPASS) {
        ESP_LOGW(TAG, "Таймер переключения не взведён — применяем сразу");
        apply_timer_cb(NULL);
    }
    return ESP_OK;
}

esp_err_t omnia_wifi_forget(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_erase_all(h);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.mode = OMNIA_WIFI_MODE_AP;
    memset(g_status.sta_ssid, 0, sizeof(g_status.sta_ssid));
    g_status.state = OMNIA_WIFI_STATE_AP;
    g_status.sta_connected = 0U;
    g_status.rssi = 0;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    configure_ap();
    return err;
}

void omnia_wifi_get_status(omnia_wifi_status_t *out)
{
    if (!out) return;
    scan_expire_if_stuck();
    *out = g_status;
    out->scan_timed_out = g_scan_timed_out;
    out->scan_status = g_scan_last_status;
    omnia_wifi_get_ip(out->ip, sizeof(out->ip));
    if (g_scan_done_tick != 0U) {
        const uint32_t age_ms = (xTaskGetTickCount() - g_scan_done_tick) * portTICK_PERIOD_MS;
        const uint32_t age_s = age_ms / 1000U;
        out->scan_age_s = (age_s > 0xFFFFU) ? 0xFFFFU : (uint16_t)age_s;
    }
    if (g_status.state == OMNIA_WIFI_STATE_STA_CONNECTED) {
        wifi_ap_record_t rec;
        if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
            out->rssi = rec.rssi;
        }
    }
}

void omnia_wifi_get_cfg(omnia_wifi_cfg_t *out)
{
    if (!out) return;
    *out = g_cfg;
}

void omnia_wifi_get_ip(char *out, size_t out_cap)
{
    if (!out || out_cap == 0U) return;
    out[0] = '\0';
    esp_netif_ip_info_t ip = {0};
    esp_netif_t *netif = NULL;
    if (g_status.sta_connected && g_sta_netif) {
        netif = g_sta_netif;
    } else if (g_ap_netif) {
        netif = g_ap_netif;
    }
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0U) {
        snprintf(out, out_cap, IPSTR, IP2STR(&ip.ip));
    }
}

void omnia_wifi_get_ap_password(char *out, size_t out_cap)
{
    if (!out || out_cap == 0U) return;
    if (g_ap_pass[0] == '\0') {
        make_ap_password();   /* вызывается после esp_wifi_init() */
    }
    strncpy(out, g_ap_pass, out_cap - 1U);
    out[out_cap - 1U] = '\0';
}
