/**
 * @file    omnia_dlna.c
 * @brief   DLNA MediaRenderer «OMNIA V-CORE» (см. omnia_dlna.h).
 *
 *          Состав:
 *           - SSDP (UDP 239.255.255.250:1900): ответы на M-SEARCH по
 *              upnp:rootdevice / MediaRenderer:1 / AVTransport:1 /
 *              RenderingControl:1 / ConnectionManager:1 / uuid:<UDN>
 *              и периодический NOTIFY ssdp:alive;
 *           - GET /dlna/description.xml — устройство с friendlyName
 *              «OMNIA V-CORE» (<OMNIA_DLNA_FRIENDLY_NAME>);
 *           - GET SCPD-файлов сервисов (/dlna/AVTransport.xml и др.);
 *           - POST /dlna/AVTransport — SetAVTransportURI,
 *              SetNextAVTransportURI (бесшовный следующий трек: монитор
 *              SSDP-задачи при естественном конце текущего запускает
 *              следующий через тот же omnia_radio_play), Play, Pause,
 *              Stop, GetTransportInfo, GetPositionInfo, GetMediaInfo,
 *              GetTransportSettings, GetCurrentTransportActions,
 *              GetDeviceCapabilities;
 *           - POST /dlna/RenderingControl — GetVolume/SetVolume
 *              (0..100% <-> -60..0 дБ, omnia_lufs_replaygain_db учтён),
 *              GetMute/SetMute (синхронны с главным MUTE тракта);
 *           - POST /dlna/ConnectionManager — GetProtocolInfo и др.
 *
 *          CSRF-заголовок X-OMNIA здесь НЕ требуется: DLNA-контроллеры —
 *          не браузерный UI, а SOAP-клиенты локальной сети. Маршруты
 *          живут на том же httpd (порт 80), что и веб-UI.
 *
 *          Все буферы > 256 Б — EXT_RAM_BSS_ATTR (контракт памяти).
 */

#include "omnia_dlna.h"

#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <unistd.h>   /* close() */

#include "omnia_dlna_parse.h"
#include "omnia_esp32.h"
#include "omnia_lufs.h"
#include "omnia_radio.h"
#include "omnia_web.h"
#include "omnia_ws.h"

static const char *TAG = "omnia_dlna";

#define DLNA_AT32_TIMEOUT_MS   800U
#define DLNA_BODY_CAP          8192U
#define DLNA_XML_CAP           6144U
#define DLNA_RESP_CAP          8192U
#define DLNA_URI_CAP           1024U   /* как OMNIA_RADIO_URL_CAP */
#define DLNA_META_CAP          2048U
#define DLNA_NAME_CAP          192U
#define DLNA_TASK_STACK        6144U
#define DLNA_TASK_PRIO         3U
#define DLNA_NOTIFY_PERIOD_S   600U
#define DLNA_MAX_AGE_S         1800U

/* --- Рабочие буферы (строго PSRAM) ------------------------------------------ */

static EXT_RAM_BSS_ATTR char s_dlna_body[DLNA_BODY_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_xml[DLNA_XML_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_resp[DLNA_RESP_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_current_uri[DLNA_URI_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_current_meta[DLNA_META_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_next_uri[DLNA_URI_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_next_meta[DLNA_META_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_title[DLNA_NAME_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_artist[DLNA_NAME_CAP];
static EXT_RAM_BSS_ATTR omnia_radio_status_t s_dlna_radio_status;
static EXT_RAM_BSS_ATTR uint8_t s_ssdp_rx[2048];
static EXT_RAM_BSS_ATTR char s_ssdp_tx[2048];

/* --- Состояние (защищено s_lock; s_active читается без замка) ----------------- */

typedef enum {
    DLNA_STOPPED = 0,
    DLNA_PLAYING,
    DLNA_PAUSED,
} dlna_transport_state_t;

static dlna_transport_state_t s_state = DLNA_STOPPED;
static volatile bool s_active;             /* DLNA владеет текущим эфиром */
static volatile bool s_dlna_track_eof_pending; /* естественный EOF от omnia_radio */
static volatile bool s_dlna_stopping;     /* явный SOAP Stop: не запускать next_uri */
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_ssdp_task;
static char s_udn[48];                     /* "uuid:xxxxxxxx-...." (< 256 Б) */
static char s_serial[16];                  /* MAC hex */

/* Мультиплексор состояния SSDP multicast (привязка к активным интерфейсам). */
static portMUX_TYPE s_ssdp_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_ssdp_sock = -1;
static uint32_t s_ssdp_sta_joined_ip = 0U; /* network byte order */
static uint32_t s_ssdp_ap_joined_ip = 0U;  /* network byte order */
static volatile bool s_ssdp_sta_resync;
static volatile bool s_ssdp_sta_lost;

static const char *transport_state_name(dlna_transport_state_t state)
{
    switch (state) {
    case DLNA_PLAYING: return "PLAYING";
    case DLNA_PAUSED:  return "PAUSED_PLAYBACK";
    default:           return "STOPPED";
    }
}

/* --- Адрес устройства для LOCATION/URLBase ------------------------------------- */

/* IP интерфейса в сетевом порядке + строковое представление.
 * Проверяем esp_netif_is_netif_up(): у выключенного WIFI_AP_DEF в кэше может
 * оставаться 192.168.4.1, но интерфейс DOWN и multicast на нём падает. */
static bool netif_ipv4(const char *ifkey, uint32_t *addr_be,
                       char *str, size_t str_cap)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey(ifkey);
    if (!netif || !esp_netif_is_netif_up(netif)) return false;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0U) {
        return false;
    }
    if (addr_be) *addr_be = info.ip.addr;
    if (str && str_cap > 0U) {
        uint8_t ip[4];
        memcpy(ip, &info.ip.addr, 4U);      /* уже сетевой порядок байт */
        (void)snprintf(str, str_cap, "%u.%u.%u.%u",
                       (unsigned)ip[0], (unsigned)ip[1],
                       (unsigned)ip[2], (unsigned)ip[3]);
    }
    return true;
}

/* Предпочтение STA (домашняя сеть), иначе AP — как в omnia_mdns. */
static bool dlna_current_ip(char *str, size_t cap)
{
    if (str && cap > 0U) str[0] = '\0';
    if (netif_ipv4("WIFI_STA_DEF", NULL, str, cap)) return true;
    return netif_ipv4("WIFI_AP_DEF", NULL, str, cap);
}

/* --- SOAP-обёртки ------------------------------------------------------------------ */

static size_t soap_begin(const char *service_type, const char *action)
{
    size_t len = 0U;
    s_dlna_resp[0] = '\0';
    char head[512];
    (void)snprintf(head, sizeof(head),
                   "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                   "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                   "<s:Body>"
                   "<u:%sResponse xmlns:u=\"%s\">",
                   action, service_type);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), &len, head);
    return len;
}

static void soap_param(size_t *len, const char *tag, const char *value)
{
    char tmp[96];
    (void)snprintf(tmp, sizeof(tmp), "<%s>", tag);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), len, tmp);
    omnia_dlna_append_escaped(s_dlna_resp, sizeof(s_dlna_resp), len,
                              value ? value : "");
    (void)snprintf(tmp, sizeof(tmp), "</%s>", tag);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), len, tmp);
}

