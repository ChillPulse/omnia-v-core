/**
 * @file    omnia_web.c
 * @brief   HTTP-сервер и JSON-API управления OMNIA.
 *
 *          Решения (см. docs/WEB_UI_ARCHITECTURE_RU.md):
 *           - состояние отдаём из последнего EVT_STATUS AT32, а не из своих
 *             переменных: если AT32 молчит, UI видит online=false;
 *           - любая изменяющая команда требует заголовок X-OMNIA: 1 (защита
 *             от CSRF: сторонний сайт не сможет отправить такой запрос без
 *             preflight, а мы CORS не разрешаем);
 *           - коды ошибок AT32 транслируются в HTTP (409/422/501/504);
 *           - /api/state — единственный опрашиваемый эндпоинт, 1 Гц.
 */

#include "omnia_web.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"

#include "omnia_esp32.h"
#include "omnia_protocol.h"
#include "lcd_st7789.h"
#include "omnia_diag.h"
#include "omnia_tone.h"
#include "omnia_web_api.h"
#include "omnia_mdns.h"
#include "omnia_wifi.h"
#include "omnia_ws.h"
#include "omnia_radio.h"
#include "omnia_radio_parser.h"
#include "omnia_radio_favorites.h"
#include "omnia_radio_favorites_store.h"
#include "omnia_dlna.h"
#include "omnia_dlna_http.h"
#include "omnia_pcm_prebuffer.h"
#include "omnia_lufs.h" /* clamp(user+trim): replaygain текущей станции */

static const char *TAG = "omnia_web";

/* Страница — сгенерированный C-массив (scripts/gen_web_assets.py).
 * Не EMBED_FILES: PlatformIO не доставляет .S-файл, который IDF для него
 * генерирует, и сборка падает на Windows. Массив собирается везде. */
extern const uint8_t  omnia_ui_html[];
extern const uint32_t omnia_ui_html_len;

#define OMNIA_WEB_STATUS_MAX_AGE_MS  2500U   /* > 2 периодов статуса AT32 (1 Гц), */
                                             /* docs: at32_age_ms > 2500 -> offline */
#define OMNIA_WEB_CMD_TIMEOUT_MS     400U

static httpd_handle_t s_server;

/* HTTPD executes URI handlers on one server task. Keep the comparatively large
 * radio JSON/status workspace out of its 8 KiB task stack; the response is
 * sent synchronously before the next handler can reuse this storage. */
typedef struct {
    omnia_radio_status_t status;
    char station[OMNIA_RADIO_STATION_CAP * 2U];
    char title[OMNIA_RADIO_TITLE_CAP * 2U];
    char error[OMNIA_RADIO_STATION_CAP * 2U];
    char url[OMNIA_RADIO_URL_CAP * 2U];
    char requested_url[OMNIA_RADIO_URL_CAP * 2U];
    char codec[16];
    char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP * 2U];
    char custom_url[OMNIA_RADIO_URL_CAP];
    char custom_name[OMNIA_RADIO_STATION_CAP];
    char custom_url_json[OMNIA_RADIO_URL_CAP * 2U];
    char custom_name_json[OMNIA_RADIO_STATION_CAP * 6U];
    omnia_web_radio_snapshot_t web_snap;
    char lufs_url_json[OMNIA_WEB_STATE_LUFS_URL_CAP * 2U];
    /* Два экранированных URL по 2048 + прочие поля не влезали в 6144. */
    char body[8192];
} radio_get_workspace_t;

#define OMNIA_WEB_RADIO_POST_BODY_CAP \
    (OMNIA_RADIO_URL_CAP * 2U + OMNIA_RADIO_STATION_CAP * 2U + 128U)
EXT_RAM_BSS_ATTR static radio_get_workspace_t s_radio_get_workspace;
EXT_RAM_BSS_ATTR static char s_radio_post_body[OMNIA_WEB_RADIO_POST_BODY_CAP];
/* Единственная RAM-копия списка живёт в store (s_favorites): рабочей
 * дубль-копии s_radio_favorites_work больше нет — правки/импорт/JSON идут
 * прямо по store под его мьютексом (см. h_radio_favorites_*). */
EXT_RAM_BSS_ATTR static char s_radio_favorites_post_body[OMNIA_RADIO_FAVORITES_JSON_MAX + 1U];
EXT_RAM_BSS_ATTR static char s_radio_favorite_name_json[OMNIA_RADIO_STATION_CAP * 2U];
EXT_RAM_BSS_ATTR static char s_radio_favorite_url_json[OMNIA_RADIO_URL_CAP * 2U];
/* ?url=... (легкий ответ одного элемента для автоскана LUFS): буферы в
 * Octal PSRAM — стек httpd и внутренний SRAM не растут. */
EXT_RAM_BSS_ATTR static char s_favorites_query[OMNIA_RADIO_URL_CAP + 64U];
EXT_RAM_BSS_ATTR static char s_favorites_url_filter[OMNIA_RADIO_URL_CAP];
/* Строка CSV-экспорта (Этап 2.1): экранирование удваивает кавычки — ×2. */
EXT_RAM_BSS_ATTR static char s_radio_favorites_csv_line[
    (OMNIA_RADIO_STATION_CAP + OMNIA_RADIO_URL_CAP) * 2U + 32U];
EXT_RAM_BSS_ATTR static omnia_wifi_ap_t s_wifi_scan_aps[OMNIA_WIFI_SCAN_MAX];
EXT_RAM_BSS_ATTR static char s_wifi_scan_response[3072];
/* GET /api/dlna: снимок с title/artist/next_* не влезает в малый стековый
 * буфер обработчика — держим ответ в Octal PSRAM (httpd один, последовательно). */
EXT_RAM_BSS_ATTR static char s_dlna_state_json[1024];

/* ==========================================================================
 *  Утилиты ответа
 * ========================================================================== */

static esp_err_t send_json(httpd_req_t *req, int http_status, const char *body)
{
    httpd_resp_set_status(req, http_status == 200 ? "200 OK"
                           : http_status == 400 ? "400 Bad Request"
                           : http_status == 404 ? "404 Not Found"
                           : http_status == 409 ? "409 Conflict"
                           : http_status == 413 ? "413 Payload Too Large"
                           : http_status == 422 ? "422 Unprocessable Entity"
                           : http_status == 501 ? "501 Not Implemented"
                           : http_status == 503 ? "503 Service Unavailable"
                           : http_status == 202 ? "202 Accepted"
                           : http_status == 502 ? "502 Bad Gateway"
                           : http_status == 504 ? "504 Gateway Timeout"
                           : "500 Internal Server Error");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_err(httpd_req_t *req, omnia_web_err_t err)
{
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", omnia_web_err_name(err));
    return send_json(req, omnia_web_http_status(err), buf);
}

/* Плейлист радио не принимает временные локальные потоковые ссылки
 * (http://<lan-ip>:<ephemeral-port>/...): такой адрес живёт только на время
 * контроллера. Проверка чисто серверная, независимо от полей запроса. */
static bool radio_save_blocked_temporary(const char *url)
{
    if (!url || !url[0]) return false;
    return omnia_radio_favorites_url_is_temporary_stream(url);
}

static esp_err_t send_temporary_stream_save_error(httpd_req_t *req)
{
    return send_json(req, 400,
        "{\"ok\":false,\"error\":\"Временная локальная ссылка нельзя сохранить в плейлист радио\"}");
}

/* Чтение тела запроса в буфер (тело больше OMNIA_WEB_BODY_MAX отвергаем). */
static int read_body(httpd_req_t *req, char *buf, size_t cap)
{
    if (!req || !buf || cap == 0U || req->content_len == 0U ||
        req->content_len >= cap || req->content_len > (size_t)INT_MAX) {
        return -1;
    }
    size_t received = 0U;
    while (received < req->content_len) {
        const size_t remaining = req->content_len - received;
        if (remaining > (size_t)INT_MAX) return -1;
        const int r = httpd_req_recv(req, buf + received, (int)remaining);
        if (r <= 0 || (size_t)r > remaining) return -1;
        received += (size_t)r;
    }
    buf[received] = '\0';
    return (int)received;
}

/* Изменяющие запросы: только POST + заголовок X-OMNIA: 1. */
static bool check_csrf(httpd_req_t *req)
{
    char hdr[8] = {0};
    if (httpd_req_get_hdr_value_str(req, OMNIA_WEB_CSRF_HEADER, hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    return strcmp(hdr, OMNIA_WEB_CSRF_VALUE) == 0;
}

/* ==========================================================================
 *  Яркость экрана: запрошенное значение
 * ==========================================================================
 *
 * Дисплей может быть ещё не подключён (стенд, пайка), но пользователь уже
 * двигает ползунок. Поэтому храним ЗАПРОШЕННУЮ яркость отдельно от применённой
 * ШИМ: она живёт в RAM и NVS, отдаётся в /api/state вместе с признаком
 * applied. Иначе ползунок в UI отпрыгивал: состояние возвращало 0 % (или то,
 * что осталось в драйвере), и бегунок ехал назад.
 */
#define OMNIA_WEB_BL_NS       "omnia_cfg"
#define OMNIA_WEB_BL_KEY      "bl_pct"
#define OMNIA_WEB_BL_DEFAULT  100U

static uint8_t s_bl_target = OMNIA_WEB_BL_DEFAULT;   /* 0..100 %, что просили */
static bool    s_bl_loaded;                         /* NVS уже прочитан */

static void bl_load_once(void)
{
    if (s_bl_loaded) return;
    s_bl_loaded = true;   /* читаем NVS ровно один раз, даже если он пуст */

    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t pct = 0U;
    if (nvs_get_u8(h, OMNIA_WEB_BL_KEY, &pct) == ESP_OK && pct <= 100U) {
        s_bl_target = pct;
    }
    nvs_close(h);
}

static void bl_save(uint8_t pct)
{
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, OMNIA_WEB_BL_KEY, pct) == ESP_OK) {
        (void)nvs_commit(h);
    }
    nvs_close(h);
}

/* Запрошенная яркость 0..100 % (последнее значение из Web-UI). */
uint8_t omnia_web_backlight_target(void)
{
    bl_load_once();
    return s_bl_target;
}

/* Применена ли запрошенная яркость к ШИМ: экран подключён, подсветка настроена
 * и драйвер уже знает то же значение. */
bool omnia_web_backlight_applied(void)
{
    return omnia_lcd_backlight_ready() &&
           omnia_lcd_get_backlight() == omnia_web_backlight_target();
}

/* ==========================================================================
 *  Автозапуск при включении (Этап 2.1, NVS omnia_cfg)
 * ==========================================================================
 *
 *  «Автозапуск при включении» (autoplay, по умолчанию ВКЛ) + последний
 *  активный источник (last_src: ESP32_I2S/BT/USB-DAC) — при подаче питания
 *  прошивка сама возвращает тракт и (для интернет-радио) возобновляет
 *  последнюю станцию. Значения читаются лениво, как и яркость: NVS-ключ
 *  может отсутствовать (первый запуск) — тогда дефолт ON / источник ESP32.
 */
#define OMNIA_WEB_AUTOPLAY_KEY  "autoplay"
#define OMNIA_WEB_LAST_SRC_KEY  "last_src"

static bool s_autoplay_loaded;
static bool s_autoplay_on = true;    /* дефолт: автозапуск включён */
static bool s_last_src_loaded;
static uint8_t s_last_src = (uint8_t)OMNIA_SRC_ESP32_I2S;

static void autoplay_load_once(void)
{
    if (s_autoplay_loaded && s_last_src_loaded) return;
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READONLY, &h) != ESP_OK) {
        s_autoplay_loaded = true;
        s_last_src_loaded = true;
        return;
    }
    if (!s_autoplay_loaded) {
        uint8_t on = 1U;
        if (nvs_get_u8(h, OMNIA_WEB_AUTOPLAY_KEY, &on) == ESP_OK)
            s_autoplay_on = (on != 0U);
        s_autoplay_loaded = true;   /* ключа нет → остаётся дефолт ON */
    }
    if (!s_last_src_loaded) {
        uint8_t src = (uint8_t)OMNIA_SRC_ESP32_I2S;
        if (nvs_get_u8(h, OMNIA_WEB_LAST_SRC_KEY, &src) == ESP_OK)
            s_last_src = src;
        s_last_src_loaded = true;
    }
    nvs_close(h);
}

