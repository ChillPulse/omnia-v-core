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

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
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

/* Определены ниже, нужны выше: обработчику событий и omnia_wifi_start(). */
static void configure_ap(void);
static void apply_timer_cb(TimerHandle_t t);

static omnia_wifi_cfg_t    g_cfg;
static omnia_wifi_status_t g_status;
static EventGroupHandle_t  g_events;
static TimerHandle_t       g_watchdog;
static TimerHandle_t       g_apply_timer;
static char                g_ap_pass[OMNIA_WIFI_AP_PASS_LEN + 1];
static esp_netif_t        *g_ap_netif;
static esp_netif_t        *g_sta_netif;
static bool                g_events_registered;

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

static bool load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t sz = sizeof(g_cfg);
    const esp_err_t err = nvs_get_blob(h, NVS_KEY_CFG, &g_cfg, &sz);

    size_t psz = sizeof(g_ap_pass);
    (void)nvs_get_str(h, NVS_KEY_AP_PASS, g_ap_pass, &psz);
    nvs_close(h);

    if (err != ESP_OK || sz != sizeof(g_cfg) || g_cfg.mode > OMNIA_WIFI_MODE_APSTA) {
        return false;
    }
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
        /* STA заработал — если AP держали только как аварийный доступ, гасим его. */
        if (!g_cfg.ap_always && g_cfg.mode == OMNIA_WIFI_MODE_APSTA) {
            g_cfg.mode = OMNIA_WIFI_MODE_STA;
            esp_wifi_set_mode(WIFI_MODE_STA);
            g_status.state = OMNIA_WIFI_STATE_STA_CONNECTED;
        }
        if (g_events) xEventGroupSetBits(g_events, WIFI_CONNECTED_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        g_status.sta_connected = 0U;
        g_status.rssi = 0;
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
    
        wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

        ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            &on_wifi_event, NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                            &on_wifi_event, NULL, NULL));
        g_events_registered = true;
    }

    g_watchdog = xTimerCreate("wifi_wd", pdMS_TO_TICKS(STA_CONNECT_TIMEOUT_MS), pdFALSE,
                              NULL, watchdog_cb);
    /* Одноразовый таймер переключения режима: см. apply_timer_cb(). */
    g_apply_timer = xTimerCreate("wifi_apply", pdMS_TO_TICKS(APPLY_DELAY_MS), pdFALSE,
                                 NULL, apply_timer_cb);

    memset(&g_cfg, 0, sizeof(g_cfg));
    memset(&g_status, 0, sizeof(g_status));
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

    /* Порядок обязателен для IDF: set_mode -> set_config -> start. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  /* NVS ведём сами */
    ESP_ERROR_CHECK(esp_wifi_set_mode(mode_to_idf(g_cfg.mode)));
    configure_ap();
    if (g_cfg.mode != OMNIA_WIFI_MODE_AP) {
        (void)configure_sta();
    }
    ESP_ERROR_CHECK(esp_wifi_start());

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
    *out = g_status;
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