static void soap_param_uint(size_t *len, const char *tag, unsigned long value)
{
    char num[24];
    char tmp[96];
    (void)snprintf(num, sizeof(num), "%lu", value);
    (void)snprintf(tmp, sizeof(tmp), "<%s>", tag);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), len, tmp);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), len, num);
    (void)snprintf(tmp, sizeof(tmp), "</%s>", tag);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), len, tmp);
}

static esp_err_t soap_finish(httpd_req_t *req, const char *action)
{
    size_t len = strlen(s_dlna_resp);
    char tail[160];
    (void)snprintf(tail, sizeof(tail),
                   "</u:%sResponse></s:Body></s:Envelope>", action);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), &len, tail);
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_dlna_resp, (ssize_t)len);
}

/* SOAP-fault UPnP: errorCode/errorDescription в detail/u:<action>Response. */
static esp_err_t soap_fault(httpd_req_t *req, const char *service_type,
                            const char *action, unsigned code,
                            const char *description)
{
    size_t len = 0U;
    s_dlna_resp[0] = '\0';
    char head[896];
    (void)snprintf(head, sizeof(head),
                   "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                   "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                   "<s:Body><s:Fault>"
                   "<faultcode>s:Client</faultcode>"
                   "<faultstring>UPnPError</faultstring>"
                   "<detail>"
                   "<u:%sResponse xmlns:u=\"%s\">"
                   "<errorCode>%u</errorCode>"
                   "<errorDescription>%s</errorDescription>"
                   "</u:%sResponse>"
                   "</detail></s:Fault></s:Body></s:Envelope>",
                   action, service_type, code, description, action);
    omnia_dlna_append(s_dlna_resp, sizeof(s_dlna_resp), &len, head);
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_dlna_resp, (ssize_t)len);
}

/* Прочитать тело SOAP в s_dlna_body. false + код HTTP для ответа. */
static bool read_soap_body(httpd_req_t *req, int *http_status)
{
    const size_t total = req->content_len;
    if (total == 0U || total >= DLNA_BODY_CAP - 1U) {
        *http_status = (total == 0U) ? 400 : 413;
        return false;
    }
    size_t got = 0U;
    while (got < total) {
        const int r = httpd_req_recv(req, s_dlna_body + got, total - got);
        if (r <= 0 || (size_t)r > total - got) {
            *http_status = 400;
            return false;
        }
        got += (size_t)r;
    }
    s_dlna_body[got] = '\0';
    return true;
}

/* Действие: сначала заголовок SOAPACTION, затем тело. */
static bool soap_action_of(httpd_req_t *req, char *out, size_t cap)
{
    char header[256];
    if (httpd_req_get_hdr_value_str(req, "SOAPAction", header,
                                    sizeof(header)) == ESP_OK &&
        omnia_dlna_action_from_soapaction(header, out, cap)) {
        return true;
    }
    return omnia_dlna_soap_action(s_dlna_body, out, cap);
}

/* --- Воспроизведение ------------------------------------------------------------- */

/* Имя станции для радио из DIDL: «artist - title» / title / DLNA. */
static void dlna_station_name(char *out, size_t cap)
{
    if (s_dlna_artist[0] && s_dlna_title[0]) {
        (void)snprintf(out, cap, "%s - %s", s_dlna_artist, s_dlna_title);
    } else if (s_dlna_title[0]) {
        (void)snprintf(out, cap, "%s", s_dlna_title);
    } else if (s_dlna_artist[0]) {
        (void)snprintf(out, cap, "%s", s_dlna_artist);
    } else {
        (void)snprintf(out, cap, "DLNA");
    }
}

/* Запуск текущего трека через конвейер радио:
 * - save_last=false: URL DLNA не перезаписывает NVS last_station веб-радио;
 * - finite_track=true: конечный трек без Auto-Heal, с естественным EOF;
 * - при переходе с играющего веб-радио делаем 60-мс fade-out (без щелчка),
 *   а при gapless-переходе между треками DLNA не трогаем MUTE. */
static esp_err_t dlna_start_current(void)
{
    if (!s_active && omnia_radio_is_active()) {
        omnia_radio_soft_stop(60U);
    }
    char station[DLNA_NAME_CAP * 2U + 4U];
    dlna_station_name(station, sizeof(station));
    const omnia_radio_play_opts_t opts = {
        .save_last = false,
        .finite_track = true,
    };
    const esp_err_t err =
        omnia_radio_play_with_opts(s_dlna_current_uri, station, &opts);
    if (err == ESP_OK) {
        s_state = DLNA_PLAYING;
        s_active = true;
        s_dlna_stopping = false;
        s_dlna_track_eof_pending = false;
        omnia_ws_notify();
    }
    return err;
}

/* Поднять next_* в current_* (используется Play без current и монитором). */
static void dlna_promote_next(void)
{
    memcpy(s_dlna_current_uri, s_dlna_next_uri, DLNA_URI_CAP);
    memcpy(s_dlna_current_meta, s_dlna_next_meta, DLNA_META_CAP);
    s_dlna_next_uri[0] = '\0';
    s_dlna_next_meta[0] = '\0';
    (void)omnia_dlna_didl_title_artist(s_dlna_current_meta,
                                       s_dlna_title, sizeof(s_dlna_title),
                                       s_dlna_artist, sizeof(s_dlna_artist));
}

/* Монитор (задача SSDP и мгновенный вызов по EOF): бесшовный следующий трек
 * (SetNextAVTransportURI) при естественном EOF и синхронизация состояния. */