bool omnia_web_autoplay_enabled(void)
{
    autoplay_load_once();
    return s_autoplay_on;
}

void omnia_web_set_autoplay(bool on)
{
    autoplay_load_once();
    s_autoplay_on = on;
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, OMNIA_WEB_AUTOPLAY_KEY, on ? 1U : 0U) == ESP_OK)
        (void)nvs_commit(h);
    nvs_close(h);
}

uint8_t omnia_web_last_source(void)
{
    autoplay_load_once();
    return s_last_src;
}

void omnia_web_save_last_source(uint8_t src)
{
    autoplay_load_once();
    if (src == s_last_src) return;
    s_last_src = src;
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, OMNIA_WEB_LAST_SRC_KEY, src) == ESP_OK)
        (void)nvs_commit(h);
    nvs_close(h);
}

#define OMNIA_WEB_RADIO_BUF_KEY "radio_buf_ms"
/* Одноразовый флаг миграции: старый дефолт 1500 (BALANCED) из прошивок до
 * «Авто» трактуется как «значение не выбиралось» → auto; явно выбранный
 * позже «Баланс (1500)» после флага переживает перезагрузки. */
#define OMNIA_WEB_RADIO_BUF_MIG_KEY "radio_buf_mig"

static bool s_radio_buf_loaded;
static uint16_t s_radio_buf_ms = (uint16_t)OMNIA_PCM_PREBUFFER_AUTO_MS;

static const char *radio_buffer_mode_name(uint16_t ms)
{
    if (ms == (uint16_t)OMNIA_PCM_PREBUFFER_AUTO_MS) return "auto";
    if (ms == (uint16_t)OMNIA_PCM_PREBUFFER_FAST_MS) return "fast";
    if (ms == (uint16_t)OMNIA_PCM_PREBUFFER_STRONG_MS) return "strong";
    return "balanced";
}

uint16_t omnia_web_radio_buffer_ms(void)
{
    if (s_radio_buf_loaded) return s_radio_buf_ms;
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) == ESP_OK) {
        uint16_t saved = (uint16_t)OMNIA_PCM_PREBUFFER_DEFAULT_MS;
        if (nvs_get_u16(h, OMNIA_WEB_RADIO_BUF_KEY, &saved) == ESP_OK &&
            omnia_pcm_prebuffer_valid_preset_ms(saved)) {
            s_radio_buf_ms = saved;
        }
        /* Отсутствие ключа уже даёт auto (статическая инициализация);
         * миграция ловит сохранённый старый дефолт 1500 — ровно один раз,
         * чтобы явный выбор «Баланс (1500)» после неё не схлопывался. */
        uint8_t migrated = 0;
        (void)nvs_get_u8(h, OMNIA_WEB_RADIO_BUF_MIG_KEY, &migrated);
        if (migrated != 1U) {
            if (s_radio_buf_ms == (uint16_t)OMNIA_PCM_PREBUFFER_BALANCED_MS) {
                s_radio_buf_ms = (uint16_t)OMNIA_PCM_PREBUFFER_AUTO_MS;
                (void)nvs_set_u16(h, OMNIA_WEB_RADIO_BUF_KEY, s_radio_buf_ms);
            }
            (void)nvs_set_u8(h, OMNIA_WEB_RADIO_BUF_MIG_KEY, 1U);
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
    s_radio_buf_loaded = true;
    return s_radio_buf_ms;
}

esp_err_t omnia_web_set_radio_buffer_ms(uint16_t ms)
{
    if (!omnia_pcm_prebuffer_valid_preset_ms(ms)) return ESP_ERR_INVALID_ARG;
    (void)omnia_web_radio_buffer_ms();
    s_radio_buf_ms = ms;
    omnia_audio_set_prebuffer_ms(ms);
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u16(h, OMNIA_WEB_RADIO_BUF_KEY, ms) == ESP_OK)
            (void)nvs_commit(h);
        nvs_close(h);
    }
    return ESP_OK;
}

/* ==========================================================================
 *  Громкость: последнее значение ползунка в NVS (дебаунс 1.5 с)
 * ==========================================================================
 *
 *  NVS не умеет float — храним десятые дБ (int32, -960..0). Слайдер шлёт
 *  POST /api/volume на каждое движение: во flash пишемся только через 1.5 с
 *  после ПОСЛЕДНЕГО движения (esp_timer one-shot перезапускается) — окно
 *  дебаунса 1–2 с из ТЗ, httpd не блокируется, NVS не изнашивается.
 *  app_main() читает значение ДО автозапуска и отправляет на AT32 — без
 *  сохранённого значения стартует безопасный -30 дБ (дефолт AT32-движка).
 */
#define OMNIA_WEB_VOL_KEY           "vol_db"
#define OMNIA_WEB_VOL_DEFAULT_TB    (-300)                 /* -30.0 дБ */
#define OMNIA_WEB_VOL_SAVE_DELAY_US (1500 * 1000)          /* 1.5 с */

static bool    s_vol_loaded;
static int32_t s_vol_tenths   = OMNIA_WEB_VOL_DEFAULT_TB; /* RAM-копия */
static int32_t s_vol_pending  = OMNIA_WEB_VOL_DEFAULT_TB; /* ждёт flash */
static esp_timer_handle_t s_vol_save_timer;

static void vol_save_flush(void)
{
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_i32(h, OMNIA_WEB_VOL_KEY, s_vol_pending) == ESP_OK)
        (void)nvs_commit(h);
    nvs_close(h);
}

static void vol_save_timer_cb(void *arg)
{
    (void)arg;
    vol_save_flush();
}

static void vol_load_once(void)
{
    if (s_vol_loaded) return;
    s_vol_loaded = true;   /* читаем NVS ровно один раз, даже если пуст */
    nvs_handle_t h;
    if (nvs_open(OMNIA_WEB_BL_NS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t tb = OMNIA_WEB_VOL_DEFAULT_TB;
    if (nvs_get_i32(h, OMNIA_WEB_VOL_KEY, &tb) == ESP_OK &&
        tb >= -960 && tb <= 0) {
        s_vol_tenths = tb;
        s_vol_pending = tb;
    }
    nvs_close(h);
}

float omnia_web_volume_db(void)
{
    vol_load_once();
    return (float)s_vol_tenths / 10.0f;
}

void omnia_web_save_volume_db(float vol_db)
{
    vol_load_once();
    float clamped = vol_db;
    if (clamped < -96.0f) clamped = -96.0f;
    if (clamped > 0.0f)   clamped = 0.0f;
    s_vol_tenths = (int32_t)lroundf(clamped * 10.0f);
    s_vol_pending = s_vol_tenths;   /* RAM видна сразу, flash — после окна */
    if (!s_vol_save_timer) {
        const esp_timer_create_args_t targs = {
            .callback = vol_save_timer_cb,
            .name = "vol_save",
        };
        if (esp_timer_create(&targs, &s_vol_save_timer) != ESP_OK) {
            vol_save_flush();       /* таймер недоступен — пишем немедленно */
            return;
        }
    }
    (void)esp_timer_stop(s_vol_save_timer);   /* перезапуск окна дебаунса */
    (void)esp_timer_start_once(s_vol_save_timer, OMNIA_WEB_VOL_SAVE_DELAY_US);
}

/* ==========================================================================
 *  Метрики ESP32 для OSD-монитора
 * ==========================================================================
 *
 * Только чтение счётчиков и регистров: никаких проходов по куче и опросов
 * задач. heap_caps_get_free_size()/get_largest_free_block() — счётчики
 * аллокатора, температура кристалла — регистр встроенного датчика.
 */
static temperature_sensor_handle_t s_temp_sensor;   /* NULL = датчик недоступен */
static bool                        s_temp_tried;

static void metrics_temp_init_once(void)
{
    if (s_temp_tried) return;
    s_temp_tried = true;
    const temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 50);
    if (temperature_sensor_install(&cfg, &s_temp_sensor) == ESP_OK) {
        if (temperature_sensor_enable(s_temp_sensor) != ESP_OK) {
            s_temp_sensor = NULL;   /* без enable читать нельзя */
        }
    } else {
        s_temp_sensor = NULL;
    }
}

/* Температура кристалла в десятых долях °C; INT16_MIN — нет данных. */
static int16_t metrics_temp_c10(void)
{
    metrics_temp_init_once();
    if (s_temp_sensor == NULL) return INT16_MIN;
    float c = 0.0f;
    if (temperature_sensor_get_celsius(s_temp_sensor, &c) != ESP_OK) {
        return INT16_MIN;
    }
    return (int16_t)(c * 10.0f);
}

/* ==========================================================================
 *  Сборка состояния
 * ========================================================================== */

/* Хост из заголовка Origin (без схемы, порта и пути). */
static void origin_host(const char *origin, char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    out[0] = '\0';
    if (!origin || !*origin) return;
    const char *p = strstr(origin, "://");
    p = p ? p + 3 : origin;
    size_t o = 0U;
    while (p[o] != '\0' && p[o] != '/' && p[o] != ':' && o < cap - 1U) {
        out[o] = p[o];
        ++o;
    }
    out[o] = '\0';
}

/* WS-канал принимаем только со своих адресов: IP устройства, omnia.local
 * (mDNS) и localhost для отладки с ПК. Чужой origin = чужой сайт в браузере. */
bool omnia_web_origin_allowed(const char *origin)
{
    if (!origin || !*origin) {
        return false;   /* handshake из браузера всегда несёт Origin */
    }
    char host[64];
    origin_host(origin, host, sizeof(host));
    if (host[0] == '\0') return false;
    if (strcmp(host, OMNIA_WIFI_MDNS_HOST) == 0) return true;
    if (strcmp(host, OMNIA_WIFI_MDNS_HOST ".local") == 0) return true;
    if (strcmp(host, "localhost") == 0) return true;

    char ip[24];
    omnia_wifi_get_ip(ip, sizeof(ip));
    if (ip[0] != '\0' && strcmp(host, ip) == 0) return true;
    /* В AP-режиме IP интерфейса может быть ещё не готов — адрес AP известен. */
    return strcmp(host, OMNIA_WIFI_AP_IP) == 0;
}

/* Экранирование строки для JSON (SSID может содержать кавычки/юникод).
 * Реализация общая с host-тестами; cap==0 и NULL проверяются там же. */
static void json_escape(const char *in, char *out, size_t cap)
{
    omnia_web_json_escape(in, out, cap);
}

static const char *wifi_state_name(omnia_wifi_state_t st)
{
    switch (st) {
    case OMNIA_WIFI_STATE_STA_CONNECTED:  return "sta";
    case OMNIA_WIFI_STATE_STA_CONNECTING: return "connecting";
    case OMNIA_WIFI_STATE_FALLBACK_AP:    return "fallback_ap";
    case OMNIA_WIFI_STATE_AP:
    default:                              return "ap";
    }
}

static const char *radio_state_name(omnia_radio_state_t state)
{
    switch (state) {
    case OMNIA_RADIO_CONNECTING: return "connecting";
    case OMNIA_RADIO_BUFFERING: return "buffering";
    case OMNIA_RADIO_PLAYING: return "playing";
    case OMNIA_RADIO_PAUSED: return "paused";
    case OMNIA_RADIO_ERROR: return "error";
    case OMNIA_RADIO_STOPPED:
    default: return "stopped";
    }
}

/* Общий сборщик JSON состояния: его используют и GET /api/state, и WebSocket. */
esp_err_t omnia_web_build_state(char *out, size_t cap)
{
    if (!out || cap == 0U) return ESP_ERR_INVALID_ARG;

    /* Страховка для случая «Web-UI ответил раньше LCD»: lcd_init() поднимает
     * подсветку на 100 %, а пользователь уже выбрал, скажем, 40 %. Применяем
     * запрошенное значение, как только подсветка стала доступна. */
    static bool bl_restored;
    if (!bl_restored && omnia_lcd_backlight_ready()) {
        bl_restored = true;
        if (omnia_lcd_get_backlight() != omnia_web_backlight_target()) {
            (void)omnia_lcd_set_backlight(omnia_web_backlight_target());
        }
    }

    omnia_at32_status_t st;
    /* Истина — свежий EVT_STATUS AT32. Устаревший статус не выдаём за текущий:
     * UI должен показать «связь с AT32 потеряна», а не замороженную картинку. */
    const bool fresh = omnia_at32_get_recent_status(&st, OMNIA_WEB_STATUS_MAX_AGE_MS);
    const bool mclk_known = omnia_at32_status_mclk_known();

    omnia_wifi_status_t wifi;
    omnia_wifi_get_status(&wifi);
    char ap_ssid[OMNIA_WIFI_SSID_MAX * 2 + 8];
    char sta_ssid[OMNIA_WIFI_SSID_MAX * 2 + 8];
    char ip[24];
    char reason_text[96];
    char reason_json[160];
    json_escape(wifi.ap_ssid, ap_ssid, sizeof(ap_ssid));
    json_escape(wifi.sta_ssid, sta_ssid, sizeof(sta_ssid));
    omnia_wifi_get_ip(ip, sizeof(ip));
    omnia_wifi_reason_text(wifi.last_disconnect_reason, reason_text, sizeof(reason_text));
    json_escape(reason_text, reason_json, sizeof(reason_json));

    /* Неблокирующий снимок состояния радио для /api/state и WS-кадра статуса:
     * omnia_radio_get_web_snapshot() читает компактный кэш короткой критической
     * секцией без ожидания сетевой задачи радио и без блокировки на g_ring_lock.
     * Форматирование объекта "radio":{...,"lufs":%d,"lufs_url":"%s"} выполняет
     * чистая функция omnia_web_format_radio_json() (omnia_web_api.c). Буферы
     * статические в Octal PSRAM — 8-КБ стек httpd не растёт. */
    static EXT_RAM_BSS_ATTR omnia_web_radio_snapshot_t radio_snap;
    static EXT_RAM_BSS_ATTR char radio_json[1280];
    omnia_web_radio_snapshot_init(&radio_snap);
    omnia_radio_get_web_snapshot(&radio_snap);
    if (omnia_web_format_radio_json(&radio_snap, radio_json, sizeof(radio_json)) < 0) {
        omnia_web_radio_snapshot_init(&radio_snap);
        (void)omnia_web_format_radio_json(&radio_snap, radio_json, sizeof(radio_json));
    }
    const char *wifi_state = wifi_state_name(wifi.state);
    /* Режим NETWORK для UI: в этой сборке доступен только веб-радио. */
    const char *net_mode = "radio";
    int n;
    if (fresh) {
        n = snprintf(out, cap,
            "{\"ok\":true,\"online\":true,"
            "\"fs_hz\":%lu,\"muted\":%s,\"vol_db\":%.1f,\"vol_target_db\":%.1f,"
            "\"source\":\"%s\",\"source_id\":%u,"
            "\"bit_perfect\":%s,\"vbus\":%s,\"usb_port\":%u,"
            "\"dc_fault\":%s,\"clips\":%u,\"cpu_pct\":%u,"
            "\"amp_pwr\":%s,\"amp_mute_mode\":%u,"
            "\"backlight\":%u,\"backlight_applied\":%s,\"ws\":%s,"
            "\"sys\":{\"heap_free\":%u,\"heap_min\":%u,\"heap_block\":%u,"
            "\"psram_free\":%u,\"psram_total\":%u,\"temp_c10\":%d,"
            "\"uptime_s\":%lu},"
            "\"tone\":{\"active\":%s,\"remaining_s\":%lu},"
            "\"mclk\":{\"known\":%s,\"on\":%s},"
            "%s,"
            "\"wifi\":{\"state\":\"%s\",\"ap_ssid\":\"%s\",\"sta_ssid\":\"%s\","
            "\"rssi\":%d,\"ip\":\"%s\",\"sta_connected\":%s,"
            "\"last_disconnect_reason\":%u,\"last_disconnect_text\":\"%s\"},\"net_mode\":\"%s\"}",
            (unsigned long)st.sample_rate_hz,
            st.muted ? "true" : "false",
            (double)st.current_vol_db,
            (double)st.target_vol_db,
            omnia_web_source_name((omnia_i2s_source_t)st.active_i2s_src),
            (unsigned)st.active_i2s_src,
            st.bit_perfect_mode ? "true" : "false",
            st.usb_vbus_detected ? "true" : "false",
            (unsigned)st.usb_active_port,
            st.dc_fault_tripped ? "true" : "false",
            (unsigned)st.clip_events,
            (unsigned)st.cpu_load_percent,
            st.amp_pwr_enabled ? "true" : "false",
            (unsigned)st.amp_mute_mode,
            (unsigned)omnia_web_backlight_target(),
            omnia_web_backlight_applied() ? "true" : "false",
            omnia_ws_has_clients() ? "true" : "false",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
            (int)metrics_temp_c10(),
            (unsigned long)(esp_timer_get_time() / 1000000LL),
            omnia_tone_is_running() ? "true" : "false",
            (unsigned long)omnia_tone_remaining_s(),
            mclk_known ? "true" : "false",
            st.mclk_en ? "true" : "false",
            radio_json,
            wifi_state, ap_ssid, sta_ssid, (int)wifi.rssi, ip,
            wifi.sta_connected ? "true" : "false",
            (unsigned)wifi.last_disconnect_reason, reason_json, net_mode);
    } else {
        n = snprintf(out, cap,
            "{\"ok\":true,\"online\":false,"
            "\"backlight\":%u,\"backlight_applied\":%s,"
            "\"sys\":{\"heap_free\":%u,\"heap_min\":%u,\"heap_block\":%u,"
            "\"psram_free\":%u,\"psram_total\":%u,\"temp_c10\":%d,"
            "\"uptime_s\":%lu},"
            "\"tone\":{\"active\":%s,\"remaining_s\":%lu},"
            "\"wifi\":{\"state\":\"%s\",\"ap_ssid\":\"%s\",\"sta_ssid\":\"%s\","
            "\"rssi\":%d,\"ip\":\"%s\",\"sta_connected\":%s,"
            "\"last_disconnect_reason\":%u,\"last_disconnect_text\":\"%s\"},\"net_mode\":\"%s\"}",
            (unsigned)omnia_web_backlight_target(),
            omnia_web_backlight_applied() ? "true" : "false",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
            (int)metrics_temp_c10(),
            (unsigned long)(esp_timer_get_time() / 1000000LL),
            omnia_tone_is_running() ? "true" : "false",
            (unsigned long)omnia_tone_remaining_s(),
            wifi_state, ap_ssid, sta_ssid, (int)wifi.rssi, ip,
            wifi.sta_connected ? "true" : "false",
            (unsigned)wifi.last_disconnect_reason, reason_json, net_mode);
    }
    return (n > 0 && (size_t)n < cap) ? ESP_OK : ESP_FAIL;
}

/* ==========================================================================
 *  Обработчики
 * ========================================================================== */

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)omnia_ui_html, (ssize_t)omnia_ui_html_len);
}

