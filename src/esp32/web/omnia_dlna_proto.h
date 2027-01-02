#ifndef OMNIA_DLNA_PROTO_H
#define OMNIA_DLNA_PROTO_H

/* Чистая логика DLNA DMR (OMNIA V-CORE), раздел 5.4a. Без ESP-IDF: всё, что
 * здесь, компилируется и проверяется на хосте (tests/test_dlna_proto.c).
 *
 * Здесь НЕТ сокетов, мьютексов и вызовов omnia_radio_* / omnia_at32_*:
 * SOAP-разбор, построение ответов и очередь команд — только данные. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OMNIA_DLNA_URI_CAP       1024   /* = OMNIA_RADIO_URL_CAP: тот же предел для URL трека */
#define OMNIA_DLNA_META_CAP      1024   /* DIDL-Lite после декодирования XML */
#define OMNIA_DLNA_TITLE_CAP     128
#define OMNIA_DLNA_ARTIST_CAP    128
#define OMNIA_DLNA_NAME_CAP      40
#define OMNIA_DLNA_SOAP_BODY_CAP 16384U /* тело SOAP-запроса; метаданные могут идти до URI */
#define OMNIA_DLNA_SOAP_OUT_CAP  2048

/* Четыре переключателя (NVS namespace dlna_cfg, по умолчанию все 0). */
typedef struct {
    bool dlna_en;      /* главный рубильник: SSDP и маршруты dlna-пути */
    bool next_en;      /* SetNextAVTransportURI + переход по EOF */
    bool takeover_en;  /* Play гасит веб-радио (только при dlna_en) */
    bool vol_en;       /* SetVolume / SetMute меняют громкость */
} omnia_dlna_flags_t;

/* Действия UPnP, которые мы обрабатываем (раздел 5.4a.6). */
typedef enum {
    OMNIA_DLNA_ACT_UNKNOWN = 0,
    OMNIA_DLNA_ACT_REFUSED,              /* перечислены в 5.4a.6 как отказ */
    OMNIA_DLNA_ACT_GET_PROTOCOL_INFO,
    OMNIA_DLNA_ACT_GET_CONNECTION_IDS,
    OMNIA_DLNA_ACT_GET_CONNECTION_INFO,
    OMNIA_DLNA_ACT_SET_AV_URI,
    OMNIA_DLNA_ACT_SET_NEXT_AV_URI,
    OMNIA_DLNA_ACT_PLAY,
    OMNIA_DLNA_ACT_PAUSE,
    OMNIA_DLNA_ACT_STOP,
    OMNIA_DLNA_ACT_GET_TRANSPORT_INFO,
    OMNIA_DLNA_ACT_GET_POSITION_INFO,
    OMNIA_DLNA_ACT_GET_MEDIA_INFO,
    OMNIA_DLNA_ACT_GET_VOLUME,
    OMNIA_DLNA_ACT_SET_VOLUME,
    OMNIA_DLNA_ACT_GET_MUTE,
    OMNIA_DLNA_ACT_SET_MUTE
} omnia_dlna_action_t;

/* Решение шлюза по флагам. NOOP — корректный SOAP-ответ без изменений. */
typedef enum {
    OMNIA_DLNA_GATE_OK = 0,
    OMNIA_DLNA_GATE_NOOP,
    OMNIA_DLNA_GATE_DISABLED,
    OMNIA_DLNA_GATE_REFUSED
} omnia_dlna_gate_t;

/* Разобранный SOAP-запрос. Поля заполняются только при наличии аргумента. */
typedef struct {
    omnia_dlna_action_t action;
    char action_name[OMNIA_DLNA_NAME_CAP];
    bool has_uri;                               /* CurrentURI или NextURI */
    char uri[OMNIA_DLNA_URI_CAP];
    bool has_meta;                              /* CurrentURIMetaData или NextURIMetaData */
    char meta[OMNIA_DLNA_META_CAP];             /* DIDL-Lite, уже декодирован из XML */
    bool has_volume;
    int  volume;                                /* DesiredVolume, 0..100 */
    bool has_mute;
    bool mute;                                  /* DesiredMute */
    const char *err;                            /* причина отказа разбора: body_parse / uri_parse */
} omnia_dlna_soap_req_t;