static void dlna_monitor_step(void)
{
    const bool natural_eof = omnia_radio_consume_natural_eof();
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;
    if (natural_eof) {
        s_dlna_track_eof_pending = true;
    }
    if (!s_active) {
        s_dlna_track_eof_pending = false;
        s_dlna_stopping = false;
        xSemaphoreGive(s_lock);
        return;
    }

    omnia_radio_get_status(&s_dlna_radio_status);
    const omnia_radio_state_t rs = s_dlna_radio_status.state;
    const bool radio_matches_dlna =
        s_dlna_current_uri[0] != '\0' &&
        s_dlna_radio_status.requested_url[0] != '\0' &&
        strcmp(s_dlna_current_uri, s_dlna_radio_status.requested_url) == 0;

    if (s_dlna_stopping) {
        if (rs == OMNIA_RADIO_STOPPED || rs == OMNIA_RADIO_ERROR) {
            s_dlna_stopping = false;
        }
        s_state = DLNA_STOPPED;
        s_dlna_track_eof_pending = false;
        xSemaphoreGive(s_lock);
        return;
    }

    if (s_dlna_track_eof_pending) {
        s_dlna_track_eof_pending = false;
        if (s_state == DLNA_PLAYING) {
            const omnia_dlna_eof_action_t act =
                omnia_dlna_on_track_finished(s_dlna_next_uri[0] != '\0');
            if (act == OMNIA_DLNA_EOF_PLAY_NEXT) {
                ESP_LOGI(TAG, "DLNA EOF: dlna_promote_next -> %s", s_dlna_next_uri);
                dlna_promote_next();
                if (dlna_start_current() != ESP_OK) {
                    ESP_LOGW(TAG, "DLNA EOF: не удалось запустить следующий трек");
                    s_state = DLNA_STOPPED;
                    omnia_ws_notify();
                }
            } else {
                ESP_LOGI(TAG, "DLNA EOF: очередь пуста -> чистый STOPPED");
                s_state = DLNA_STOPPED;
                omnia_ws_notify();
            }
        }
        xSemaphoreGive(s_lock);
        return;
    }

    if (s_state == DLNA_PLAYING) {
        if (rs == OMNIA_RADIO_PAUSED && radio_matches_dlna) {
            s_state = DLNA_PAUSED;
            omnia_ws_notify();
        } else if (rs == OMNIA_RADIO_STOPPED || rs == OMNIA_RADIO_ERROR) {
            if (radio_matches_dlna) {
                if (s_dlna_next_uri[0] != '\0') {
                    ESP_LOGI(TAG, "DLNA: следующий трек из очереди -> dlna_promote_next");
                    dlna_promote_next();
                    if (dlna_start_current() != ESP_OK) {
                        s_state = DLNA_STOPPED;
                        omnia_ws_notify();
                    }
                } else {
                    s_state = DLNA_STOPPED;
                    omnia_ws_notify();
                }
            } else if (rs == OMNIA_RADIO_CONNECTING || rs == OMNIA_RADIO_BUFFERING ||
                       rs == OMNIA_RADIO_PLAYING) {
                /* Эфир перехвачен веб-радио — отпускаем владение DLNA. */
                s_state = DLNA_STOPPED;
                s_active = false;
                omnia_ws_notify();
            } else if (s_dlna_radio_status.requested_url[0] == '\0') {
                s_state = DLNA_STOPPED;
                omnia_ws_notify();
            }
        } else if (!radio_matches_dlna &&
                   (rs == OMNIA_RADIO_CONNECTING || rs == OMNIA_RADIO_BUFFERING ||
                    rs == OMNIA_RADIO_PLAYING)) {
            s_state = DLNA_STOPPED;
            s_active = false;
            omnia_ws_notify();
        }
    } else if (s_state == DLNA_PAUSED && rs == OMNIA_RADIO_PLAYING && radio_matches_dlna) {
        s_state = DLNA_PLAYING;
        omnia_ws_notify();
    } else if (rs == OMNIA_RADIO_CONNECTING || rs == OMNIA_RADIO_BUFFERING ||
               rs == OMNIA_RADIO_PLAYING) {
        if (s_dlna_radio_status.requested_url[0] != '\0' && !radio_matches_dlna) {
            s_active = false;
            s_state = DLNA_STOPPED;
            omnia_ws_notify();
        }
    }
    xSemaphoreGive(s_lock);
}

/* --- AVTransport --------------------------------------------------------------------- */

static esp_err_t h_av_transport(httpd_req_t *req)
{
    int http_status = 400;
    if (!read_soap_body(req, &http_status)) {
        return httpd_resp_send_err(req, (httpd_err_code_t)http_status,
                                   http_status == 413 ? "Payload Too Large"
                                                      : "Bad Request");
    }
    char action[64];
    if (!soap_action_of(req, action, sizeof(action))) {
        return soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, "Unknown",
                          401U, "Invalid Action");
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                          501U, "Action Failed");
    }
    esp_err_t result;
    if (strcmp(action, "SetAVTransportURI") == 0 ||
        strcmp(action, "SetNextAVTransportURI") == 0) {
        const bool next = strcmp(action, "SetNextAVTransportURI") == 0;
        char *uri = next ? s_dlna_next_uri : s_dlna_current_uri;
        char *meta = next ? s_dlna_next_meta : s_dlna_current_meta;
        const size_t uri_cap = next ? sizeof(s_dlna_next_uri)
                                    : sizeof(s_dlna_current_uri);
        const size_t meta_cap = next ? sizeof(s_dlna_next_meta)
                                     : sizeof(s_dlna_current_meta);
        (void)omnia_dlna_xml_param(s_dlna_body,
                                   next ? "NextURI" : "CurrentURI",
                                   uri, uri_cap);
        (void)omnia_dlna_xml_param(s_dlna_body,
                                   next ? "NextURIMetaData"
                                        : "CurrentURIMetaData",
                                   meta, meta_cap);
        if (!next) {
            /* Новый текущий трек: следующий из прошлой сессии не нужен,
             * DIDL-имя обновляем сразу (покажется в Now Playing на Play). */
            s_dlna_next_uri[0] = '\0';
            s_dlna_next_meta[0] = '\0';
            (void)omnia_dlna_didl_title_artist(s_dlna_current_meta,
                                               s_dlna_title,
                                               sizeof(s_dlna_title),
                                               s_dlna_artist,
                                               sizeof(s_dlna_artist));
            if (uri[0] == '\0') {
                s_dlna_title[0] = '\0';
                s_dlna_artist[0] = '\0';
                if (s_state != DLNA_PLAYING) s_state = DLNA_STOPPED;
            }
        }
        omnia_ws_notify();
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        (void)len;
        result = soap_finish(req, action);
    } else if (strcmp(action, "Play") == 0) {
        if (s_dlna_current_uri[0] == '\0' && s_dlna_next_uri[0] != '\0') {
            dlna_promote_next();
        }
        if (s_dlna_current_uri[0] == '\0') {
            result = soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                                701U, "Transition not available");
        } else if (dlna_start_current() == ESP_OK) {
            size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
            (void)len;
            result = soap_finish(req, action);
        } else {
            result = soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                                501U, "Action Failed");
        }
    } else if (strcmp(action, "Pause") == 0) {
        if (s_state != DLNA_PLAYING) {
            result = soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                                701U, "Transition not available");
        } else if (omnia_radio_set_paused(true) == ESP_OK) {
            s_state = DLNA_PAUSED;
            omnia_ws_notify();
            size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
            (void)len;
            result = soap_finish(req, action);
        } else {
            result = soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                                501U, "Action Failed");
        }
    } else if (strcmp(action, "Stop") == 0) {
        s_dlna_stopping = true;
        s_dlna_track_eof_pending = false;
        omnia_radio_stop();
        s_state = DLNA_STOPPED;
        s_active = false;
        s_dlna_next_uri[0] = '\0';
        s_dlna_next_meta[0] = '\0';
        omnia_ws_notify();
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        (void)len;
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetTransportInfo") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param(&len, "CurrentTransportState",
                   transport_state_name(s_state));
        soap_param(&len, "CurrentTransportStatus", "OK");
        soap_param(&len, "CurrentSpeed", "1");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetPositionInfo") == 0) {
        char zero_time[16];
        omnia_dlna_format_time(0U, zero_time, sizeof(zero_time));
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param_uint(&len, "Track",
                        s_dlna_current_uri[0] != '\0' ? 1UL : 0UL);
        soap_param(&len, "TrackDuration", zero_time);
        soap_param(&len, "TrackMetaData", s_dlna_current_meta);
        soap_param(&len, "TrackURI", s_dlna_current_uri);
        soap_param(&len, "RelTime", zero_time);
        soap_param(&len, "AbsTime", zero_time);
        soap_param_uint(&len, "RelCount", 2147483647UL);
        soap_param_uint(&len, "AbsCount", 2147483647UL);
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetMediaInfo") == 0) {
        char zero_time[16];
        omnia_dlna_format_time(0U, zero_time, sizeof(zero_time));
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param_uint(&len, "NrTracks", 1UL);
        soap_param(&len, "MediaDuration", zero_time);
        soap_param(&len, "CurrentURI", s_dlna_current_uri);
        soap_param(&len, "CurrentURIMetaData", s_dlna_current_meta);
        soap_param(&len, "NextURI", s_dlna_next_uri);
        soap_param(&len, "NextURIMetaData", s_dlna_next_meta);
        soap_param(&len, "PlayMedium", "NETWORK");
        soap_param(&len, "RecordMedium", "NOT_IMPLEMENTED");
        soap_param(&len, "WriteStatus", "NOT_IMPLEMENTED");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetTransportSettings") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param(&len, "PlayMode", "NORMAL");
        soap_param(&len, "RecQualityMode", "NOT_IMPLEMENTED");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetCurrentTransportActions") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param(&len, "Actions",
                   "Play,Pause,Stop,GetTransportInfo,GetPositionInfo,"
                   "GetMediaInfo,SetAVTransportURI,SetNextAVTransportURI,"
                   "GetTransportSettings,GetCurrentTransportActions,"
                   "GetDeviceCapabilities");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetDeviceCapabilities") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_AV_TRANSPORT_TYPE, action);
        soap_param(&len, "PlayMedia", "NETWORK");
        soap_param(&len, "RecMedia", "NOT_IMPLEMENTED");
        soap_param(&len, "RecQualityModes", "NOT_IMPLEMENTED");
        result = soap_finish(req, action);
    } else {
        result = soap_fault(req, OMNIA_DLNA_AV_TRANSPORT_TYPE, action,
                            401U, "Invalid Action");
    }
    xSemaphoreGive(s_lock);
    return result;
}