/* /api/state?light=1 — срез только для управления трактом.
 *
 * Полный статус тянет Wi-Fi-поля (SSID с JSON-экранированием), имя IP, причину
 * отказа и температуру с датчика. Пока пользователь ведёт бегунок громкости,
 * экран перерисовывается из локального значения, а из устройства нужны только
 * цель громкости, mute, источник и Fs. Отдаём их отдельной маленькой строкой:
 * и ESP32, и телефон тратят на это втрое меньше. */
/* Печать дБ без плавающей точки в формате: %f в snprintf даёт
 * -Wformat-truncation (размер вывода не ограничен сверху), а нам нужен ровно
 * «−96.0 … 6.0». Считаем десятые доли целым числом — вывод детерминирован. */
static void fmt_db_tenths(char *out, size_t cap, float db)
{
    if (!out || cap == 0U) return;
    /* A damaged/stale MCU status must not turn NaN/Inf into an undefined
     * float-to-int conversion. Clamp before lroundf so its domain is bounded. */
    if (!isfinite(db)) db = 0.0f;
    if (db > 99.9f) db = 99.9f;
    if (db < -99.9f) db = -99.9f;
    int t = (int)lroundf(db * 10.0f);
    if (t > 999)  t = 999;
    if (t < -999) t = -999;
    const bool neg = (t < 0);
    if (neg) t = -t;
    (void)snprintf(out, cap, "%s%d.%d", neg ? "-" : "", t / 10, t % 10);
}

static esp_err_t h_state_light(httpd_req_t *req)
{
    char buf[384];
    char vol_now[20], vol_target[20];   /* запас на знак и 10 цифр %d */
    omnia_at32_status_t st;
    const bool fresh = omnia_at32_get_recent_status(&st, OMNIA_WEB_STATUS_MAX_AGE_MS);
    int n;
    if (fresh) {
        fmt_db_tenths(vol_now, sizeof(vol_now), st.current_vol_db);
        fmt_db_tenths(vol_target, sizeof(vol_target), st.target_vol_db);
        n = snprintf(buf, sizeof(buf),
            "{\"ok\":true,\"online\":true,\"light\":true,"
            "\"fs_hz\":%lu,\"muted\":%s,\"vol_db\":%s,\"vol_target_db\":%s,"
            "\"source\":\"%.10s\",\"source_id\":%u,"
            "\"bit_perfect\":%s,\"dc_fault\":%s,\"clips\":%u,\"cpu_pct\":%u}",
            (unsigned long)st.sample_rate_hz,
            st.muted ? "true" : "false",
            vol_now,
            vol_target,
            omnia_web_source_name((omnia_i2s_source_t)st.active_i2s_src),
            (unsigned)st.active_i2s_src,
            st.bit_perfect_mode ? "true" : "false",
            st.dc_fault_tripped ? "true" : "false",
            (unsigned)st.clip_events,
            (unsigned)st.cpu_load_percent);
    } else {
        n = snprintf(buf, sizeof(buf),
            "{\"ok\":true,\"online\":false,\"light\":true}");
    }
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return send_err(req, OMNIA_WEB_ERR_AT32);
    }
    return send_json(req, 200, buf);
}

static esp_err_t h_state(httpd_req_t *req)
{
    /* Лёгкий срез: пока ползунок в руке, полный статус не нужен. */
    char query[32];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[8];
        if (httpd_query_key_value(query, "light", val, sizeof(val)) == ESP_OK &&
            val[0] == '1') {
            return h_state_light(req);
        }
    }
    /* Стабилизация 24/7: JSON состояния (2304 Б, буфер PR #46) живёт в
     * статике Octal PSRAM, а не на стеке httpd-задачи — прежний локальный
     * char buf[2304] вместе с вызываемым snprintf вылезал за стек и
     * расходовал внутреннюю SRAM (дефицит 19 КБ). Зеркало WS-пуша
     * (omnia_ws.c: s_state_json): httpd сериализует запросы, статик безопасен. */
    static EXT_RAM_BSS_ATTR char s_state_buf[2304];
    if (omnia_web_build_state(s_state_buf, sizeof(s_state_buf)) != ESP_OK) {
        return send_err(req, OMNIA_WEB_ERR_AT32);
    }
    return send_json(req, 200, s_state_buf);
}

static esp_err_t h_info(httpd_req_t *req)
{
    omnia_sys_info_t info;
    const esp_err_t err = omnia_at32_query_sys_info(&info, OMNIA_WEB_CMD_TIMEOUT_MS);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    char buf[256];
    const int n = snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"fw_major\":%u,\"fw_minor\":%u,\"fw_patch\":%u,"
        "\"sysclk_hz\":%u,\"flash_bytes\":%lu,"
        "\"sram_kb\":%u,\"flash_present\":%s}",
        (unsigned)info.fw_major, (unsigned)info.fw_minor,
        (unsigned)info.fw_patch, (unsigned)info.sysclk_hz,
        (unsigned long)info.ext_flash_bytes, (unsigned)info.sram_size_kb,
        info.ext_flash_present ? "true" : "false");
    return (n > 0 && (size_t)n < sizeof(buf)) ? send_json(req, 200, buf)
                                                 : send_err(req, OMNIA_WEB_ERR_AT32);
}

static esp_err_t post_cmd(httpd_req_t *req, uint8_t cmd,
                          const void *payload, size_t len)
{
    /* WP: команды AT32 меняют тракт — без CSRF-заголовка не принимаем. */
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    const esp_err_t err = omnia_at32_send_cmd_sync(cmd, payload, (uint16_t)len,
                                                   OMNIA_WEB_CMD_TIMEOUT_MS);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    /* Кто-то слушает WS — пушим новое состояние сразу, UI не ждёт 1 Гц. */
    omnia_ws_notify();
    return send_json(req, 200, "{\"ok\":true}");
}