/* Транспорт и снимок для GetTransportInfo / GetPositionInfo / GetMediaInfo. */
typedef enum {
    OMNIA_DLNA_TS_STOPPED = 0,
    OMNIA_DLNA_TS_PLAYING,
    OMNIA_DLNA_TS_PAUSED,
    OMNIA_DLNA_TS_TRANSITIONING
} omnia_dlna_transport_t;

typedef struct {
    omnia_dlna_transport_t transport;
    char uri[OMNIA_DLNA_URI_CAP];               /* текущий трек */
    char title[OMNIA_DLNA_TITLE_CAP];           /* <dc:title> из DIDL-Lite */
    char artist[OMNIA_DLNA_ARTIST_CAP];         /* <upnp:artist> или <dc:creator> */
    bool next_set;
    char next_uri[OMNIA_DLNA_URI_CAP];          /* SetNextAVTransportURI */
    char next_title[OMNIA_DLNA_TITLE_CAP];
    char next_artist[OMNIA_DLNA_ARTIST_CAP];
    int  volume;                                /* 0..100 */
    bool mute;
} omnia_dlna_status_t;

/* Очередь команд: одно «последнее» состояние. Не блокирует и не теряет
 * SetAVTransportURI при быстрой паре SetAVTransportURI + Play:
 * URI — последний принятый, операция транспорта — последняя принятая. */
typedef enum {
    OMNIA_DLNA_OP_NONE = 0,
    OMNIA_DLNA_OP_PLAY,
    OMNIA_DLNA_OP_PAUSE,
    OMNIA_DLNA_OP_STOP
} omnia_dlna_op_t;

typedef struct {
    bool has_uri;
    char uri[OMNIA_DLNA_URI_CAP];
    char uri_title[OMNIA_DLNA_TITLE_CAP];
    char uri_artist[OMNIA_DLNA_ARTIST_CAP];
    bool has_next;
    char next_uri[OMNIA_DLNA_URI_CAP];
    char next_title[OMNIA_DLNA_TITLE_CAP];
    char next_artist[OMNIA_DLNA_ARTIST_CAP];
    omnia_dlna_op_t op;
    bool has_volume;
    int  volume;
    bool has_mute;
    bool mute;
} omnia_dlna_mailbox_t;

/* ---- Разбор и таблица действий ---- */

/* Разбор SOAP-конверта. xml — NUL-терминированная строка длиной не более
 * OMNIA_DLNA_SOAP_BODY_CAP - 1. false: нет Body, DOCTYPE/ENTITY, переполнение
 * поля или некорректный DesiredVolume. Неизвестное действие — не ошибка
 * разбора: вернётся ACT_UNKNOWN. */
bool omnia_dlna_soap_parse(const char *xml, omnia_dlna_soap_req_t *out);
omnia_dlna_action_t omnia_dlna_action_from_name(const char *name);

/* Заменяет NUL-байты внутри принятого тела на пробел: иначе разбор, идущий по
 * strlen, обрывается раньше CurrentURI. len — число реально принятых байт. */
void omnia_dlna_soap_sanitize(char *buf, size_t len);
const char *omnia_dlna_action_name(omnia_dlna_action_t a);
omnia_dlna_gate_t omnia_dlna_gate(omnia_dlna_action_t a, const omnia_dlna_flags_t *f);
/* Play принимается только при dlna_en и (takeover_en или активном источнике DLNA). */
bool omnia_dlna_play_allowed(const omnia_dlna_flags_t *f, bool source_dlna);
/* Эффективные флаги: при dlna_en == 0 все остальные считаются выключенными. */
omnia_dlna_flags_t omnia_dlna_flags_effective(const omnia_dlna_flags_t *f);

/* DIDL-Lite: значение первого элемента с локальным именем field
 * ("title", "artist"). false, если поля нет или оно не помещается. */
bool omnia_dlna_didl_field(const char *didl, const char *field, char *out, size_t cap);

/* DIDL-Lite одного трека целиком: <dc:title> и <upnp:artist> (пустой или
 * отсутствующий artist — фолбэк на <dc:creator>), значения обрезаны по краям
 * от пробельных символов. Любой из выходов может быть NULL. true, если
 * извлекли хотя бы одно непустое значение. */