/* --- RenderingControl ------------------------------------------------------------------ */

static esp_err_t h_rendering_control(httpd_req_t *req)
{
    int http_status = 400;
    if (!read_soap_body(req, &http_status)) {
        return httpd_resp_send_err(req, (httpd_err_code_t)http_status,
                                   http_status == 413 ? "Payload Too Large"
                                                      : "Bad Request");
    }
    char action[64];
    if (!soap_action_of(req, action, sizeof(action))) {
        return soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE, "Unknown",
                          401U, "Invalid Action");
    }
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE, action,
                          501U, "Action Failed");
    }
    esp_err_t result;
    if (strcmp(action, "GetVolume") == 0) {
        omnia_at32_status_t st;
        omnia_at32_get_latest_status(&st);
        /* Подтверждённая цель; sentinel старой прошивки — текущее значение. */
        const float db = st.target_vol_db > -95.9f ? st.target_vol_db
                                                   : st.current_vol_db;
        size_t len = soap_begin(OMNIA_DLNA_RENDERING_CONTROL_TYPE, action);
        soap_param(&len, "Channel", "Master");
        soap_param_uint(&len, "CurrentVolume",
                        omnia_dlna_db_to_percent(db));
        result = soap_finish(req, action);
    } else if (strcmp(action, "SetVolume") == 0) {
        char num[16];
        long percent = -1L;
        if (omnia_dlna_xml_param(s_dlna_body, "DesiredVolume",
                                 num, sizeof(num))) {
            percent = strtol(num, NULL, 10);
        }
        if (percent < 0L) {
            result = soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE,
                                action, 402U, "Invalid Args");
        } else {
            if (percent > 100L) percent = 100L;
            const float db = omnia_dlna_percent_to_db((uint8_t)percent);
            omnia_cmd_volume_t v = {
                .volume_db     = db,
                .replaygain_db = omnia_lufs_replaygain_db(
                    db, omnia_radio_lufs_trim_half_db()),
                .balance       = 0.0f,
                .ramp_ms       = 40U,
            };
            const esp_err_t err = omnia_at32_send_cmd_sync(
                OMNIA_CMD_SET_VOLUME, &v, sizeof(v), DLNA_AT32_TIMEOUT_MS);
            if (err == ESP_OK) {
                omnia_web_save_volume_db(db);
                omnia_ws_notify();
                size_t len = soap_begin(OMNIA_DLNA_RENDERING_CONTROL_TYPE,
                                        action);
                (void)len;
                result = soap_finish(req, action);
            } else {
                result = soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE,
                                    action, 501U, "Action Failed");
            }
        }
    } else if (strcmp(action, "GetMute") == 0) {
        omnia_at32_status_t st;
        omnia_at32_get_latest_status(&st);
        size_t len = soap_begin(OMNIA_DLNA_RENDERING_CONTROL_TYPE, action);
        soap_param(&len, "Channel", "Master");
        soap_param(&len, "CurrentMute", st.muted ? "1" : "0");
        result = soap_finish(req, action);
    } else if (strcmp(action, "SetMute") == 0) {
        char value[16];
        bool mute = false;
        if (omnia_dlna_xml_param(s_dlna_body, "DesiredMute",
                                 value, sizeof(value))) {
            mute = strcmp(value, "1") == 0 ||
                   strcmp(value, "true") == 0 ||
                   strcmp(value, "TRUE") == 0;
        }
        omnia_cmd_mute_t m = {
            .ramp_ms   = 50U,
            .hard_xsmt = mute ? 1U : 0U,
        };
        const esp_err_t err = omnia_at32_send_cmd_sync(
            mute ? OMNIA_CMD_MUTE : OMNIA_CMD_UNMUTE, &m, sizeof(m),
            DLNA_AT32_TIMEOUT_MS);
        if (err == ESP_OK) {
            omnia_ws_notify();
            size_t len = soap_begin(OMNIA_DLNA_RENDERING_CONTROL_TYPE, action);
            (void)len;
            result = soap_finish(req, action);
        } else {
            result = soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE,
                                action, 501U, "Action Failed");
        }
    } else {
        result = soap_fault(req, OMNIA_DLNA_RENDERING_CONTROL_TYPE, action,
                            401U, "Invalid Action");
    }
    xSemaphoreGive(s_lock);
    return result;
}

/* --- ConnectionManager ------------------------------------------------------------------ */

static esp_err_t h_connection_manager(httpd_req_t *req)
{
    int http_status = 400;
    if (!read_soap_body(req, &http_status)) {
        return httpd_resp_send_err(req, (httpd_err_code_t)http_status,
                                   http_status == 413 ? "Payload Too Large"
                                                      : "Bad Request");
    }
    char action[64];
    if (!soap_action_of(req, action, sizeof(action))) {
        return soap_fault(req, OMNIA_DLNA_CONNECTION_MANAGER_TYPE, "Unknown",
                          401U, "Invalid Action");
    }
    esp_err_t result;
    if (strcmp(action, "GetProtocolInfo") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_CONNECTION_MANAGER_TYPE, action);
        soap_param(&len, "Source", "http-get:*:audio/*:*");
        soap_param(&len, "Sink", "http-get:*:audio/*:*");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetCurrentConnectionIDs") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_CONNECTION_MANAGER_TYPE, action);
        soap_param(&len, "ConnectionIDs", "");
        result = soap_finish(req, action);
    } else if (strcmp(action, "GetConnectionInfo") == 0) {
        size_t len = soap_begin(OMNIA_DLNA_CONNECTION_MANAGER_TYPE, action);
        soap_param_uint(&len, "RcsID", 0UL);
        soap_param_uint(&len, "AVTransportID", 0UL);
        soap_param(&len, "ProtocolInfo", "http-get:*:audio/*:*");
        soap_param(&len, "PeerConnectionManager", "");
        soap_param_uint(&len, "PeerConnectionID", 0UL);
        soap_param(&len, "Direction", "Output");
        soap_param(&len, "Status", "OK");
        result = soap_finish(req, action);
    } else {
        result = soap_fault(req, OMNIA_DLNA_CONNECTION_MANAGER_TYPE, action,
                            401U, "Invalid Action");
    }
    return result;
}