static esp_err_t h_volume(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    omnia_cmd_volume_t v;
    if (n < 0 || !omnia_web_parse_volume(body, (size_t)n, &v)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    /* LUFS: итог на AT32 = clamp(user + trim, -96, 0) — поправка станции
     * едет через replaygain_db, ползунок пользователя не двигается. */
    v.replaygain_db = omnia_lufs_replaygain_db(
        v.volume_db, omnia_radio_lufs_trim_half_db());
    const esp_err_t err = post_cmd(req, OMNIA_CMD_SET_VOLUME, &v, sizeof(v));
    /* Последняя громкость пользователя — в NVS (дебаунс 1.5 с): на холодном
     * старте app_main() восстановит её ДО автозапуска. */
    if (err == ESP_OK) omnia_web_save_volume_db(v.volume_db);
    return err;
}

static esp_err_t h_mute(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on = false;
    omnia_cmd_mute_t m;
    if (n < 0 || !omnia_web_parse_mute(body, (size_t)n, &on, &m)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    return post_cmd(req, on ? OMNIA_CMD_MUTE : OMNIA_CMD_UNMUTE, &m, sizeof(m));
}

static esp_err_t h_fs(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    omnia_cmd_set_fs_t f;
    if (n < 0 || !omnia_web_parse_fs(body, (size_t)n, &f)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    /* Аудит §5.3 (P1): ручной SET_FS во время эфира молча рассинхронизировал
     * бы локальную частоту радио с реальным Fs AT32 — декодер продолжал бы
     * писать кадры старой частоты в перестроенный тракт. Единый контроллер
     * частоты: пока радио держит сессию (включая паузу) — отклоняем. */
    static EXT_RAM_BSS_ATTR omnia_radio_status_t radio;
    omnia_radio_get_status(&radio);
    switch (radio.state) {
    case OMNIA_RADIO_CONNECTING:
    case OMNIA_RADIO_BUFFERING:
    case OMNIA_RADIO_PLAYING:
    case OMNIA_RADIO_PAUSED:
        return send_json(req, 409, "{\"ok\":false,\"error\":\"RADIO_STREAMING\"}");
    default:
        break;
    }
    const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_SET_FS, &f,
                                                   (uint16_t)sizeof(f),
                                                   OMNIA_WEB_CMD_TIMEOUT_MS);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    /* Синхронизируем локальную частоту радио на случай гонки «Stop → Fs →
     * Play»: декодер увидит рассинхрон и пройдёт полную транзакцию
     * MUTE → drain/reset → SET_FS → UNMUTE (см. set_audio_rate). */
    omnia_radio_sync_fs(f.sample_rate_hz);
    omnia_ws_notify();
    return send_json(req, 200, "{\"ok\":true}");
}

static esp_err_t h_source(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    omnia_cmd_source_t s;
    if (n < 0 || !omnia_web_parse_source(body, (size_t)n, &s)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    /* BT и USB-DAC в этой сборке выключены: UI их не показывает, но старый
     * клиент может прислать — честно отвечаем 501. */
    if ((s.source == (uint8_t)OMNIA_SRC_BT_I2S3_ASRC && !OMNIA_UI_ENABLE_BT) ||
        (s.source == (uint8_t)OMNIA_SRC_USB_DAC_UAC1 && !OMNIA_UI_ENABLE_USB_DAC)) {
        return send_err(req, OMNIA_WEB_ERR_UNSUPPORTED);
    }
    const esp_err_t err = post_cmd(req, OMNIA_CMD_SET_I2S_SOURCE, &s, sizeof(s));
    /* Этап 2.1 (автозапуск): запоминаем последний РЕАЛЬНЫЙ источник —
     * служебные «тишина» и «встроенный тон» возобновлять при включении
     * не нужно (в тон OMNIA не должна стартовать сама). */
    if (err == ESP_OK &&
        s.source != (uint8_t)OMNIA_SRC_NONE_SILENCE &&
        s.source != (uint8_t)OMNIA_SRC_INTERNAL_TONE) {
        omnia_web_save_last_source(s.source);
    }
    return err;
}

/* Копия строки для JSON: кавычки, обратный слэш и управляющие символы
 * заменяются пробелом (заголовки из DIDL-Lite не должны ломать ответ). */
static void dlna_json_text(char *dst, size_t cap, const char *src)
{
    size_t o = 0U;
    for (size_t i = 0U; src[i] != '\0' && o + 1U < cap; ++i) {
        const unsigned char c = (unsigned char)src[i];
        dst[o++] = (c < 0x20U || c == '"' || c == '\\') ? ' ' : (char)c;
    }
    dst[o] = '\0';
}

/* GET/POST /api/dlna (раздел 5.4a.3): четыре переключателя и состояние очереди.
 * POST — CSRF-защищён, тело {\"key\":\"dlna_en\",\"on\":true}. */
static esp_err_t h_dlna(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        omnia_dlna_flags_t f;
        omnia_dlna_get_flags(&f);
        omnia_dlna_status_t st;
        if (!omnia_dlna_status_copy(&st)) memset(&st, 0, sizeof(st));
        char now_t[OMNIA_DLNA_TITLE_CAP];
        char artist_t[OMNIA_DLNA_ARTIST_CAP];
        char next_t[OMNIA_DLNA_TITLE_CAP];
        char next_a[OMNIA_DLNA_ARTIST_CAP];
        dlna_json_text(now_t, sizeof(now_t), st.title);
        dlna_json_text(artist_t, sizeof(artist_t), st.artist);
        dlna_json_text(next_t, sizeof(next_t), st.next_title);
        dlna_json_text(next_a, sizeof(next_a), st.next_artist);
        /* title/artist — канонический снимок трека; now_title оставлен
         * алиасом для совместимости с ранее опубликованной формой. */
        snprintf(s_dlna_state_json, sizeof(s_dlna_state_json),
                 "{\"ok\":true,\"dlna_en\":%s,\"next_en\":%s,\"takeover_en\":%s,"
                 "\"vol_en\":%s,\"source_dlna\":%s,\"title\":\"%s\",\"artist\":\"%s\","
                 "\"now_title\":\"%s\","
                 "\"next_set\":%s,\"next_title\":\"%s\",\"next_artist\":\"%s\"}",
                 f.dlna_en ? "true" : "false", f.next_en ? "true" : "false",
                 f.takeover_en ? "true" : "false", f.vol_en ? "true" : "false",
                 omnia_dlna_source_active() ? "true" : "false", now_t, artist_t,
                 now_t, st.next_set ? "true" : "false", next_t, next_a);
        return send_json(req, 200, s_dlna_state_json);
    }
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    char key[24];
    bool on = false;
    if (n < 0 || !omnia_dlna_parse_flag_body(body, key, sizeof(key), &on)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    const esp_err_t err = omnia_dlna_set_flag(key, on);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    omnia_ws_notify();
    return send_json(req, 200, "{\"ok\":true}");
}

/* POST /api/dlna/source {"on":true|false}: выбор источника «DLNA» в блоке
 * «Источник». Включать можно только при dlna_en = 1 (иначе 409). */
static esp_err_t h_dlna_source(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on = false;
    if (n < 0 || !omnia_dlna_parse_on(body, &on)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    omnia_dlna_flags_t f;
    omnia_dlna_get_flags(&f);
    if (on && !f.dlna_en) {
        return send_json(req, 409, "{\"ok\":false,\"error\":\"DLNA_DISABLED\"}");
    }
    const esp_err_t err = omnia_dlna_set_source_active(on);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    omnia_ws_notify();
    return send_json(req, 200, "{\"ok\":true}");
}

/* GET/POST /api/autoplay (Этап 2.1): переключатель «Автозапуск при
 * включении». POST — CSRF-защищён, тело {"on":true|false}. */
static esp_err_t h_autoplay(httpd_req_t *req)
{
    char buf[64];
    if (req->method == HTTP_GET) {
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"autoplay\":%s}",
                 omnia_web_autoplay_enabled() ? "true" : "false");
        return send_json(req, 200, buf);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on;
    if (n < 0 || !omnia_web_json_bool(body, (size_t)n, "on", &on)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    omnia_web_set_autoplay(on);
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"autoplay\":%s}",
             on ? "true" : "false");
    return send_json(req, 200, buf);
}

/* GET/POST /api/diag/uart: подробный UART-лог буферов [DIAG] каждые 250 мс
 * (NVS omnia_cfg/diag_uart, по умолчанию выключен — штатный лог раз в 5 с).
 * POST — CSRF-защищён, тело {"on":true|false}; запись NVS идёт из httpd-задачи. */
static esp_err_t h_diag_uart(httpd_req_t *req)
{
    char buf[64];
    if (req->method == HTTP_GET) {
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"on\":%s}",
                 omnia_diag_enabled() ? "true" : "false");
        return send_json(req, 200, buf);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on;
    if (n < 0 || !omnia_web_json_bool(body, (size_t)n, "on", &on)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    omnia_diag_set_enabled(on);
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"on\":%s}", on ? "true" : "false");
    return send_json(req, 200, buf);
}

/* GET/POST /api/radio/buffer: глубина сетевого PCM-буфера радио (NVS
 * omnia_cfg/radio_buf_ms). Пресеты: 0 (auto — по потоку, дефолт), 600 (fast),
 * 1500 (balanced), 2500 (strong). POST — CSRF-защищён, принимает {"ms":...}
 * или {"mode":"auto"|"fast"|"balanced"|"strong"}. */
static esp_err_t h_radio_buffer(httpd_req_t *req)
{
    char buf[96];
    if (req->method == HTTP_GET) {
        const uint16_t ms = omnia_web_radio_buffer_ms();
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"ms\":%u,\"mode\":\"%s\"}",
                 (unsigned)ms, radio_buffer_mode_name(ms));
        return send_json(req, 200, buf);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    if (n < 0) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    uint16_t ms = 0U;
    float ms_f = 0.0f;
    char mode[16];
    if (omnia_web_json_number(body, (size_t)n, "ms", &ms_f)) {
        if (!isfinite(ms_f) || ms_f < 0.0f || ms_f > 65535.0f) {
            return send_err(req, OMNIA_WEB_ERR_RANGE);
        }
        const uint32_t rounded = (uint32_t)lroundf(ms_f);
        if (!omnia_pcm_prebuffer_valid_preset_ms(rounded)) {
            return send_err(req, OMNIA_WEB_ERR_RANGE);
        }
        ms = (uint16_t)rounded;
    } else if (omnia_web_json_string(body, (size_t)n, "mode", mode, sizeof(mode))) {
        if (strcmp(mode, "auto") == 0) {
            ms = (uint16_t)OMNIA_PCM_PREBUFFER_AUTO_MS;
        } else if (strcmp(mode, "fast") == 0) {
            ms = (uint16_t)OMNIA_PCM_PREBUFFER_FAST_MS;
        } else if (strcmp(mode, "balanced") == 0) {
            ms = (uint16_t)OMNIA_PCM_PREBUFFER_BALANCED_MS;
        } else if (strcmp(mode, "strong") == 0) {
            ms = (uint16_t)OMNIA_PCM_PREBUFFER_STRONG_MS;
        } else {
            return send_err(req, OMNIA_WEB_ERR_RANGE);
        }
    } else {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    if (omnia_web_set_radio_buffer_ms(ms) != ESP_OK) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"ms\":%u,\"mode\":\"%s\"}",
             (unsigned)ms, radio_buffer_mode_name(ms));
    return send_json(req, 200, buf);
}

/* «Авто-уровень громкости (LUFS)»: NVS-флаг radio_cfg/lufs_en (чтение в
 * GET, запись в POST); замер и trim — в omnia_radio.c / sidecar-файле. */
static esp_err_t h_radio_lufs(httpd_req_t *req)
{
    char buf[64];
    if (req->method == HTTP_GET) {
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"enabled\":%s}",
                 omnia_radio_lufs_enabled() ? "true" : "false");
        return send_json(req, 200, buf);
    }
    if (!check_csrf(req)) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on = false;
    if (n < 0 || !omnia_web_json_bool(body, (size_t)n, "enabled", &on))
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    omnia_radio_lufs_set_enabled(on);
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"enabled\":%s}",
             on ? "true" : "false");
    omnia_ws_notify();
    return send_json(req, 200, buf);
}

/* POST /api/tone — стендовый тон. Старт больше НЕ ждёт подтверждения UNMUTE,
 * но всё равно это ~4 синхронные команды AT32: httpd однопоточный, поэтому
 * старт уходит в единственный воркер, а ответ 202 приходит сразу. */
typedef struct {
    float   hz;
    float   dbfs;
    uint8_t seconds;
} tone_start_arg_t;

static QueueHandle_t tone_queue;

static void tone_start_task(void *pv)
{
    (void)pv;
    tone_start_arg_t a;
    while (1) {
        if (xQueueReceive(tone_queue, &a, portMAX_DELAY) == pdTRUE) {
            const omnia_tone_err_t err = omnia_tone_start(a.hz, a.dbfs, a.seconds);
            if (err != OMNIA_TONE_OK) {
                ESP_LOGW(TAG, "Тон не запущен: %s", omnia_tone_err_name(err));
            }
        }
    }
}

static esp_err_t h_tone(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    if (n < 0) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    bool on = false;
    if (!omnia_web_json_bool(body, (size_t)n, "on", &on)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }

    if (!on) {
        const esp_err_t err = omnia_tone_stop();
        if (err != ESP_OK) {
            return send_err(req, omnia_web_err_from_esp(err));
        }
        omnia_ws_notify();
        return send_json(req, 200, "{\"ok\":true}");
    }

    float hz = OMNIA_TONE_DEFAULT_HZ;
    float dbfs = OMNIA_TONE_DEFAULT_DBFS;
    float seconds = 10.0f;
    (void)omnia_web_json_number(body, (size_t)n, "hz", &hz);
    (void)omnia_web_json_number(body, (size_t)n, "dbfs", &dbfs);
    (void)omnia_web_json_number(body, (size_t)n, "seconds", &seconds);
    if (!(seconds >= 1.0f && seconds <= 30.0f)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (!(hz >= 20.0f && hz <= 20000.0f) ||
        !(dbfs >= OMNIA_WEB_TONE_MIN_DBFS && dbfs <= OMNIA_WEB_TONE_MAX_DBFS)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (omnia_tone_is_running()) {
        return send_json(req, 409, "{\"ok\":false,\"error\":\"BUSY\"}");
    }

    tone_start_arg_t arg = { .hz = hz, .dbfs = dbfs, .seconds = (uint8_t)seconds };
    if (tone_queue == NULL || xQueueSend(tone_queue, &arg, 0) != pdTRUE) {
        return send_json(req, 409, "{\"ok\":false,\"error\":\"BUSY\"}");
    }
    omnia_ws_notify();
    return send_json(req, 202, "{\"ok\":true,\"starting\":true}");
}

static esp_err_t h_mclk(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    bool on = false;
    if (n < 0 || !omnia_web_parse_mclk(body, (size_t)n, &on)) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    if (!omnia_at32_status_mclk_known()) {
        /* Старый AT32 не присылает mclk_en — управлять вслепую нельзя. */
        return send_err(req, OMNIA_WEB_ERR_UNSUPPORTED);
    }
    const esp_err_t err = omnia_at32_set_mclk(on);
    if (err != ESP_OK) {
        return send_err(req, omnia_web_err_from_esp(err));
    }
    omnia_ws_notify();
    return send_json(req, 200, "{\"ok\":true}");
}

static esp_err_t h_backlight(httpd_req_t *req)
{
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    if (n < 0) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    float pct = 0.0f;
    if (!omnia_web_json_number(body, (size_t)n, "percent", &pct) ||
        !(pct >= 0.0f && pct <= 100.0f)) {     /* !(a&&b) отсекает NaN */
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }

    const uint8_t want = (uint8_t)(pct + 0.5f);

    /* Запрошенное значение запоминаем ВСЕГДА (RAM + NVS), даже если экрана ещё
     * нет: ползунок в UI должен показывать то, что выбрал пользователь, и после
     * перезагрузки/пайки дисплея яркость восстановится. */
    s_bl_target = want;
    bl_save(want);

    /* Дисплей может быть не подключён (стенд без экрана) — это не ошибка
     * команды: запрос корректен, просто применять пока некуда. */
    const esp_err_t err = omnia_lcd_set_backlight(want);
    omnia_ws_notify();
    if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
        return send_json(req, 200, omnia_web_backlight_applied()
                                         ? "{\"ok\":true,\"applied\":true}"
                                         : "{\"ok\":true,\"applied\":false}");
    }
    return send_err(req, OMNIA_WEB_ERR_AT32);
}

static esp_err_t h_wifi_get(httpd_req_t *req)
{
    omnia_wifi_status_t wifi;
    omnia_wifi_get_status(&wifi);
    char ap[OMNIA_WIFI_SSID_MAX * 2 + 8];
    char sta[OMNIA_WIFI_SSID_MAX * 2 + 8];
    char ip[24];
    char ap_pass[OMNIA_WIFI_AP_PASS_LEN + 1];
    char reason_text[96];
    char reason_json[160];
    json_escape(wifi.ap_ssid, ap, sizeof(ap));
    json_escape(wifi.sta_ssid, sta, sizeof(sta));
    omnia_wifi_get_ip(ip, sizeof(ip));
    omnia_wifi_get_ap_password(ap_pass, sizeof(ap_pass));
    omnia_wifi_reason_text(wifi.last_disconnect_reason, reason_text, sizeof(reason_text));
    json_escape(reason_text, reason_json, sizeof(reason_json));

    char buf[480];
    const int n = snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"state\":\"%s\",\"ap_ssid\":\"%s\",\"ap_pass\":\"%s\","
        "\"sta_ssid\":\"%s\",\"rssi\":%d,\"ip\":\"%s\",\"sta_connected\":%s,"
        "\"fallback_count\":%lu,\"last_disconnect_reason\":%u,"
        "\"last_disconnect_text\":\"%s\"}",
        wifi_state_name(wifi.state),
        ap, ap_pass, sta, (int)wifi.rssi, ip,
        wifi.sta_connected ? "true" : "false",
        (unsigned long)wifi.fallback_count,
        (unsigned)wifi.last_disconnect_reason, reason_json);
    return (n > 0 && (size_t)n < sizeof(buf)) ? send_json(req, 200, buf)
                                                 : send_err(req, OMNIA_WEB_ERR_AT32);
}

/* GET /api/wifi/scan — список сетей для выбора SSID в UI.
 *
 * Два режима в одном эндпоинте, чтобы UI не гадал:
 *   ?start=1  — заявка на скан: обработчик только взводит флаг и отвечает
 *               200 {"ok":true,"scanning":true} за микросекунды, драйвер
 *               трогает фоновая задача через 150 мс;
 *   без флага — отдать последний результат.
 * esp_wifi_scan_start() нельзя звать из httpd: в STA он вешает сокет. */
static esp_err_t h_wifi_scan(httpd_req_t *req)
{
    char query[32];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[8];
        if (httpd_query_key_value(query, "start", val, sizeof(val)) == ESP_OK) {
            (void)omnia_wifi_scan_request();   /* уже идёт — тоже «scanning» */
            return send_json(req, 200, "{\"ok\":true,\"scanning\":true}");
        }
    }

    omnia_wifi_status_t st;
    omnia_wifi_get_status(&st);

    omnia_wifi_ap_t *aps = s_wifi_scan_aps;
    const uint8_t n = omnia_wifi_scan_get(aps, OMNIA_WIFI_SCAN_MAX);

    /* PSRAM BSS: не занимать стек httpd задачей результата Wi-Fi-скана. */
    char *buf = s_wifi_scan_response;
    const size_t buf_cap = sizeof(s_wifi_scan_response);
    int o = snprintf(buf, buf_cap,
                     "{\"ok\":true,\"busy\":%s,\"timed_out\":%s,\"status\":%u,\"age_s\":%u,\"nets\":[",
                     st.scan_busy ? "true" : "false",
                     st.scan_timed_out ? "true" : "false",
                     (unsigned)st.scan_status, (unsigned)st.scan_age_s);
    if (o < 0 || (size_t)o >= buf_cap) return send_err(req, OMNIA_WEB_ERR_AT32);
    for (uint8_t i = 0; i < n && i < OMNIA_WIFI_SCAN_MAX; ++i) {
        char ssid[OMNIA_WIFI_SSID_MAX * 2 + 8];
        json_escape(aps[i].ssid, ssid, sizeof(ssid));
        /* Текущая сеть помечается в списке; когда скан её пропустил, она добавлена в кэш. */
        const bool current = st.sta_connected && strcmp(aps[i].ssid, st.sta_ssid) == 0;
        char bssid[18];
        snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                 aps[i].bssid[0], aps[i].bssid[1], aps[i].bssid[2],
                 aps[i].bssid[3], aps[i].bssid[4], aps[i].bssid[5]);
        const int w = snprintf(buf + o, buf_cap - (size_t)o,
                               "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,"
                               "\"secure\":%s,\"auth\":\"%s\",\"bssid\":\"%s\",\"current\":%s}",
                               i ? "," : "", ssid, (int)aps[i].rssi,
                               (unsigned)aps[i].channel,
                               aps[i].secure ? "true" : "false",
                               omnia_wifi_auth_name(aps[i].authmode), bssid,
                               current ? "true" : "false");
        if (w < 0 || (size_t)w >= buf_cap - (size_t)o) {
            return send_err(req, OMNIA_WEB_ERR_AT32);
        }
        o += w;
    }
    const size_t remaining = buf_cap - (size_t)o;
    const int tail = snprintf(buf + o, remaining, "]}");
    if (tail < 0 || (size_t)tail >= remaining) return send_err(req, OMNIA_WEB_ERR_AT32);
    return send_json(req, 200, buf);
}