bool omnia_dlna_didl_meta(const char *didl,
                          char *title, size_t title_cap,
                          char *artist, size_t artist_cap);

/* ---- Конвертация громкости ----
 * UPnP 0..100 <-> тракт OMNIA −96..0 дБ (линейно). */
float omnia_dlna_volume_to_db(int volume);
int   omnia_dlna_db_to_volume(float db);

/* Строка состояния радио (snapshot: "playing", "paused", "connecting",
 * "buffering", "stopped", "error", ...) → состояние транспорта UPnP. */
omnia_dlna_transport_t omnia_dlna_transport_from_radio_name(const char *state_name);

/* ---- Построение XML ---- */

/* Ответ действия (<u:ActionResponse>) из снимка статуса. len или -1. */
int omnia_dlna_build_action_response(omnia_dlna_action_t a,
                                     const omnia_dlna_status_t *st,
                                     char *out, size_t cap);
/* SOAP Fault с UPnP-кодом (401 Invalid Action, 402 Invalid Args, 501 Action Failed,
 * 701 Playback Failed...). len или -1. */
int omnia_dlna_build_fault(int code, const char *description, char *out, size_t cap);
/* Описание устройства: friendlyName = OMNIA V-CORE. len или -1. */
int omnia_dlna_build_description(const char *uuid, const char *ip,
                                 char *out, size_t cap);
/* Статический SCPD сервиса: "AVTransport", "RenderingControl" или "ConnectionManager". */
const char *omnia_dlna_scpd(const char *service);

/* ---- SSDP ---- */

/* Разбор M-SEARCH: заголовок ST в st_out. false — пакет не M-SEARCH. */
bool omnia_dlna_ssdp_parse_msearch(const char *pkt, char *st_out, size_t cap);
/* Относится ли ST к нашему устройству (ssdp:all, rootdevice, MediaRenderer, сервисы). */
bool omnia_dlna_ssdp_st_matches(const char *st);
/* Unicast-ответ на M-SEARCH. len или -1. */
int omnia_dlna_ssdp_build_reply(const char *st, const char *uuid,
                                const char *location, char *out, size_t cap);
/* NOTIFY ssdp:alive (ssdp:alive или ssdp:byebye). len или -1. */
int omnia_dlna_ssdp_build_notify(const char *nts, const char *uuid,
                                 const char *location, char *out, size_t cap);

/* ---- Очередь (чистая логика, без мьютекса) ---- */
void omnia_dlna_mailbox_init(omnia_dlna_mailbox_t *m);
/* next=true — SetNextAVTransportURI, иначе SetAVTransportURI. false при переполнении. */
bool omnia_dlna_mailbox_set_uri(omnia_dlna_mailbox_t *m, const char *uri,
                                const char *title, bool next);
/* То же, но с отдельным исполнителем (artist может быть NULL → пусто). */
bool omnia_dlna_mailbox_set_uri_meta(omnia_dlna_mailbox_t *m, const char *uri,
                                     const char *title, const char *artist,
                                     bool next);
/* Последняя операция побеждает (Play → Stop = Stop). */
void omnia_dlna_mailbox_set_op(omnia_dlna_mailbox_t *m, omnia_dlna_op_t op);
void omnia_dlna_mailbox_set_volume(omnia_dlna_mailbox_t *m, int volume);
void omnia_dlna_mailbox_set_mute(omnia_dlna_mailbox_t *m, bool mute);

/* ---- Тело веб-API (JSON) ---- */

/* {"key":"dlna_en","on":true} → ключ (без кавычек) и значение. false при ошибке. */
bool omnia_dlna_parse_flag_body(const char *json, char *key, size_t key_cap, bool *on);
/* {"on":true|false}. */
bool omnia_dlna_parse_on(const char *json, bool *on);
/* Ключ из набора dlna_en / next_en / takeover_en / vol_en: применить к флагам. */
bool omnia_dlna_flag_set_by_key(omnia_dlna_flags_t *f, const char *key, bool on);

#endif /* OMNIA_DLNA_PROTO_H */