/* --- Описание устройства и SCPD -------------------------------------------------------------- */

static esp_err_t h_description(httpd_req_t *req)
{
    size_t len = 0U;
    s_dlna_xml[0] = '\0';
    char tmp[2048];
    (void)snprintf(tmp, sizeof(tmp),
                   "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                   "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                   "<specVersion><major>1</major><minor>0</minor></specVersion>"
                   "<device>"
                   "<deviceType>%s</deviceType>"
                   "<friendlyName>%s</friendlyName>"
                   "<manufacturer>%s</manufacturer>"
                   "<modelDescription>OMNIA V-CORE network audio streamer</modelDescription>"
                   "<modelName>%s</modelName>"
                   "<modelNumber>1</modelNumber>"
                   "<serialNumber>%s</serialNumber>"
                   "<UDN>%s</UDN>",
                   OMNIA_DLNA_DEVICE_TYPE, OMNIA_DLNA_FRIENDLY_NAME,
                   OMNIA_DLNA_MANUFACTURER, OMNIA_DLNA_MODEL_NAME,
                   s_serial, s_udn);
    omnia_dlna_append(s_dlna_xml, sizeof(s_dlna_xml), &len, tmp);
    (void)snprintf(tmp, sizeof(tmp),
                   "<serviceList>"
                   "<service>"
                   "<serviceType>%s</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
                   "<controlURL>/dlna/AVTransport</controlURL>"
                   "<eventSubURL>/dlna/AVTransport/event</eventSubURL>"
                   "<SCPDURL>/dlna/AVTransport.xml</SCPDURL>"
                   "</service>"
                   "<service>"
                   "<serviceType>%s</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
                   "<controlURL>/dlna/RenderingControl</controlURL>"
                   "<eventSubURL>/dlna/RenderingControl/event</eventSubURL>"
                   "<SCPDURL>/dlna/RenderingControl.xml</SCPDURL>"
                   "</service>"
                   "<service>"
                   "<serviceType>%s</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
                   "<controlURL>/dlna/ConnectionManager</controlURL>"
                   "<eventSubURL>/dlna/ConnectionManager/event</eventSubURL>"
                   "<SCPDURL>/dlna/ConnectionManager.xml</SCPDURL>"
                   "</service>"
                   "</serviceList>"
                   "</device></root>",
                   OMNIA_DLNA_AV_TRANSPORT_TYPE,
                   OMNIA_DLNA_RENDERING_CONTROL_TYPE,
                   OMNIA_DLNA_CONNECTION_MANAGER_TYPE);
    omnia_dlna_append(s_dlna_xml, sizeof(s_dlna_xml), &len, tmp);
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_dlna_xml, (ssize_t)len);
}

static const char s_scpd_av_transport[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<actionList>"
    "<action><name>SetAVTransportURI</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
    "<argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>SetNextAVTransportURI</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>NextURI</name><direction>in</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
    "<argument><name>NextURIMetaData</name><direction>in</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>Play</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>Speed</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_TransportPlaySpeed</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>Pause</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>Stop</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetTransportInfo</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
    "<argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>"
    "<argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetPositionInfo</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>"
    "<argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
    "<argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>"
    "<argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>"
    "<argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
    "<argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>"
    "<argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>"
    "<argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetMediaInfo</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>NrTracks</name><direction>out</direction><relatedStateVariable>NumberOfTracks</relatedStateVariable></argument>"
    "<argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentMediaDuration</relatedStateVariable></argument>"
    "<argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
    "<argument><name>CurrentURIMetaData</name><direction>out</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
    "<argument><name>NextURI</name><direction>out</direction><relatedStateVariable>NextAVTransportURI</relatedStateVariable></argument>"
    "<argument><name>NextURIMetaData</name><direction>out</direction><relatedStateVariable>NextAVTransportURIMetaData</relatedStateVariable></argument>"
    "<argument><name>PlayMedium</name><direction>out</direction><relatedStateVariable>PlaybackStorageMedium</relatedStateVariable></argument>"
    "<argument><name>RecordMedium</name><direction>out</direction><relatedStateVariable>RecordStorageMedium</relatedStateVariable></argument>"
    "<argument><name>WriteStatus</name><direction>out</direction><relatedStateVariable>RecordQualityMode</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetTransportSettings</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>PlayMode</name><direction>out</direction><relatedStateVariable>CurrentTransportPlayMode</relatedStateVariable></argument>"
    "<argument><name>RecQualityMode</name><direction>out</direction><relatedStateVariable>CurrentRecordQualityMode</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetCurrentTransportActions</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>Actions</name><direction>out</direction><relatedStateVariable>CurrentTransportActions</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetDeviceCapabilities</name><argumentList>"
    "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "<argument><name>PlayMedia</name><direction>out</direction><relatedStateVariable>PossiblePlaybackStorageMedia</relatedStateVariable></argument>"
    "<argument><name>RecMedia</name><direction>out</direction><relatedStateVariable>PossibleRecordStorageMedia</relatedStateVariable></argument>"
    "<argument><name>RecQualityModes</name><direction>out</direction><relatedStateVariable>PossibleRecordQualityModes</relatedStateVariable></argument>"
    "</argumentList></action>"
    "</actionList>"
    "<serviceStateTable>"
    "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"yes\"><name>TransportState</name><dataType>string</dataType><allowedValueList>"
    "<allowedValue>STOPPED</allowedValue><allowedValue>PLAYING</allowedValue>"
    "<allowedValue>PAUSED_PLAYBACK</allowedValue><allowedValue>TRANSITION</allowedValue>"
    "</allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"yes\"><name>TransportStatus</name><dataType>string</dataType><allowedValueList>"
    "<allowedValue>OK</allowedValue><allowedValue>ERROR_OCCURRED</allowedValue>"
    "</allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>NumberOfTracks</name><dataType>ui4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentMediaDuration</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>NextAVTransportURI</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>NextAVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTransportPlayMode</name><dataType>string</dataType><allowedValueList>"
    "<allowedValue>NORMAL</allowedValue><allowedValue>SHUFFLE</allowedValue><allowedValue>REPEAT_ONE</allowedValue><allowedValue>REPEAT_ALL</allowedValue>"
    "</allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentRecordQualityMode</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>PossiblePlaybackStorageMedia</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>PossibleRecordStorageMedia</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>PossibleRecordQualityModes</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>PlaybackStorageMedium</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>RecordStorageMedium</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>RecordQualityMode</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_TransportPlaySpeed</name><dataType>string</dataType><allowedValueList><allowedValue>1</allowedValue></allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentTransportActions</name><dataType>string</dataType></stateVariable>"
    "</serviceStateTable>"
    "</scpd>";

static const char s_scpd_rendering_control[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<actionList>"
    "<action><name>GetVolume</name><argumentList>"
    "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>SetVolume</name><argumentList>"
    "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetMute</name><argumentList>"
    "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "<argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>SetMute</name><argumentList>"
    "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "<argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
    "</argumentList></action>"
    "</actionList>"
    "<serviceStateTable>"
    "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step></allowedValueRange></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType><allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Intensity</name><dataType>ui2</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Loudness</name><dataType>boolean</dataType></stateVariable>"
    "</serviceStateTable>"
    "</scpd>";

static const char s_scpd_connection_manager[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<actionList>"
    "<action><name>GetProtocolInfo</name><argumentList>"
    "<argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>"
    "<argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetCurrentConnectionIDs</name><argumentList>"
    "<argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>"
    "</argumentList></action>"
    "<action><name>GetConnectionInfo</name><argumentList>"
    "<argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
    "<argument><name>RcsID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_RcsID</relatedStateVariable></argument>"
    "<argument><name>AVTransportID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_AVTransportID</relatedStateVariable></argument>"
    "<argument><name>ProtocolInfo</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ProtocolInfo</relatedStateVariable></argument>"
    "<argument><name>PeerConnectionManager</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_PeerConnectionManager</relatedStateVariable></argument>"
    "<argument><name>PeerConnectionID</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_PeerConnectionID</relatedStateVariable></argument>"
    "<argument><name>Direction</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Direction</relatedStateVariable></argument>"
    "<argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_Status</relatedStateVariable></argument>"
    "</argumentList></action>"
    "</actionList>"
    "<serviceStateTable>"
    "<stateVariable sendEvents=\"no\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_RcsID</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_AVTransportID</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ProtocolInfo</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_PeerConnectionManager</name><dataType>string</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_PeerConnectionID</name><dataType>i4</dataType></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Direction</name><dataType>string</dataType><allowedValueList><allowedValue>Input</allowedValue><allowedValue>Output</allowedValue></allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Status</name><dataType>string</dataType><allowedValueList><allowedValue>OK</allowedValue><allowedValue>ContentFormatMismatch</allowedValue><allowedValue>InsufficientBandwidth</allowedValue><allowedValue>Unacceptable</allowedValue></allowedValueList></stateVariable>"
    "</serviceStateTable>"
    "</scpd>";

static esp_err_t h_scpd_av_transport(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_scpd_av_transport,
                           (ssize_t)strlen(s_scpd_av_transport));
}

static esp_err_t h_scpd_rendering_control(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_scpd_rendering_control,
                           (ssize_t)strlen(s_scpd_rendering_control));
}

static esp_err_t h_scpd_connection_manager(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, s_scpd_connection_manager,
                           (ssize_t)strlen(s_scpd_connection_manager));
}