static bool parse_bssid(const char *text, uint8_t out[6])
{
    if (!text || strlen(text) != 17U) return false;
    for (size_t i = 0; i < 6U; ++i) {
        const size_t p = i * 3U;
        const int hi = (text[p] >= '0' && text[p] <= '9') ? text[p] - '0' :
                       (text[p] >= 'a' && text[p] <= 'f') ? text[p] - 'a' + 10 :
                       (text[p] >= 'A' && text[p] <= 'F') ? text[p] - 'A' + 10 : -1;
        const int lo = (text[p + 1U] >= '0' && text[p + 1U] <= '9') ? text[p + 1U] - '0' :
                       (text[p + 1U] >= 'a' && text[p + 1U] <= 'f') ? text[p + 1U] - 'a' + 10 :
                       (text[p + 1U] >= 'A' && text[p + 1U] <= 'F') ? text[p + 1U] - 'A' + 10 : -1;
        if (hi < 0 || lo < 0 || (i < 5U && text[p + 2U] != ':')) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static esp_err_t h_wifi_set(httpd_req_t *req)
{
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    char body[OMNIA_WEB_BODY_MAX];
    const int n = read_body(req, body, sizeof(body));
    if (n < 0 || !omnia_web_json_valid(body, (size_t)n)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    omnia_wifi_cfg_t cfg;
    omnia_wifi_get_cfg(&cfg);

    char ssid[OMNIA_WIFI_SSID_MAX + 1];
    char pass[OMNIA_WIFI_PASS_MAX + 1];
    char bssid_text[18];
    if (omnia_web_json_string(body, (size_t)n, "ssid", ssid, sizeof(ssid))) {
        strncpy(cfg.sta_ssid, ssid, sizeof(cfg.sta_ssid) - 1U);
        cfg.sta_ssid[sizeof(cfg.sta_ssid) - 1U] = '\0';
        if (omnia_web_json_string(body, (size_t)n, "pass", pass, sizeof(pass))) {
            strncpy(cfg.sta_pass, pass, sizeof(cfg.sta_pass) - 1U);
            cfg.sta_pass[sizeof(cfg.sta_pass) - 1U] = '\0';
        }
        cfg.mode = strlen(cfg.sta_ssid) > 0 ? OMNIA_WIFI_MODE_STA : OMNIA_WIFI_MODE_AP;
        if (omnia_web_json_string(body, (size_t)n, "bssid", bssid_text, sizeof(bssid_text)) &&
            bssid_text[0] != '\0') {
            if (!parse_bssid(bssid_text, cfg.sta_bssid)) {
                return send_err(req, OMNIA_WEB_ERR_RANGE);
            }
            cfg.sta_bssid_set = true;
        } else {
            cfg.sta_bssid_set = false;
            memset(cfg.sta_bssid, 0, sizeof(cfg.sta_bssid));
        }
    }
    bool ap_always = false;
    if (omnia_web_json_bool(body, (size_t)n, "ap_always", &ap_always)) {
        cfg.ap_always = ap_always;
    }
    if (omnia_wifi_apply(&cfg, true) != ESP_OK) {
        return send_err(req, OMNIA_WEB_ERR_RANGE);
    }
    return send_json(req, 200, "{\"ok\":true}");
}

static esp_err_t h_radio_get(httpd_req_t *req)
{
    radio_get_workspace_t *w = &s_radio_get_workspace;
    omnia_radio_get_status(&w->status);
    omnia_radio_get_web_snapshot(&w->web_snap);
    const int lufs_half_db = (int)omnia_web_radio_lufs_report(
        true, w->web_snap.lufs_half_db != (int8_t)OMNIA_WEB_LUFS_UNCAL,
        w->web_snap.lufs_half_db, w->web_snap.lufs_url, w->web_snap.requested_url);
    const char *lufs_url_src =
        (lufs_half_db != OMNIA_WEB_LUFS_UNCAL) ? w->web_snap.lufs_url : "";
    json_escape(lufs_url_src, w->lufs_url_json, sizeof(w->lufs_url_json));
    json_escape(w->status.station, w->station, sizeof(w->station));
    json_escape(w->status.title, w->title, sizeof(w->title));
    json_escape(w->status.error, w->error, sizeof(w->error));
    json_escape(w->status.url, w->url, sizeof(w->url));
    json_escape(w->status.requested_url, w->requested_url, sizeof(w->requested_url));
    json_escape(w->status.codec, w->codec, sizeof(w->codec));
    json_escape(w->status.content_type, w->content_type, sizeof(w->content_type));
    omnia_radio_get_custom(w->custom_url, sizeof(w->custom_url),
                           w->custom_name, sizeof(w->custom_name));
    json_escape(w->custom_url, w->custom_url_json, sizeof(w->custom_url_json));
    json_escape(w->custom_name, w->custom_name_json, sizeof(w->custom_name_json));
    /* Аудит §7.2: requested_url + station_id — идентичность станции, которую
     * нельзя потерять при HTTP-редиректе (ими подсвечивается активная строка). */
    const int n = snprintf(w->body, sizeof(w->body),
        "{\"ok\":true,\"state\":\"%s\",\"station\":\"%s\","
        "\"title\":\"%s\",\"error\":\"%s\",\"url\":\"%s\","
        "\"requested_url\":\"%s\",\"station_id\":\"%s\","
        "\"codec\":\"%s\",\"bitrate_kbps\":%u,\"bits_per_sample\":%u,"
        "\"sample_rate_hz\":%lu,"
        "\"content_type\":\"%s\",\"lufs\":%d,\"lufs_url\":\"%s\","
        "\"custom_url\":\"%s\",\"custom_name\":\"%s\",\"source\":\"%s\"}",
        radio_state_name(w->status.state), w->station, w->title, w->error,
        w->url, w->requested_url, w->status.station_id, w->codec,
        (unsigned)w->status.bitrate_kbps,
        (unsigned)w->status.bits_per_sample,
        (unsigned long)w->status.sample_rate_hz, w->content_type,
        lufs_half_db, w->lufs_url_json,
        w->custom_url_json, w->custom_name_json, "radio");
    return n > 0 && (size_t)n < sizeof(w->body) ? send_json(req, 200, w->body)
                                                : send_err(req, OMNIA_WEB_ERR_AT32);
}

static esp_err_t radio_favorites_send_item(httpd_req_t *req,
                                           const omnia_radio_favorite_t *item,
                                           bool leading_comma)
{
    json_escape(item->name, s_radio_favorite_name_json,
                sizeof(s_radio_favorite_name_json));
    json_escape(item->url, s_radio_favorite_url_json,
                sizeof(s_radio_favorite_url_json));
    char tail[56];
    const int tail_len = snprintf(tail, sizeof(tail),
                                  item->starred ? "\",\"starred\":true,\"lufs\":%d}" :
                                                  "\",\"starred\":false,\"lufs\":%d}",
                                  (int)item->lufs_trim_half_db);
    if (leading_comma && httpd_resp_sendstr_chunk(req, ",") != ESP_OK) return ESP_FAIL;
    if (httpd_resp_sendstr_chunk(req, "{\"name\":\"") != ESP_OK ||
        httpd_resp_sendstr_chunk(req, s_radio_favorite_name_json) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, "\",\"url\":\"") != ESP_OK ||
        httpd_resp_sendstr_chunk(req, s_radio_favorite_url_json) != ESP_OK)
        return ESP_FAIL;
    return (tail_len > 0 && (size_t)tail_len < sizeof(tail))
        ? httpd_resp_sendstr_chunk(req, tail) : ESP_FAIL;
}

static esp_err_t radio_favorites_send_json(httpd_req_t *req,
                                           const omnia_radio_favorites_t *favorites)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"items\":[") != ESP_OK) return ESP_FAIL;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (radio_favorites_send_item(req, &favorites->items[i], i > 0U) != ESP_OK)
            return ESP_FAIL;
    }
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0U);
}

