/**
 * @file    omnia_wifi.h
 * @brief   Wi-Fi для OMNIA: AP для первого запуска, STA к домашнему роутеру,
 *          автоматический откат в AP, хранение настроек в NVS.
 *
 *          Правило: устройство никогда не остаётся без точки доступа, если
 *          STA не поднялся (роутер выключен, сменили пароль, переехали).
 */

#ifndef OMNIA_WIFI_H
#define OMNIA_WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_WIFI_SSID_MAX     32
#define OMNIA_WIFI_PASS_MAX     64
#define OMNIA_WIFI_AP_SSID      "OMNIA-SETUP"
#define OMNIA_WIFI_MDNS_HOST    "omnia"      /* -> http://omnia.local */
#define OMNIA_WIFI_SCAN_MAX     20           /* сколько сетей отдаём в UI */
#define OMNIA_WIFI_AP_PASS_LEN  8       /* пароль AP = 8 символов из MAC */

typedef enum {
    OMNIA_WIFI_MODE_AP = 0,     /* только точка доступа */
    OMNIA_WIFI_MODE_STA = 1,    /* только домашний роутер */
    OMNIA_WIFI_MODE_APSTA = 2   /* и то, и другое (STA + AP одновременно) */
} omnia_wifi_mode_t;

typedef enum {
    OMNIA_WIFI_STATE_AP = 0,        /* AP активен, STA не настроен/не пробовали */
    OMNIA_WIFI_STATE_STA_CONNECTING,
    OMNIA_WIFI_STATE_STA_CONNECTED,
    OMNIA_WIFI_STATE_FALLBACK_AP    /* STA не удался -> AP как аварийный доступ */
} omnia_wifi_state_t;

typedef struct {
    omnia_wifi_mode_t mode;
    char    sta_ssid[OMNIA_WIFI_SSID_MAX + 1];
    char    sta_pass[OMNIA_WIFI_PASS_MAX + 1];
    bool    ap_always;              /* держать AP и при успешном STA */
    uint8_t sta_bssid[6];           /* выбранная сильнейшая точка доступа */
    bool    sta_bssid_set;
} omnia_wifi_cfg_t;

/* Одна найденная сеть — ровно то, что нужно для списка в UI. */
typedef struct {
    char    ssid[OMNIA_WIFI_SSID_MAX + 1];
    int8_t  rssi;
    uint8_t channel;
    uint8_t authmode;               /* wifi_auth_mode_t, 0 = открытая */
    uint8_t secure;                 /* authmode != OPEN */
    uint8_t bssid[6];               /* BSSID сильнейшей точки этого SSID */
} omnia_wifi_ap_t;

typedef struct {
    omnia_wifi_state_t state;
    char     ap_ssid[OMNIA_WIFI_SSID_MAX + 1];
    char     sta_ssid[OMNIA_WIFI_SSID_MAX + 1];
    int8_t   rssi;                  /* 0, если STA не подключён */
    uint8_t  sta_connected;
    uint32_t fallback_count;        /* сколько раз откатывались в AP */
    uint8_t  last_disconnect_reason;/* reason последнего DISCONNECTED (0 = не было) */
    /* Скан сетей: результат последнего завершённого скана. */
    uint8_t  scan_busy;
    uint8_t  scan_timed_out;         /* driver failed to deliver SCAN_DONE in time */
    uint8_t  scan_status;            /* status из WIFI_EVENT_SCAN_DONE (0 = OK) */
    uint8_t  scan_count;
    uint16_t scan_age_s;            /* сколько секунд результату (0 = только что) */
    char     ip[16];                /* текущий адрес */
} omnia_wifi_status_t;

/* Инициализация esp_netif/esp_wifi и применение сохранённого конфига из NVS.
 * Без сохранённого конфига поднимает AP «OMNIA-SETUP» с паролем из MAC. */
esp_err_t omnia_wifi_start(void);

/* Сохранить конфиг в NVS и применить «на горячую» (переподключение).
 * При неудаче STA автоматически возвращается AP (state = FALLBACK_AP). */
esp_err_t omnia_wifi_apply(const omnia_wifi_cfg_t *cfg, bool save_nvs);

/* Стереть сохранённый конфиг и вернуться в AP (кнопка «Забыть сеть»). */
esp_err_t omnia_wifi_forget(void);

void omnia_wifi_get_status(omnia_wifi_status_t *out);
void omnia_wifi_get_cfg(omnia_wifi_cfg_t *out);

/* IP-адрес активного интерфейса (AP или STA) в виде строки; пусто, если нет. */
void omnia_wifi_get_ip(char *out, size_t out_cap);

/* Текущий пароль точки доступа (генерируется из MAC при первом запуске). */
void omnia_wifi_get_ap_password(char *out, size_t out_cap);

/* Расшифровка reason из WIFI_EVENT_STA_DISCONNECTED для логов и Web-UI.
 * Возвращает короткую русскую фразу; для неизвестного кода — «причина N». */
void omnia_wifi_reason_text(uint8_t reason, char *out, size_t out_cap);

/* Шлюз точки доступа (для подсказки в UI). */
#define OMNIA_WIFI_AP_IP "192.168.4.1"

/* --- Скан эфира для выбора SSID в UI ---
 * omnia_wifi_scan_request() только взводит заявку и возвращается сразу: сам
 * esp_wifi_scan_start() (block=false) вызывает фоновая задача через 150 мс,
 * когда HTTP-ответ уже ушёл. Результат забирает обработчик WIFI_EVENT_SCAN_DONE.
 * Возвращает ESP_OK | ESP_ERR_INVALID_STATE (скан уже идёт или заявка принята).
 * Внутри: активный скан (min 40 / max 120 мс на канал), при пустом результате —
 * один пассивный повтор; последний удачный список кэшируется в RAM и всегда
 * содержит текущую подключённую сеть с живым RSSI. */
esp_err_t omnia_wifi_scan_request(void);
/* Название защиты по wifi_auth_mode_t: "open", "wpa2", "wpa2/wpa3", … */
const char *omnia_wifi_auth_name(uint8_t authmode);
/* Результат последнего скана (копия, безопасно вызывать из HTTP-задачи). */
uint8_t omnia_wifi_scan_get(omnia_wifi_ap_t *out, uint8_t max);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_WIFI_H */