/* --- SSDP ----------------------------------------------------------------------------- */

/* USN для запрошенного ST: сам UDN или UDN::<st>. */
static void ssdp_usn_for(const char *st, char *out, size_t cap)
{
    if (strcmp(st, s_udn) == 0) {
        (void)snprintf(out, cap, "%s", s_udn);
    } else {
        (void)snprintf(out, cap, "%s::%s", s_udn, st);
    }
}

/* Ответ на M-SEARCH (unicast отправителю). st — уже проверенный ST. */
static void ssdp_respond_search(int sock, const struct sockaddr_in *from,
                                const char *st)
{
    char ip[24];
    if (!dlna_current_ip(ip, sizeof(ip))) return;
    char usn[224];
    ssdp_usn_for(st, usn, sizeof(usn));
    size_t len = 0U;
    s_ssdp_tx[0] = '\0';
    char tmp[1024];
    (void)snprintf(tmp, sizeof(tmp),
                   "HTTP/1.1 200 OK\r\n"
                   "CACHE-CONTROL: max-age=%u\r\n"
                   "EXT:\r\n"
                   "LOCATION: http://%s%s\r\n"
                   "SERVER: OMNIA-V-CORE/1.0 UPnP/1.0 OMNIA/1.0\r\n"
                   "ST: %s\r\n"
                   "USN: %s\r\n"
                   "\r\n",
                   DLNA_MAX_AGE_S, ip, OMNIA_DLNA_DESCRIPTION_PATH,
                   st, usn);
    omnia_dlna_append(s_ssdp_tx, sizeof(s_ssdp_tx), &len, tmp);
    (void)sendto(sock, s_ssdp_tx, len, 0,
                 (const struct sockaddr *)from, sizeof(*from));
}

/* NOTIFY ssdp:alive по одному целевому типу (multicast на группу). */
static void ssdp_notify_alive(int sock, const char *nt)
{
    if (sock < 0 || !nt || !*nt) return;
    char ip[24];
    if (!dlna_current_ip(ip, sizeof(ip))) return;
    char usn[224];
    ssdp_usn_for(nt, usn, sizeof(usn));
    size_t len = 0U;
    s_ssdp_tx[0] = '\0';
    char tmp[1024];
    (void)snprintf(tmp, sizeof(tmp),
                   "NOTIFY * HTTP/1.1\r\n"
                   "HOST: %s:%u\r\n"
                   "CACHE-CONTROL: max-age=%u\r\n"
                   "LOCATION: http://%s%s\r\n"
                   "NT: %s\r\n"
                   "NTS: ssdp:alive\r\n"
                   "SERVER: OMNIA-V-CORE/1.0 UPnP/1.0 OMNIA/1.0\r\n"
                   "USN: %s\r\n"
                   "\r\n",
                   OMNIA_DLNA_SSDP_GROUP, OMNIA_DLNA_SSDP_PORT,
                   DLNA_MAX_AGE_S, ip, OMNIA_DLNA_DESCRIPTION_PATH,
                   nt, usn);
    omnia_dlna_append(s_ssdp_tx, sizeof(s_ssdp_tx), &len, tmp);
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)OMNIA_DLNA_SSDP_PORT);
    to.sin_addr.s_addr = htonl(0xEFFFFFFAUL);   /* 239.255.255.250 */
    (void)sendto(sock, s_ssdp_tx, len, 0,
                 (const struct sockaddr *)&to, sizeof(to));
}

static void ssdp_notify_all(int sock)
{
    if (sock < 0) return;
    static const char *const targets[] = {
        "upnp:rootdevice",
        OMNIA_DLNA_DEVICE_TYPE,
        OMNIA_DLNA_AV_TRANSPORT_TYPE,
        OMNIA_DLNA_RENDERING_CONTROL_TYPE,
        OMNIA_DLNA_CONNECTION_MANAGER_TYPE,
    };
    for (size_t i = 0U; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        ssdp_notify_alive(sock, targets[i]);
    }
    if (s_udn[0] != '\0') {
        ssdp_notify_alive(sock, s_udn);
    }
}

static void ssdp_set_multicast_if(int sock, uint32_t if_addr_be)
{
    if (sock < 0 || if_addr_be == 0U) return;
    struct in_addr if_addr;
    if_addr.s_addr = if_addr_be;
#ifdef IP_MULTICAST_IF
    if (setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF,
                   &if_addr, sizeof(if_addr)) != 0) {
        ESP_LOGW(TAG, "SSDP: IP_MULTICAST_IF не выставлен (errno=%d)", errno);
    }
#endif
#ifdef IP_MULTICAST_TTL
    int ttl = 2;
    (void)setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
#endif
}