/* Один станция для ?url=...: лёгкий ответ «Автоскана LUFS» (опрос trim
 * одной станции вместо сотен килобайт всего плейлиста). */
static esp_err_t radio_favorites_send_one(httpd_req_t *req,
                                          const omnia_radio_favorite_t *item)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"items\":[") != ESP_OK ||
        radio_favorites_send_item(req, item, false) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0U);
}

static esp_err_t radio_favorites_send_m3u(httpd_req_t *req,
                                          const omnia_radio_favorites_t *favorites)
{
    httpd_resp_set_type(req, "audio/x-mpegurl; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=omnia-radio-favorites.m3u");
    if (httpd_resp_sendstr_chunk(req, "#EXTM3U\n") != ESP_OK) return ESP_FAIL;
    for (size_t i = 0U; i < favorites->count; ++i) {
        const omnia_radio_favorite_t *item = &favorites->items[i];
        if (httpd_resp_sendstr_chunk(req, "#EXTINF:-1,") != ESP_OK ||
            httpd_resp_sendstr_chunk(req, item->name) != ESP_OK ||
            httpd_resp_sendstr_chunk(req, "\n") != ESP_OK ||
            httpd_resp_sendstr_chunk(req, item->url) != ESP_OK ||
            httpd_resp_sendstr_chunk(req, "\n") != ESP_OK) return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0U);
}

/* Экспорт CSV (Этап 2.1, ё-радио / Youradio_Omnia_ESP32S3): строки
 * «Название;URL», UTF-8, без BOM; поле в кавычках, если содержит ; " CR LF,
 * внутренняя кавычка удваивается (RFC 4180). Потоковый вывод чанками. */
static bool radio_favorites_csv_needs_quote(const char *s)
{
    for (; s && *s; ++s)
        if (*s == ';' || *s == '"' || *s == '\r' || *s == '\n') return true;
    return false;
}

static int radio_favorites_csv_line(char *out, size_t cap,
                                    const char *name, const char *url)
{
    if (!out || cap < 4U) return -1;
    size_t pos = 0U;
    const char *fields[2] = { name ? name : "", url ? url : "" };
    for (unsigned f = 0U; f < 2U; ++f) {
        if (f) {
            if (pos + 1U >= cap) return -1;
            out[pos++] = ';';
        }
        const bool quote = radio_favorites_csv_needs_quote(fields[f]);
        if (quote) {
            if (pos + 1U >= cap) return -1;
            out[pos++] = '"';
        }
        for (const char *p = fields[f]; *p; ++p) {
            if (quote && *p == '"') {
                if (pos + 2U >= cap) return -1;
                out[pos++] = '"';
                out[pos++] = '"';
            } else {
                if (pos + 1U >= cap) return -1;
                out[pos++] = *p;
            }
        }
        if (quote) {
            if (pos + 1U >= cap) return -1;
            out[pos++] = '"';
        }
    }
    if (pos + 2U >= cap) return -1;
    out[pos++] = '\r';
    out[pos++] = '\n';
    out[pos] = '\0';
    return (int)pos;
}

static esp_err_t radio_favorites_send_csv(httpd_req_t *req,
                                          const omnia_radio_favorites_t *favorites)
{
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Disposition",
                       "attachment; filename=omnia-radio-favorites.csv");
    for (size_t i = 0U; i < favorites->count; ++i) {
        const omnia_radio_favorite_t *item = &favorites->items[i];
        const int n = radio_favorites_csv_line(s_radio_favorites_csv_line,
                                               sizeof(s_radio_favorites_csv_line),
                                               item->name, item->url);
        if (n < 0 || httpd_resp_send_chunk(req, s_radio_favorites_csv_line,
                                           n) != ESP_OK)
            return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0U);
}

static esp_err_t h_radio_favorites_get(httpd_req_t *req)
{
    /* Чтение без мьютекса store: структурные правки списка делает та же
     * httpd-задача (сериализация задачей), а декодер в set_trim меняет
     * только trim-байт — итерация по массиву безопасна. Держать лок во
     * время chunked-отдачи нельзя: медленный клиент заблокировал бы
     * декодер на секунды. */
    const omnia_radio_favorites_t *favorites = omnia_radio_favorites_store_get();
    if (!favorites) return send_json(req, 503, "{\"ok\":false,\"error\":\"STORAGE_UNAVAILABLE\"}");

    s_favorites_query[0] = '\0';
    s_favorites_url_filter[0] = '\0';
    char format[12] = {0};
    if (httpd_req_get_url_query_str(req, s_favorites_query,
                                    sizeof(s_favorites_query)) == ESP_OK) {
        (void)httpd_query_key_value(s_favorites_query, "format", format,
                                    sizeof(format));
        (void)httpd_query_key_value(s_favorites_query, "url",
                                    s_favorites_url_filter,
                                    sizeof(s_favorites_url_filter));
    }
    if (s_favorites_url_filter[0]) {
        /* Опрос одной станции (автоскан LUFS): пустые items = ещё не
         * откалибрована / станции нет в плейлисте. */
        for (size_t i = 0U; i < favorites->count; ++i) {
            if (strcmp(favorites->items[i].url, s_favorites_url_filter) == 0)
                return radio_favorites_send_one(req, &favorites->items[i]);
        }
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        if (httpd_resp_sendstr_chunk(req, "{\"ok\":true,\"items\":[]}") != ESP_OK)
            return ESP_FAIL;
        return httpd_resp_send_chunk(req, NULL, 0U);
    }
    if (strcmp(format, "m3u") == 0) return radio_favorites_send_m3u(req, favorites);
    if (strcmp(format, "csv") == 0) return radio_favorites_send_csv(req, favorites);
    if (strcmp(format, "json") == 0)
        httpd_resp_set_hdr(req, "Content-Disposition",
                           "attachment; filename=omnia-radio-favorites.json");
    return radio_favorites_send_json(req, favorites);
}

static esp_err_t radio_favorites_send_count(httpd_req_t *req, size_t count)
{
    char response[72];
    const int len = snprintf(response, sizeof(response),
                             "{\"ok\":true,\"count\":%u}", (unsigned)count);
    return len > 0 && (size_t)len < sizeof(response)
        ? send_json(req, 200, response)
        : send_json(req, 500, "{\"ok\":false,\"error\":\"RESPONSE_ERROR\"}");
}

