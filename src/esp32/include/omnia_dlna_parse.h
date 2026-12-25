/**
 * @file    omnia_dlna_parse.h
 * @brief   Чистые хелперы DLNA-рендерера OMNIA: разбор SOAP-действий и
 *          параметров, DIDL-Lite метаданные, XML escape/unescape, SSDP
 *          заголовки и маппинг громкости 0..100% <-> дБ.
 *
 *          Без ESP-IDF и FreeRTOS — всё тестируется на хосте
 *          (tests/test_dlna.c собирается обычным gcc).
 *
 *          Видимое имя устройства — OMNIA V-CORE (@see friendlyName в
 *          description.xml). Технический хост при этом omnia.local.
 */

#ifndef OMNIA_DLNA_PARSE_H
#define OMNIA_DLNA_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_DLNA_FRIENDLY_NAME        "OMNIA V-CORE"
#define OMNIA_DLNA_MANUFACTURER         "OMNIA"
#define OMNIA_DLNA_MODEL_NAME           "OMNIA V-CORE"
#define OMNIA_DLNA_DEVICE_TYPE          "urn:schemas-upnp-org:device:MediaRenderer:1"
#define OMNIA_DLNA_AV_TRANSPORT_TYPE    "urn:schemas-upnp-org:service:AVTransport:1"
#define OMNIA_DLNA_RENDERING_CONTROL_TYPE \
    "urn:schemas-upnp-org:service:RenderingControl:1"
#define OMNIA_DLNA_CONNECTION_MANAGER_TYPE \
    "urn:schemas-upnp-org:service:ConnectionManager:1"
#define OMNIA_DLNA_DESCRIPTION_PATH     "/dlna/description.xml"
#define OMNIA_DLNA_SSDP_GROUP           "239.255.255.250"
#define OMNIA_DLNA_SSDP_PORT            1900U
#define OMNIA_DLNA_HTTP_PORT            80U

/* Диапазон громкости для маппинга DLNA 0..100%: -60..0 дБ (ползунок UI
 * ходит -96..0 дБ; нижний кусок ниже -60 дБ для DLNA бессмыслен). */
#define OMNIA_DLNA_VOLUME_MIN_DB        (-60.0f)
#define OMNIA_DLNA_VOLUME_MAX_DB        0.0f

/**
 * Действие из тела SOAP: первый элемент вида <u:Play> (или <Play>).
 * Оболочка Envelope/Body пропускается. @return false, если не найдено.
 */
bool omnia_dlna_soap_action(const char *body, char *out, size_t cap);

/* Действие из заголовка SOAPACTION: "...#SetAVTransportURI" -> имя после '#'. */
bool omnia_dlna_action_from_soapaction(const char *header, char *out, size_t cap);

/**
 * Текст параметра <tag>...</tag> с XML-unescape (&amp; -> & и т.п.).
 * Длинное значение усекается под cap (возврат всё равно true).
 */
bool omnia_dlna_xml_param(const char *body, const char *tag,
                          char *out, size_t cap);

/**
 * Title/artist из DIDL-Lite: dc:title / title, dc:creator / upnp:artist /
 * artist. Отсутствующее поле остаётся пустой строкой.
 * @return true, если нашлось хоть что-то.
 */
bool omnia_dlna_didl_title_artist(const char *meta,
                                  char *title, size_t title_cap,
                                  char *artist, size_t artist_cap);

/* XML-unescape в буфер (out всегда NUL-терминирован), возвращает длину. */
size_t omnia_dlna_xml_unescape(const char *in, char *out, size_t cap);

/* Append-строитель ответов: дописывает текст (или XML-escaped текст) в
 * позицию *len, никогда не выходя за cap; *out[*len] всегда NUL. */
void omnia_dlna_append(char *out, size_t cap, size_t *len, const char *text);
void omnia_dlna_append_escaped(char *out, size_t cap, size_t *len,
                               const char *text);

/* Громкость: дБ <-> проценты DLNA (линейно в шкале дБ, -60..0 дБ). */
uint8_t omnia_dlna_db_to_percent(float db);
float   omnia_dlna_percent_to_db(uint8_t percent);

/* "H:MM:SS" для GetPositionInfo/GetMediaInfo. */
void omnia_dlna_format_time(uint32_t seconds, char *out, size_t cap);

/* SSDP: запрос M-SEARCH? Заголовок ST совпадает с нашим устройством?
 * @param udn_with_prefix UDN вида "uuid:xxxxxxxx-..." */
bool omnia_dlna_ssdp_is_msearch(const char *request);
bool omnia_dlna_ssdp_header(const char *request, const char *name,
                            char *out, size_t cap);
bool omnia_dlna_ssdp_st_matches(const char *st, const char *udn_with_prefix);

/* Естественный конец конечного DLNA-трека: запустить следующий (если задан
 * SetNextAVTransportURI) либо перейти в чистый STOPPED. */
typedef enum {
    OMNIA_DLNA_EOF_STOP = 0,
    OMNIA_DLNA_EOF_PLAY_NEXT = 1,
} omnia_dlna_eof_action_t;

omnia_dlna_eof_action_t omnia_dlna_on_track_finished(bool has_next_uri);

/* Сохранять ли URL в NVS last_station для автозапуска: никогда не затирать
 * сохранённую веб-станцию временным/локальным URL DLNA-рендерера. */
bool omnia_radio_should_save_autostart(bool save_last_requested,
                                       bool is_dlna_url);

/* Признак естественного EOF конечного HTTP-трека (2xx + чистый FIN + данные). */
bool omnia_radio_is_natural_http_eof(bool finite_track, int http_status,
                                      int body_result, bool received_audio);

/* Нужен ли Auto-Heal при завершении HTTP-чтения: для конечного трека или
 * естественного EOF конечного файла автопереподключение и ошибка запрещены. */
bool omnia_radio_should_autoheal_on_eof(bool finite_track, bool http_ok,
                                         int body_result, bool received_audio);

/* Выбор активного сетевого интерфейса для multicast-группы SSDP:
 * игнорирует DOWN-интерфейсы с кэшированным IP (WIFI_AP_DEF в режиме STA). */
typedef enum {
    OMNIA_SSDP_IF_NONE = 0,
    OMNIA_SSDP_IF_STA  = 1,
    OMNIA_SSDP_IF_AP   = 2,
} omnia_dlna_ssdp_if_t;

omnia_dlna_ssdp_if_t omnia_dlna_ssdp_bind_interface(bool sta_has_ip,
                                                     bool sta_up,
                                                     bool ap_up);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DLNA_PARSE_H */