static bool ssdp_drop_membership(int sock, uint32_t if_addr_be)
{
    if (sock < 0 || if_addr_be == 0U) return false;
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = htonl(0xEFFFFFFAUL);
    mreq.imr_interface.s_addr = if_addr_be;
    return setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP,
                      &mreq, sizeof(mreq)) == 0;
}

static bool ssdp_join_on_if(int sock, const char *ifname, uint32_t if_addr_be)
{
    if (sock < 0 || if_addr_be == 0U) return false;
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = htonl(0xEFFFFFFAUL);
    mreq.imr_interface.s_addr = if_addr_be;
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                   &mreq, sizeof(mreq)) == 0 || errno == EADDRINUSE) {
        char ip[24] = {0};
        uint8_t b[4];
        memcpy(b, &if_addr_be, 4U);
        (void)snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                       (unsigned)b[0], (unsigned)b[1],
                       (unsigned)b[2], (unsigned)b[3]);
        ESP_LOGI(TAG, "SSDP: группа %s:%u присоединена на %s (%s)",
                 OMNIA_DLNA_SSDP_GROUP, OMNIA_DLNA_SSDP_PORT, ifname, ip);
        return true;
    }
    ESP_LOGW(TAG, "SSDP: не удалось присоединиться к группе (%s, errno=%d)",
             ifname, errno);
    return false;
}

/* Синхронизация членства в multicast-группе SSDP строго с UP-интерфейсами
 * (WIFI_STA_DEF в приоритете, WIFI_AP_DEF — только если реально UP).
 * Никогда не пытается присоединяться к выключенному AP с кэшированным IP. */
static bool ssdp_sync_membership(int sock, bool force_notify)
{
    if (sock < 0) return false;
    uint32_t sta_ip = 0U;
    uint32_t ap_ip = 0U;
    const bool sta_up = netif_ipv4("WIFI_STA_DEF", &sta_ip, NULL, 0U);
    const bool ap_up  = netif_ipv4("WIFI_AP_DEF", &ap_ip, NULL, 0U);

    uint32_t prev_sta = 0U;
    uint32_t prev_ap = 0U;
    bool resync = false;
    bool sta_lost = false;
    portENTER_CRITICAL(&s_ssdp_mux);
    prev_sta = s_ssdp_sta_joined_ip;
    prev_ap = s_ssdp_ap_joined_ip;
    resync = s_ssdp_sta_resync;
    sta_lost = s_ssdp_sta_lost;
    s_ssdp_sta_resync = false;
    s_ssdp_sta_lost = false;
    portEXIT_CRITICAL(&s_ssdp_mux);

    const omnia_dlna_ssdp_if_t primary =
        omnia_dlna_ssdp_bind_interface(sta_up && sta_ip != 0U, sta_up, ap_up);
    bool changed = false;
    bool notify_needed = force_notify || resync;

    if (prev_sta != 0U && (!sta_up || sta_lost || sta_ip != prev_sta)) {
        (void)ssdp_drop_membership(sock, prev_sta);
        prev_sta = 0U;
        changed = true;
    }
    if (sta_up && sta_ip != 0U && (prev_sta != sta_ip || resync)) {
        if (prev_sta != sta_ip) {
            if (ssdp_join_on_if(sock, "WIFI_STA_DEF", sta_ip)) {
                prev_sta = sta_ip;
                changed = true;
                notify_needed = true;
            }
        } else {
            /* Повторный GOT_IP на том же адресе: обновляем IP_MULTICAST_IF и шлём alive. */
            changed = true;
            notify_needed = true;
        }
    }

    if (!ap_up || ap_ip == 0U) {
        if (prev_ap != 0U) {
            (void)ssdp_drop_membership(sock, prev_ap);
            prev_ap = 0U;
            changed = true;
        }
    } else if (ap_ip != prev_ap) {
        if (prev_ap != 0U) (void)ssdp_drop_membership(sock, prev_ap);
        if (ssdp_join_on_if(sock, "WIFI_AP_DEF", ap_ip)) {
            prev_ap = ap_ip;
            changed = true;
            if (primary == OMNIA_SSDP_IF_AP) notify_needed = true;
        } else {
            prev_ap = 0U;
        }
    }

    const uint32_t tx_if =
        (primary == OMNIA_SSDP_IF_STA) ? sta_ip :
        (primary == OMNIA_SSDP_IF_AP)  ? ap_ip  : 0U;
    if (tx_if != 0U) {
        ssdp_set_multicast_if(sock, tx_if);
    }

    portENTER_CRITICAL(&s_ssdp_mux);
    s_ssdp_sta_joined_ip = prev_sta;
    s_ssdp_ap_joined_ip = prev_ap;
    portEXIT_CRITICAL(&s_ssdp_mux);

    if (notify_needed && tx_if != 0U) {
        ssdp_notify_all(sock);
    }
    return prev_sta != 0U || prev_ap != 0U || changed;
}

static void dlna_ssdp_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "SSDP: socket не создан");
        s_ssdp_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    int reuse = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000; /* 100 мс: быстрый отклик на STA GOT_IP и EOF */
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)OMNIA_DLNA_SSDP_PORT);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "SSDP: bind :1900 не удался");
        close(sock);
        s_ssdp_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    portENTER_CRITICAL(&s_ssdp_mux);
    s_ssdp_sock = sock;
    portEXIT_CRITICAL(&s_ssdp_mux);

    const bool joined_now = ssdp_sync_membership(sock, true);
    if (joined_now) {
        ESP_LOGI(TAG, "DLNA SSDP слушает %u (группа %s), имя «%s»",
                 OMNIA_DLNA_SSDP_PORT, OMNIA_DLNA_SSDP_GROUP,
                 OMNIA_DLNA_FRIENDLY_NAME);
    } else {
        ESP_LOGI(TAG, "SSDP: сокет :%u готов, ожидание IP интерфейса (WIFI_STA_DEF/WIFI_AP_DEF)",
                 OMNIA_DLNA_SSDP_PORT);
    }
    int64_t next_notify_us =
        esp_timer_get_time() + (int64_t)DLNA_NOTIFY_PERIOD_S * 1000000LL;

    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        const int n = (int)recvfrom(sock, s_ssdp_rx, sizeof(s_ssdp_rx) - 1U, 0,
                                    (struct sockaddr *)&from, &flen);
        if (n > 0) {
            s_ssdp_rx[n] = '\0';
            const char *request = (const char *)s_ssdp_rx;
            if (omnia_dlna_ssdp_is_msearch(request)) {
                char st[160];
                if (omnia_dlna_ssdp_header(request, "ST", st, sizeof(st)) &&
                    omnia_dlna_ssdp_st_matches(st, s_udn)) {
                    /* MX: размазать ответы контроллеров во времени. */
                    char mx[16];
                    unsigned mx_s = 0U;
                    if (omnia_dlna_ssdp_header(request, "MX",
                                               mx, sizeof(mx))) {
                        mx_s = (unsigned)strtoul(mx, NULL, 10);
                    }
                    if (mx_s > 0U) {
                        const uint32_t delay_ms =
                            (uint32_t)(esp_random() % (mx_s * 1000U + 1U));
                        vTaskDelay(pdMS_TO_TICKS(delay_ms < 3000U ? delay_ms
                                                                   : 3000U));
                    }
                    ssdp_respond_search(sock, &from, st);
                }
            }
        }
        bool need_sync = false;
        portENTER_CRITICAL(&s_ssdp_mux);
        need_sync = s_ssdp_sta_resync || s_ssdp_sta_lost;
        portEXIT_CRITICAL(&s_ssdp_mux);
        if (need_sync) {
            (void)ssdp_sync_membership(sock, false);
        }
        dlna_monitor_step();
        const int64_t now_us = esp_timer_get_time();
        if (now_us >= next_notify_us) {
            (void)ssdp_sync_membership(sock, true);
            next_notify_us = now_us +
                             (int64_t)DLNA_NOTIFY_PERIOD_S * 1000000LL;
        }
    }
}