static esp_err_t h_radio_favorites_post(httpd_req_t *req)
{
    if (!check_csrf(req)) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    const omnia_radio_favorites_t *current = omnia_radio_favorites_store_get();
    if (!current) return send_json(req, 503, "{\"ok\":false,\"error\":\"STORAGE_UNAVAILABLE\"}");

    char *body = s_radio_favorites_post_body;
    const int n = read_body(req, body, OMNIA_RADIO_FAVORITES_JSON_MAX + 1U);
    if (n < 0) {
        if (req->content_len > OMNIA_RADIO_FAVORITES_JSON_MAX)
            return send_json(req, 413, "{\"ok\":false,\"error\":\"IMPORT_TOO_LARGE\"}");
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }

    /* Разбор и правка — по единственной RAM-копии списка (store) под его
     * рекурсивным мьютексом: дублирующей рабочей копии s_radio_favorites_work
     * больше нет. current указывает на статическую s_favorites — валиден и
     * после unlock. При сбое разбора (replace мог частично переписать
     * список) store_reload() откатывает активный слот Flash. */
    omnia_radio_favorite_request_t request = {0};
    omnia_radio_favorites_t *favorites = (omnia_radio_favorites_t *)current;
    omnia_radio_favorites_store_lock();
    bool compact_on_flush = false;   /* clear/replace: полная компакция ниже */
    if (!omnia_radio_favorites_parse_request(body, (size_t)n, &request, favorites)) {
        (void)omnia_radio_favorites_store_reload();
        omnia_radio_favorites_store_unlock();
        return send_json(req, 400, "{\"ok\":false,\"error\":\"INVALID_FAVORITES_JSON\"}");
    }

    const bool favorites_add = strcmp(request.action, "add") == 0;
    const bool favorites_duplicate =
        favorites_add && omnia_radio_favorites_find_url(favorites, request.url) >= 0;
    /* Дубль — это уже существующая запись, а не новое добавление временной
     * ссылки. store_add также проверяет duplicate до URL-ограничения. */
    if (favorites_add && !favorites_duplicate &&
        radio_save_blocked_temporary(request.url)) {
        omnia_radio_favorites_store_unlock();
        return send_temporary_stream_save_error(req);
    }

    if (favorites_add) {
        /* Единая серверная защита от дублей (п.5): store_add сравнивает
         * URL по нормализованному ключу — http/https и завершающий '/'
         * не плодят дублей. Дубль -> 200 {duplicate:true} без mark_dirty
         * («Станция уже есть в плейлисте»); полон/битая запись -> 409. */
        bool duplicate = false;
        const esp_err_t add_err =
            omnia_radio_favorites_store_add(request.name, request.url,
                                            &duplicate);
        if (add_err == ESP_OK && duplicate) {
            char response[96];
            snprintf(response, sizeof(response),
                     "{\"ok\":true,\"duplicate\":true,\"count\":%u}",
                     (unsigned)favorites->count);
            omnia_radio_favorites_store_unlock();
            return send_json(req, 200, response);
        }
        if (add_err == ESP_ERR_INVALID_ARG &&
            omnia_radio_favorites_url_is_temporary_stream(request.url)) {
            /* store_add — второй, независимый уровень защиты; его отказ
             * тоже должен попадать в контракт HTTP 400, а не в FAVORITES_FULL. */
            omnia_radio_favorites_store_unlock();
            return send_temporary_stream_save_error(req);
        }
        if (add_err != ESP_OK) {
            omnia_radio_favorites_store_unlock();
            return send_json(req, 409, "{\"ok\":false,\"error\":\"FAVORITES_FULL\"}");
        }
        /* Добавлено: store_add уже дописал ADD-запись в radio-delta.log —
         * общий путь ниже только отвечает, компакция не нужна. */
    } else if (strcmp(request.action, "star") == 0) {
        /* Одиночная правка = UPDATE-запись журнала, основной слот цел. */
        const esp_err_t star_err = omnia_radio_favorites_store_set_star(
            request.url, request.starred);
        if (star_err != ESP_OK) {
            omnia_radio_favorites_store_unlock();
            return send_json(req, star_err == ESP_ERR_NOT_FOUND ? 404 : 500,
                             star_err == ESP_ERR_NOT_FOUND
                                 ? "{\"ok\":false,\"error\":\"FAVORITE_NOT_FOUND\"}"
                                 : "{\"ok\":false,\"error\":\"FAVORITES_STORAGE_ERROR\"}");
        }
    } else if (strcmp(request.action, "remove") == 0) {
        const esp_err_t remove_err =
            omnia_radio_favorites_store_remove(request.url);
        if (remove_err != ESP_OK) {
            omnia_radio_favorites_store_unlock();
            return send_json(req, remove_err == ESP_ERR_NOT_FOUND ? 404 : 500,
                             remove_err == ESP_ERR_NOT_FOUND
                                 ? "{\"ok\":false,\"error\":\"FAVORITE_NOT_FOUND\"}"
                                 : "{\"ok\":false,\"error\":\"FAVORITES_STORAGE_ERROR\"}");
        }
    } else if (strcmp(request.action, "rename") == 0) {
        const esp_err_t rename_err =
            omnia_radio_favorites_store_rename(request.url, request.name);
        if (rename_err != ESP_OK) {
            omnia_radio_favorites_store_unlock();
            return send_json(req, rename_err == ESP_ERR_NOT_FOUND ? 404 : 500,
                             rename_err == ESP_ERR_NOT_FOUND
                                 ? "{\"ok\":false,\"error\":\"FAVORITE_NOT_FOUND\"}"
                                 : "{\"ok\":false,\"error\":\"FAVORITES_STORAGE_ERROR\"}");
        }
    } else if (strcmp(request.action, "move") == 0) {
        /* Drag-and-drop: сдвиг внутри единственной RAM-копии, а на Flash —
         * только индекс порядка (~2 КиБ), без перезаписи плейлиста. Дебаунс
         * 5000 мс store взводит сам, mark_dirty() здесь не нужен. */
        omnia_radio_favorites_store_unlock();
        if (omnia_radio_favorites_store_move(request.url, request.before) != ESP_OK)
            return send_json(req, 404, "{\"ok\":false,\"error\":\"FAVORITE_NOT_FOUND\"}");
        return radio_favorites_send_count(req, current->count);
    } else if (strcmp(request.action, "lufs") == 0) {
        /* LUFS-trim: пишется компактным sidecar-файлом (≤9 КиБ), полный
         * перезапись плейлиста не нужен — и эфир не подвисает. */
        omnia_radio_favorites_store_unlock();
        const esp_err_t trim_err = omnia_radio_favorites_store_set_trim(
            request.url, (int8_t)request.trim_half_db);
        if (trim_err == ESP_ERR_NOT_FOUND)
            return send_json(req, 404, "{\"ok\":false,\"error\":\"FAVORITE_NOT_FOUND\"}");
        if (trim_err != ESP_OK) {
            ESP_LOGE(TAG, "cannot persist LUFS trim: %s", esp_err_to_name(trim_err));
            return send_json(req, 500, "{\"ok\":false,\"error\":\"FAVORITES_STORAGE_ERROR\"}");
        }
        omnia_radio_lufs_refresh(); /* новый trim — сразу на тракт */
        return radio_favorites_send_count(req, current->count);
    } else if (strcmp(request.action, "lufs_reset_all") == 0) {
        /* П.5: сброс всех замеров — маркер 127 всем записям, sidecar
         * radio-lufs-N.bin уходит в фон fav_flash; общий путь ниже НЕ
         * нужен (основной слот не меняется), поэтому отвечаем сразу. */
        size_t reset = 0;
        if (omnia_radio_favorites_store_lufs_reset_all(&reset) != ESP_OK) {
            omnia_radio_favorites_store_unlock();
            return send_json(req, 500,
                             "{\"ok\":false,\"error\":\"FAVORITES_STORAGE_ERROR\"}");
        }
        char response[96];
        snprintf(response, sizeof(response),
                 "{\"ok\":true,\"reset\":%u,\"count\":%u}",
                 (unsigned)reset, (unsigned)favorites->count);
        omnia_radio_favorites_store_unlock();
        return send_json(req, 200, response);
    } else if (strcmp(request.action, "clear") == 0) {
        /* Полная очистка — триггер компакции: mark_dirty ниже запишет
         * пустой основной слот и сбросит журнал. */
        memset(favorites, 0, sizeof(*favorites));
        compact_on_flush = true;
    } else if (strcmp(request.action, "replace") != 0) {
        omnia_radio_favorites_store_unlock();
        return send_json(req, 400, "{\"ok\":false,\"error\":\"INVALID_FAVORITES_ACTION\"}");
    } else {
        /* replace (items уже разобраны в RAM при parse_request) —
         * массовая замена = компакция, как импорт. */
        compact_on_flush = true;
    }
    /* Правка успешна — отдаём лок ДО flash-записи: список в RAM уже
     * консистентен, а запись сотен КиБ не должна блокировать декодер.
     * Одиночные add/star/remove/rename уже в radio-delta.log (store-операции
     * выше) — mark_dirty нужен только очистке/replace. */
    omnia_radio_favorites_store_unlock();

    if (compact_on_flush) omnia_radio_favorites_store_mark_dirty();
    return radio_favorites_send_count(req, current->count);
}

static esp_err_t h_radio_favorites_import(httpd_req_t *req)
{
    if (!check_csrf(req)) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    const omnia_radio_favorites_t *current = omnia_radio_favorites_store_get();
    if (!current)
        return send_json(req, 503, "{\"ok\":false,\"error\":\"STORAGE_UNAVAILABLE\"}");

    /* Режим импорта (Б6): ?mode=append — новые станции дописываются к
     * текущему плейлисту (дедупликация по URL, имя/★ сохранённых не
     * меняются); ?mode=replace либо без параметра (обратная совместимость)
     * — текущий список заменяется целиком. */
    bool append = false;
    char query[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char mode[12] = {0};
        if (httpd_query_key_value(query, "mode", mode, sizeof(mode)) == ESP_OK)
            append = strcmp(mode, "append") == 0;
    }

    char *body = s_radio_favorites_post_body;
    const int n = read_body(req, body, OMNIA_RADIO_FAVORITES_JSON_MAX + 1U);
    if (n < 0) {
        if (req->content_len > OMNIA_RADIO_FAVORITES_JSON_MAX)
            return send_json(req, 413, "{\"ok\":false,\"error\":\"IMPORT_TOO_LARGE\"}");
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }

    /* Пакетный импорт: весь плейлист (.m3u/.m3u8/.json на сотни станций)
     * разбирается на устройстве одним запросом и сохраняется ОДНОЙ записью
     * на Flash. Разбор идёт прямо по единственной RAM-копии под мьютексом
     * store: merge-режиму рабочая копия не нужна (новые станции дописываются
     * в конец), replace сбрасывает список — при сбое разбора store_reload()
     * откатывает активный слот Flash. */
    bool too_many = false;
    omnia_radio_favorites_t *favorites = (omnia_radio_favorites_t *)current;
    omnia_radio_favorites_store_lock();
    const size_t before = favorites->count;
    const bool parsed = append
        ? omnia_radio_favorites_parse_playlist_merge(
              body, (size_t)n, favorites, &too_many)
        : omnia_radio_favorites_parse_playlist(body, (size_t)n, favorites,
                                               &too_many);
    const size_t count = favorites->count;
    const bool unchanged = append && count == before;
    if (!parsed) (void)omnia_radio_favorites_store_reload();
    omnia_radio_favorites_store_unlock();
    if (!parsed) {
        return too_many
            ? send_json(req, 409, "{\"ok\":false,\"error\":\"FAVORITES_FULL\"}")
            : send_json(req, 400, "{\"ok\":false,\"error\":\"INVALID_FAVORITES_JSON\"}");
    }

    if (unchanged) {
        /* Нечего сохранять (импорт только дубликатов): отвечаем без записи. */
        char response[72];
        const int response_len = snprintf(response, sizeof(response),
                                          "{\"ok\":true,\"count\":%u,\"added\":%u}",
                                          (unsigned)count, 0U);
        return response_len > 0 && (size_t)response_len < sizeof(response)
            ? send_json(req, 200, response)
            : send_json(req, 500, "{\"ok\":false,\"error\":\"RESPONSE_ERROR\"}");
    }
    /* Массовый импорт — триггер полной компакции (дебаунс 5000 мс):
     * сотни станций пишутся одной фоновой записью основного слота после
     * ответа, журнал radio-delta.log при этом сбрасывается; Flash не
     * блокирует ни запрос, ни декодер (принудительный сброс dirty — перед
     * выключением/перезагрузкой). */
    omnia_radio_favorites_store_mark_dirty();
    char response[72];
    const int response_len = snprintf(response, sizeof(response),
                                      "{\"ok\":true,\"count\":%u,\"added\":%u}",
                                      (unsigned)count,
                                      (unsigned)(append ? count - before : count));
    return response_len > 0 && (size_t)response_len < sizeof(response)
        ? send_json(req, 200, response)
        : send_json(req, 500, "{\"ok\":false,\"error\":\"RESPONSE_ERROR\"}");
}

static esp_err_t h_radio_post(httpd_req_t *req)
{
    if (!check_csrf(req)) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    char *body = s_radio_post_body;
    const int n = read_body(req, body, sizeof(s_radio_post_body));
    if (n < 0 || !omnia_web_json_valid(body, (size_t)n)) return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    char action[16] = {0};
    (void)omnia_web_json_string(body, (size_t)n, "action", action, sizeof(action));
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (strcmp(action, "play") == 0) {
        char url[OMNIA_RADIO_URL_CAP], station[OMNIA_RADIO_STATION_CAP];
        bool save = false;
        if (!omnia_web_json_string(body, (size_t)n, "url", url, sizeof(url)))
            return send_err(req, OMNIA_WEB_ERR_SYNTAX);
        if (!omnia_web_json_string(body, (size_t)n, "station", station, sizeof(station)))
            snprintf(station, sizeof(station), "Internet Radio");
        (void)omnia_web_json_bool(body, (size_t)n, "save", &save);
        if (save && radio_save_blocked_temporary(url))
            return send_temporary_stream_save_error(req);
        if (save && omnia_radio_save_custom(url, station) != ESP_OK)
            return send_err(req, OMNIA_WEB_ERR_AT32);
        err = omnia_radio_play(url, station);
    } else if (strcmp(action, "pause") == 0) {
        err = omnia_radio_set_paused(true);
    } else if (strcmp(action, "resume") == 0) {
        err = omnia_radio_set_paused(false);
    } else if (strcmp(action, "stop") == 0) {
        bool soft = false;
        (void)omnia_web_json_bool(body, (size_t)n, "soft", &soft);
        if (soft) {
            omnia_radio_soft_stop(60U);
        } else {
            omnia_radio_stop();
        }
        err = ESP_OK;
    }
    if (err != ESP_OK) return send_err(req, err == ESP_ERR_INVALID_ARG ? OMNIA_WEB_ERR_RANGE
                                                                       : OMNIA_WEB_ERR_AT32);
    return send_json(req, 202, "{\"ok\":true}");
}

static esp_err_t h_wifi_forget(httpd_req_t *req)
{
    if (!check_csrf(req)) {
        return send_err(req, OMNIA_WEB_ERR_SYNTAX);
    }
    /* Перед «выключением» домашнего доступа (перенастройка устройства):
     * принудительный сброс dirty — неотложенный список не должен ждать
     * 5-секундного дебаунса. */
    omnia_radio_favorites_store_flush_if_dirty();
    omnia_wifi_forget();
    return send_json(req, 200, "{\"ok\":true}");
}

/* ==========================================================================
 *  Регистрация
 * ========================================================================== */

esp_err_t omnia_web_start(void)
{
    if (s_server) {
        return ESP_OK;
    }
    const esp_err_t favorites_err = omnia_radio_favorites_store_init();
    if (favorites_err != ESP_OK)
        ESP_LOGW(TAG, "radio favorites storage unavailable: %s",
                 esp_err_to_name(favorites_err));
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port      = 80;
    config.lru_purge_enable = true;   /* один телефон + ноутбук: старые сокеты чистим */
    config.stack_size       = 8192;   /* JSON + TLS-free, но с запасом на snprintf */
    config.global_user_ctx  = NULL;   /* handlers use no process-wide heap/static context */
    /* Browser tab + phone + keep-alive/scan requests must not evict one another. */
    /* ESP-IDF HTTPD needs max_open_sockets + 3 lwIP sockets internally.
     * sdkconfig.defaults keeps LWIP_MAX_SOCKETS = 16. Бюджет: 3 (httpd) + 8 (клиенты)
     * + 1 (радио/NAS) + 1 (mDNS, на время ответа) + 1 (будущий SSDP) = 14, оставляя
     * 2 сокета запаса на TLS-редиректы и ответы mDNS. */
    config.max_open_sockets  = 8;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.uri_match_fn     = httpd_uri_match_wildcard;
    /* КРИТИЧНО: HTTPD_DEFAULT_CONFIG() даёт только 8 URI slots; список маршрутов
     * теперь включает radio status, избранное и WebSocket. Лишние молча не регистрировались:
     * httpd_register_uri_handler() возвращал ESP_ERR_HTTPD_HANDLERS_FULL, и
     * кнопки MUTE / Fs / тон / источник / MCLK отдавали 404 — обработчики
     * просто отсутствовали. Ставим с запасом под будущие эндпоинты.
     * Запас сохранён под будущие маршруты. */
    config.max_uri_handlers  = 48;   /* +3 к /api/dlna и 7 маршрутов под /dlna/ (раздел 5.4a) */

    /* Воркер запуска тона: один раз на всё время работы, очередь глубиной 1. */
    if (tone_queue == NULL) {
        tone_queue = xQueueCreate(1, sizeof(tone_start_arg_t));
        if (!tone_queue) {
            ESP_LOGE(TAG, "нет памяти под очередь тона");
            return ESP_ERR_NO_MEM;
        }
    }
    static bool tone_worker_started = false;
    if (!tone_worker_started) {
        static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t s_tone_stack[4096];
        static StaticTask_t s_tone_tcb;
        if (!xTaskCreateStatic(tone_start_task, "omnia_tone_start",
                               sizeof(s_tone_stack) / sizeof(StackType_t),
                               NULL, 4, s_tone_stack, &s_tone_tcb)) {
            ESP_LOGE(TAG, "не удалось создать воркер тона");
            return ESP_ERR_NO_MEM;
        }
        tone_worker_started = true;
    }

    const esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t routes[] = {
        { .uri = "/",             .method = HTTP_GET,  .handler = h_index,      .user_ctx = NULL },
        { .uri = "/api/state",    .method = HTTP_GET,  .handler = h_state,      .user_ctx = NULL },
        { .uri = "/api/info",     .method = HTTP_GET,  .handler = h_info,       .user_ctx = NULL },
        { .uri = "/api/backlight", .method = HTTP_POST, .handler = h_backlight, .user_ctx = NULL },
        { .uri = "/api/wifi",     .method = HTTP_GET,  .handler = h_wifi_get,   .user_ctx = NULL },
        { .uri = "/api/wifi",     .method = HTTP_POST, .handler = h_wifi_set,   .user_ctx = NULL },
        { .uri = "/api/wifi/forget", .method = HTTP_POST, .handler = h_wifi_forget, .user_ctx = NULL },
        { .uri = "/api/wifi/scan", .method = HTTP_GET,  .handler = h_wifi_scan,   .user_ctx = NULL },
        { .uri = "/api/volume",   .method = HTTP_POST, .handler = h_volume,     .user_ctx = NULL },
        { .uri = "/api/mute",     .method = HTTP_POST, .handler = h_mute,       .user_ctx = NULL },
        { .uri = "/api/fs",       .method = HTTP_POST, .handler = h_fs,         .user_ctx = NULL },
        { .uri = "/api/source",   .method = HTTP_POST, .handler = h_source,     .user_ctx = NULL },
        { .uri = "/api/autoplay", .method = HTTP_GET,  .handler = h_autoplay,   .user_ctx = NULL },
        { .uri = "/api/autoplay", .method = HTTP_POST, .handler = h_autoplay,   .user_ctx = NULL },
        { .uri = "/api/dlna",     .method = HTTP_GET,  .handler = h_dlna,       .user_ctx = NULL },
        { .uri = "/api/dlna",     .method = HTTP_POST, .handler = h_dlna,       .user_ctx = NULL },
        { .uri = "/api/dlna/source", .method = HTTP_POST, .handler = h_dlna_source, .user_ctx = NULL },
        { .uri = "/api/diag/uart", .method = HTTP_GET, .handler = h_diag_uart,  .user_ctx = NULL },
        { .uri = "/api/diag/uart", .method = HTTP_POST,.handler = h_diag_uart,  .user_ctx = NULL },
        { .uri = "/api/radio/buffer", .method = HTTP_GET,  .handler = h_radio_buffer, .user_ctx = NULL },
        { .uri = "/api/radio/buffer", .method = HTTP_POST, .handler = h_radio_buffer, .user_ctx = NULL },
        { .uri = "/api/radio/lufs",  .method = HTTP_GET,  .handler = h_radio_lufs,  .user_ctx = NULL },
        { .uri = "/api/radio/lufs",  .method = HTTP_POST, .handler = h_radio_lufs,  .user_ctx = NULL },
        { .uri = "/api/tone",     .method = HTTP_POST, .handler = h_tone,       .user_ctx = NULL },
        { .uri = "/api/radio",    .method = HTTP_GET,  .handler = h_radio_get, .user_ctx = NULL },
        { .uri = "/api/radio",    .method = HTTP_POST, .handler = h_radio_post,.user_ctx = NULL },
        { .uri = "/api/radio/favorites", .method = HTTP_GET,
          .handler = h_radio_favorites_get, .user_ctx = NULL },
        { .uri = "/api/radio/favorites", .method = HTTP_POST,
          .handler = h_radio_favorites_post, .user_ctx = NULL },
        { .uri = "/api/radio/favorites/import", .method = HTTP_POST,
          .handler = h_radio_favorites_import, .user_ctx = NULL },
        { .uri = "/api/mclk",     .method = HTTP_POST, .handler = h_mclk,       .user_ctx = NULL },
#ifdef CONFIG_HTTPD_WS_SUPPORT
        /* WebSocket состояния: handshake делает httpd, Origin проверяет
         * omnia_ws_handler(). HTTP-фолбэк /api/state остаётся как был. */
        { .uri = OMNIA_WS_URI,    .method = HTTP_GET,  .handler = omnia_ws_handler,
          .user_ctx = NULL, .is_websocket = true, .handle_ws_control_frames = false,
          .supported_subprotocol = NULL },
#endif
    };
    const size_t route_count = sizeof(routes) / sizeof(routes[0]);
    size_t registered = 0;
    for (size_t i = 0; i < route_count; ++i) {
        const esp_err_t r = httpd_register_uri_handler(s_server, &routes[i]);
        if (r != ESP_OK) {
            /* Раньше здесь была только строка в логе — и 404 на кнопках выглядели
             * загадкой. Теперь это ошибка запуска: сервер без маршрутов не нужен. */
            ESP_LOGE(TAG, "маршрут %s не зарегистрирован: %s",
                     routes[i].uri, esp_err_to_name(r));
        } else {
            ++registered;
        }
    }
    if (route_count > (size_t)config.max_uri_handlers || registered != route_count) {
        ESP_LOGE(TAG, "Web-UI: зарегистрировано %u из %u маршрутов (лимит %u)",
                 (unsigned)registered, (unsigned)route_count,
                 (unsigned)config.max_uri_handlers);
        httpd_stop(s_server);
        s_server = NULL;
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Web-UI: маршрутов %u, лимит %u", (unsigned)registered,
             (unsigned)config.max_uri_handlers);

    /* DLNA DMR: маршруты под /dlna/ и NVS-флаги. Задача SSDP стартует только при
     * dlna_en = 1 (раздел 5.4a.3). Ошибка DLNA не останавливает Web-UI. */
    const esp_err_t dlna_http_err = omnia_dlna_http_register(s_server);
    if (dlna_http_err != ESP_OK) {
        ESP_LOGW(TAG, "DLNA: маршруты /dlna/* не зарегистрированы: %s",
                 esp_err_to_name(dlna_http_err));
    }
    const esp_err_t dlna_err = omnia_dlna_init();
    if (dlna_err != ESP_OK) {
        ESP_LOGW(TAG, "DLNA: инициализация не удалась: %s", esp_err_to_name(dlna_err));
    }

    /* WS-задачам нужен сервер: привязываем сразу после httpd_start(). */
    omnia_ws_bind(s_server);

    /* mDNS: http://omnia.local/ — удобнее, чем запоминать 192.168.x.x.
     * Неудача не критична: по IP всё работает, поэтому только предупреждение. */
    const esp_err_t mderr = omnia_mdns_start(OMNIA_WIFI_MDNS_HOST);
    if (mderr != ESP_OK) {
        ESP_LOGW(TAG, "mDNS не запустился: %s (работаем по IP)", esp_err_to_name(mderr));
    }

    omnia_wifi_status_t wifi;
    omnia_wifi_get_status(&wifi);
    char ip[24];
    omnia_wifi_get_ip(ip, sizeof(ip));
    ESP_LOGI(TAG, "Web-UI: http://%s/ и http://%s.local/ (Wi-Fi: %s)",
             ip[0] ? ip : "192.168.4.1", OMNIA_WIFI_MDNS_HOST, wifi.ap_ssid);
    return ESP_OK;
}

void omnia_web_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