/* --- Публичный API: регистрация и старт --------------------------------------------- */

esp_err_t omnia_dlna_start(httpd_handle_t server)
{
    if (!server) return ESP_ERR_INVALID_ARG;
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) return ESP_ERR_NO_MEM;
    }
    /* UDN и серийник из MAC устройства (стабильны между перезагрузками). */
    uint8_t mac[6] = {0};
    (void)esp_efuse_mac_get_default(mac);
    (void)snprintf(s_udn, sizeof(s_udn),
                   "uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x",
                   mac[0], mac[1], mac[2], mac[3],
                   mac[4], mac[5], 0x11, 0x22,
                   0x33, 0x44, mac[5], mac[4], mac[3], mac[2]);
    (void)snprintf(s_serial, sizeof(s_serial),
                   "%02x%02x%02x%02x%02x%02x",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    static const httpd_uri_t routes[] = {
        { .uri = OMNIA_DLNA_DESCRIPTION_PATH, .method = HTTP_GET,
          .handler = h_description, .user_ctx = NULL },
        { .uri = "/dlna/AVTransport.xml", .method = HTTP_GET,
          .handler = h_scpd_av_transport, .user_ctx = NULL },
        { .uri = "/dlna/RenderingControl.xml", .method = HTTP_GET,
          .handler = h_scpd_rendering_control, .user_ctx = NULL },
        { .uri = "/dlna/ConnectionManager.xml", .method = HTTP_GET,
          .handler = h_scpd_connection_manager, .user_ctx = NULL },
        { .uri = "/dlna/AVTransport", .method = HTTP_POST,
          .handler = h_av_transport, .user_ctx = NULL },
        { .uri = "/dlna/RenderingControl", .method = HTTP_POST,
          .handler = h_rendering_control, .user_ctx = NULL },
        { .uri = "/dlna/ConnectionManager", .method = HTTP_POST,
          .handler = h_connection_manager, .user_ctx = NULL },
    };
    for (size_t i = 0U; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        const esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "DLNA: маршрут %s не зарегистрирован: %s",
                     routes[i].uri, esp_err_to_name(err));
            return err;
        }
    }
    ESP_LOGI(TAG, "DLNA: %s (%s, %s), маршрутов %u",
             OMNIA_DLNA_FRIENDLY_NAME, s_udn, OMNIA_DLNA_DESCRIPTION_PATH,
             (unsigned)(sizeof(routes) / sizeof(routes[0])));

    if (!s_ssdp_task) {
        static EXT_RAM_BSS_ATTR __attribute__((aligned(16)))
            StackType_t s_dlna_stack[DLNA_TASK_STACK];
        static StaticTask_t s_dlna_tcb;
        s_ssdp_task = xTaskCreateStatic(dlna_ssdp_task, "omnia_dlna",
                                        sizeof(s_dlna_stack) /
                                            sizeof(StackType_t),
                                        NULL, DLNA_TASK_PRIO, s_dlna_stack,
                                        &s_dlna_tcb);
        if (!s_ssdp_task) {
            ESP_LOGW(TAG, "DLNA: SSDP-задача не создана (SOAP работает)");
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

bool omnia_dlna_active(void)
{
    return s_active;
}

bool omnia_dlna_is_current(const char *requested_url)
{
    if (!s_lock || !s_active) return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(50)) != pdTRUE) return false;
    bool match = false;
    if (s_active) {
        if (requested_url && requested_url[0] != '\0') {
            match = s_dlna_current_uri[0] != '\0' &&
                    strcmp(s_dlna_current_uri, requested_url) == 0;
        } else {
            /* Радио остановлено/пусто, но выбран режим DLNA (в т.ч. чистый EOF). */
            match = true;
        }
    }
    xSemaphoreGive(s_lock);
    return match;
}

void omnia_dlna_notify_track_eof(void)
{
    s_dlna_track_eof_pending = true;
    if (s_ssdp_task) {
        xTaskNotifyGive(s_ssdp_task);
    }
    /* Немедленно обрабатываем EOF, чтобы промоушен SetNextAVTransportURI или
     * переход в чистый DLNA_STOPPED произошли без задержки до 100–1000 мс. */
    if (s_lock) {
        dlna_monitor_step();
    }
}

bool omnia_dlna_is_playing(void)
{
    if (!s_lock) return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    const bool playing = s_active && (s_state == DLNA_PLAYING || s_state == DLNA_PAUSED);
    xSemaphoreGive(s_lock);
    return playing;
}

void omnia_dlna_enter_mode(void)
{
    if (!s_lock) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) return;
    if (s_active && (s_state == DLNA_PLAYING || s_state == DLNA_PAUSED)) {
        /* DLNA-трек уже играет — повторный выбор режима DLNA не должен его обрывать. */
        xSemaphoreGive(s_lock);
        return;
    }
    if (omnia_radio_is_active()) {
        omnia_radio_soft_stop(60U);
    }
    s_active = true;
    s_state = DLNA_STOPPED;
    s_dlna_stopping = false;
    s_dlna_track_eof_pending = false;
    omnia_ws_notify();
    xSemaphoreGive(s_lock);
}

void omnia_dlna_yield_to_radio(void)
{
    if (!s_lock) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) return;
    const bool was_playing_dlna =
        s_active && (s_state == DLNA_PLAYING || s_state == DLNA_PAUSED);
    s_active = false;
    s_state = DLNA_STOPPED;
    s_dlna_stopping = false;
    s_dlna_track_eof_pending = false;
    if (was_playing_dlna && omnia_radio_is_active()) {
        omnia_radio_soft_stop(60U);
    }
    omnia_ws_notify();
    xSemaphoreGive(s_lock);
}

void omnia_dlna_on_sta_got_ip(void)
{
    portENTER_CRITICAL(&s_ssdp_mux);
    s_ssdp_sta_resync = true;
    s_ssdp_sta_lost = false;
    const int sock = s_ssdp_sock;
    portEXIT_CRITICAL(&s_ssdp_mux);
    if (s_ssdp_task) {
        xTaskNotifyGive(s_ssdp_task);
    }
    if (sock >= 0) {
        ESP_LOGI(TAG, "SSDP: получен IP на WIFI_STA_DEF — переприсоединяем multicast и шлём ssdp:alive");
    }
}

void omnia_dlna_on_sta_lost_ip(void)
{
    portENTER_CRITICAL(&s_ssdp_mux);
    s_ssdp_sta_lost = true;
    s_ssdp_sta_resync = false;
    portEXIT_CRITICAL(&s_ssdp_mux);
    if (s_ssdp_task) {
        xTaskNotifyGive(s_ssdp_task);
    }
}
