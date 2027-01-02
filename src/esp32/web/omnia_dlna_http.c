/* HTTP/SOAP-слой DLNA DMR (порт 80, раздел 5.4a.1).
 *
 * ЖЁСТКИЕ ИНВАРИАНТЫ (проверяются tests/test_project_contract.py):
 *  - этот файл НЕ вызывает функции радио-модуля и AT32-моста;
 *  - НЕ ждёт мьютексы бессрочно: только постановка в очередь и чтение
 *    кэша статуса с нулевым таймаутом (при занятости — прошлый снимок);
 *  - каждый ответ с Connection: close. */

#include "omnia_dlna_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "omnia_dlna.h"
#include "omnia_dlna_proto.h"

#define DLNA_HTTP_TAG "omnia_dlna_http"
#define DLNA_XML_CT   "text/xml; charset=\"utf-8\""

static EXT_RAM_BSS_ATTR char s_dlna_soap_in[OMNIA_DLNA_SOAP_BODY_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_soap_out[OMNIA_DLNA_SOAP_OUT_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_desc[2048];
static EXT_RAM_BSS_ATTR omnia_dlna_soap_req_t s_dlna_req;
/* Только httpd: последний целый снимок сохраняется при занятом мьютексе задачи DLNA. */
static EXT_RAM_BSS_ATTR omnia_dlna_status_t s_dlna_st;

typedef struct {
    char action[OMNIA_DLNA_NAME_CAP];
    size_t got;
    const char *uri;  /* NULL, если URI в запросе нет; пустая строка — очистка */
} dlna_request_log_t;

/* Ровно одна строка для каждого запроса к маршрутам с префиксом /dlna/. */
static void log_request(httpd_req_t *req, const dlna_request_log_t *info, const char *status)
{
    if (info->uri != NULL) {
        ESP_LOGI(DLNA_HTTP_TAG, "%s SOAPAction=%s content_len=%u got=%u code=%.3s uri=%.96s",
                 req->uri, info->action, (unsigned)req->content_len, (unsigned)info->got,
                 status, info->uri);
    } else {
        ESP_LOGI(DLNA_HTTP_TAG, "%s SOAPAction=%s content_len=%u got=%u code=%.3s",
                 req->uri, info->action, (unsigned)req->content_len, (unsigned)info->got,
                 status);
    }
}

static esp_err_t send_xml(httpd_req_t *req, const char *status, const char *body, ssize_t len,
                          const dlna_request_log_t *info)
{
    log_request(req, info, status);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, DLNA_XML_CT);
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    return httpd_resp_send(req, body, len);
}

static esp_err_t send_500(httpd_req_t *req, const dlna_request_log_t *info)
{
    log_request(req, info, "500");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    return httpd_resp_send_500(req);
}

/* Ошибка SOAP: в UART — действие, код UPnP, причина (why) и HTTP-статус.
 * act — имя действия или "?" до разбора. */
static esp_err_t soap_fault(httpd_req_t *req, const char *status, int code, const char *desc,
                            const char *act, const char *why, const dlna_request_log_t *info)
{
    ESP_LOGW(DLNA_HTTP_TAG, "SOAP %s: отказ UPnP %d (%s), причина %s, HTTP %s",
             act ? act : "?", code, desc ? desc : "", why ? why : "?", status);
    const int n = omnia_dlna_build_fault(code, desc, s_dlna_soap_out, sizeof(s_dlna_soap_out));
    if (n < 0) return send_500(req, info);
    return send_xml(req, status, s_dlna_soap_out, n, info);
}

static esp_err_t dlna_not_found(httpd_req_t *req, const dlna_request_log_t *info)
{
    log_request(req, info, "404");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    return httpd_resp_send_404(req);
}

static esp_err_t h_description(httpd_req_t *req)
{
    const dlna_request_log_t info = { .action = "-" };
    omnia_dlna_flags_t f;
    omnia_dlna_get_flags(&f);
    if (!f.dlna_en) return dlna_not_found(req, &info);

    char uuid[40];
    char ip[16];
    omnia_dlna_get_identity(uuid, sizeof(uuid), ip, sizeof(ip));
    const int n = omnia_dlna_build_description(uuid, ip, s_dlna_desc, sizeof(s_dlna_desc));
    if (n < 0) return send_500(req, &info);
    return send_xml(req, "200 OK", s_dlna_desc, n, &info);
}

/* user_ctx — имя сервиса: "AVTransport", "RenderingControl", "ConnectionManager". */
static esp_err_t h_scpd(httpd_req_t *req)
{
    const dlna_request_log_t info = { .action = "-" };
    omnia_dlna_flags_t f;
    omnia_dlna_get_flags(&f);
    const char *body = omnia_dlna_scpd((const char *)req->user_ctx);
    if (!f.dlna_en || body == NULL) return dlna_not_found(req, &info);
    return send_xml(req, "200 OK", body, (ssize_t)strlen(body), &info);
}

/* Название и исполнитель раздельно из DIDL-Lite (для «Сейчас играет»):
 * <dc:title> и <upnp:artist> с фолбэком на <dc:creator> — внутри proto. */
static void build_meta(const omnia_dlna_soap_req_t *r,
                       char *title, size_t title_cap,
                       char *artist, size_t artist_cap)
{
    title[0] = '\0';
    artist[0] = '\0';
    if (r->has_meta) {
        (void)omnia_dlna_didl_meta(r->meta, title, title_cap, artist, artist_cap);
    }
}

/* Строка до LF (CR отбрасывается); символы сверх cap-1 отбрасываются. */
static bool recv_line(httpd_req_t *req, char *line, size_t cap)
{
    size_t n = 0U;
    for (;;) {
        char c = 0;
        if (httpd_req_recv(req, &c, 1) <= 0) return false;
        if (c == '\n') break;
        if (c != '\r' && n + 1U < cap) line[n++] = c;
    }
    line[n] = '\0';
    return true;
}

/* Transfer-Encoding: chunked (RFC 7230, 4.1): hex-размер, данные, CRLF; нулевой чанк,
 * затем трейлеры до пустой строки. Начало тела — в s_dlna_soap_in (до cap-1),
 * хвост читается и сбрасывается. false — обрыв сокета или неверный формат. */
static bool read_chunked(httpd_req_t *req, size_t *got_out, size_t *total_out)
{
    const size_t cap = sizeof(s_dlna_soap_in) - 1U;
    char line[32];
    char drop[256];
    size_t got = 0U;
    size_t total = 0U;
    *got_out = 0U;
    for (;;) {
        if (!recv_line(req, line, sizeof(line))) return false;
        char *end = NULL;
        const unsigned long sz = strtoul(line, &end, 16);
        if (end == line || sz > (1UL << 24)) return false;   /* нет hex-цифр или чанк > 16 МиБ */
        if (sz == 0UL) break;
        size_t left = (size_t)sz;
        total += left;
        while (left > 0U) {
            const bool keep = got < cap;
            const size_t space = keep ? cap - got : sizeof(drop);
            const size_t want = (left < space) ? left : space;
            const int r = httpd_req_recv(req, keep ? (s_dlna_soap_in + got) : drop, want);
            if (r <= 0) return false;
            if (keep) {
                got += (size_t)r;
                *got_out = got;  /* при обрыве сокета лог покажет принятые байты */
            }
            left -= (size_t)r;
        }
        if (!recv_line(req, line, sizeof(line)) || line[0] != '\0') return false;   /* CRLF после данных */
    }
    for (;;) {
        if (!recv_line(req, line, sizeof(line))) return false;
        if (line[0] == '\0') break;
    }
    *got_out = got;
    *total_out = total;
    return true;
}

static bool has_chunked_token(const char *v)
{
    static const char kw[] = "chunked";
    const size_t kl = sizeof(kw) - 1U;
    for (size_t i = 0U; v[i] != '\0'; ++i) {
        size_t j = 0U;
        while (j < kl && v[i + j] != '\0') {
            char c = v[i + j];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (c != kw[j]) break;
            ++j;
        }
        if (j == kl) return true;
    }
    return false;
}

static bool is_chunked(httpd_req_t *req)
{
    char te[48];
    if (httpd_req_get_hdr_value_str(req, "Transfer-Encoding", te, sizeof(te)) != ESP_OK) return false;
    return has_chunked_token(te);
}

/* Имя из HTTP SOAPAction читаем до тела: при ошибке разбора оно всё равно попадёт в лог. */
static void soap_action_name(httpd_req_t *req, char out[OMNIA_DLNA_NAME_CAP])
{
    char header[128];
    out[0] = '?';
    out[1] = '\0';
    if (httpd_req_get_hdr_value_str(req, "SOAPAction", header, sizeof(header)) != ESP_OK) return;
    const char *name = strrchr(header, '#');
    if (name == NULL) return;
    ++name;
    size_t n = 0U;
    while (n + 1U < OMNIA_DLNA_NAME_CAP && name[n] != '\0' && name[n] != '"' &&
           name[n] != '\'' && name[n] != ' ' && name[n] != '\t') ++n;
    if (n > 0U) {
        memcpy(out, name, n);
        out[n] = '\0';
    }
}

static esp_err_t h_control(httpd_req_t *req)
{
    dlna_request_log_t info = { .action = "?" };
    soap_action_name(req, info.action);
    omnia_dlna_flags_t f;
    omnia_dlna_get_flags(&f);
    if (!f.dlna_en) return dlna_not_found(req, &info);

    size_t total = req->content_len;   /* при Transfer-Encoding: chunked заголовка нет: 0 */
    if (is_chunked(req)) {
        if (!read_chunked(req, &info.got, &total)) {
            return soap_fault(req, "400 Bad Request", 402, "Invalid Args", info.action, "recv", &info);
        }
    } else if (total > 0U) {
        /* Тело длиннее буфера не отвергаем: держим начало (там InstanceID и CurrentURI),
         * хвост (обычно гигантский CurrentURIMetaData) сбрасываем. Усечённые метаданные
         * станут best-effort в omnia_dlna_soap_parse(); URI без закрытия — ошибка. */
        const size_t keep = (total < sizeof(s_dlna_soap_in) - 1U) ? total : sizeof(s_dlna_soap_in) - 1U;
        while (info.got < keep) {
            const int r = httpd_req_recv(req, s_dlna_soap_in + info.got, keep - info.got);
            if (r <= 0) {
                return soap_fault(req, "400 Bad Request", 402, "Invalid Args", info.action, "recv", &info);
            }
            info.got += (size_t)r;
        }
        if (total > keep) {
            char drop[256];
            size_t left = total - keep;
            ESP_LOGW(DLNA_HTTP_TAG, "SOAP: тело %u Б длиннее буфера %u Б, хвост сброшен",
                     (unsigned)total, (unsigned)keep);
            while (left > 0U) {
                const size_t want = (left < sizeof(drop)) ? left : sizeof(drop);
                const int r = httpd_req_recv(req, drop, want);
                if (r <= 0) {
                    return soap_fault(req, "400 Bad Request", 402, "Invalid Args", info.action, "recv", &info);
                }
                left -= (size_t)r;
            }
        }
    }
    if (total == 0U) {
        return soap_fault(req, "400 Bad Request", 402, "Invalid Args", info.action, "empty_body", &info);
    }
    omnia_dlna_soap_sanitize(s_dlna_soap_in, info.got);   /* NUL внутри тела → пробел */
    s_dlna_soap_in[info.got] = '\0';

    omnia_dlna_soap_req_t *r = &s_dlna_req;
    const bool parsed = omnia_dlna_soap_parse(s_dlna_soap_in, r);
    if (info.action[0] == '?' && r->action_name[0] != '\0') {
        memcpy(info.action, r->action_name, sizeof(info.action));
    }
    if (r->has_uri) info.uri = r->uri;
    if (!parsed) {
        return soap_fault(req, "500 Internal Server Error", 402, "Invalid Args", info.action,
                          r->err ? r->err : "body_parse", &info);
    }

    const omnia_dlna_gate_t gate = omnia_dlna_gate(r->action, &f);
    if (gate == OMNIA_DLNA_GATE_REFUSED || gate == OMNIA_DLNA_GATE_DISABLED) {
        return soap_fault(req, "500 Internal Server Error", 401, "Invalid Action", r->action_name, "gate", &info);
    }

    bool posted = true;
    switch (r->action) {
    case OMNIA_DLNA_ACT_SET_AV_URI:
    case OMNIA_DLNA_ACT_SET_NEXT_AV_URI: {
        const bool next = (r->action == OMNIA_DLNA_ACT_SET_NEXT_AV_URI);
        if (!r->has_uri || r->uri[0] == '\0') {
            /* Штатный сброс (Symfonium шлёт пустой SetAVTransportURI перед треком).
             * Без 402 и без WARN: очистка URI (+ STOP, если играл DLNA-трек)
             * или очистка очереди NextURI. Решение о STOP — в omnia_dlna.c. */
            posted = omnia_dlna_post_uri_meta("", "", "", next);
            if (posted && !next) posted = omnia_dlna_post_op(OMNIA_DLNA_OP_STOP);
            break;
        }
        char title[OMNIA_DLNA_TITLE_CAP];
        char artist[OMNIA_DLNA_ARTIST_CAP];
        build_meta(r, title, sizeof(title), artist, sizeof(artist));
        posted = omnia_dlna_post_uri_meta(r->uri, title, artist, next);
        break;
    }
    case OMNIA_DLNA_ACT_PLAY:
        posted = omnia_dlna_post_op(OMNIA_DLNA_OP_PLAY);
        break;
    case OMNIA_DLNA_ACT_PAUSE:
        posted = omnia_dlna_post_op(OMNIA_DLNA_OP_PAUSE);
        break;
    case OMNIA_DLNA_ACT_STOP:
        posted = omnia_dlna_post_op(OMNIA_DLNA_OP_STOP);
        break;
    case OMNIA_DLNA_ACT_SET_VOLUME:
        if (gate == OMNIA_DLNA_GATE_OK && r->has_volume) {
            posted = omnia_dlna_post_volume(r->volume);
            /* Снимок — сразу: немедленный GetVolume с телефона не должен
             * возвращать старое значение и дёргать ползунок назад. */
            if (posted) (void)omnia_dlna_optimistic_volume(r->volume);
        }
        break;
    case OMNIA_DLNA_ACT_SET_MUTE:
        if (gate == OMNIA_DLNA_GATE_OK && r->has_mute) {
            posted = omnia_dlna_post_mute(r->mute);
            if (posted) (void)omnia_dlna_optimistic_mute(r->mute);
        }
        break;
    default:
        break;
    }
    if (!posted) {
        /* 503 только если изменяющая команда действительно не попала в очередь. */
        return soap_fault(req, "503 Service Unavailable", 501, "Action Failed",
                          r->action_name, "busy", &info);
    }

    /* При занятом s_mtx status_copy не меняет out: httpd отдаёт предыдущую
     * атомарную копию (изначально STOPPED), не ложный 503 на read-only опрос. */
    (void)omnia_dlna_status_copy(&s_dlna_st);
    const int n = omnia_dlna_build_action_response(r->action, &s_dlna_st,
                                                   s_dlna_soap_out, sizeof(s_dlna_soap_out));
    if (n < 0) return send_500(req, &info);
    return send_xml(req, "200 OK", s_dlna_soap_out, n, &info);
}

esp_err_t omnia_dlna_http_register(httpd_handle_t server)
{
    static const httpd_uri_t routes[] = {
        { .uri = "/dlna/description.xml",     .method = HTTP_GET,  .handler = h_description, .user_ctx = NULL },
        { .uri = "/dlna/AVTransport.xml",     .method = HTTP_GET,  .handler = h_scpd,        .user_ctx = (void *)"AVTransport" },
        { .uri = "/dlna/RenderingControl.xml", .method = HTTP_GET, .handler = h_scpd,        .user_ctx = (void *)"RenderingControl" },
        { .uri = "/dlna/ConnectionManager.xml", .method = HTTP_GET, .handler = h_scpd,       .user_ctx = (void *)"ConnectionManager" },
        { .uri = "/dlna/ctl/AVTransport",     .method = HTTP_POST, .handler = h_control,     .user_ctx = NULL },
        { .uri = "/dlna/ctl/RenderingControl", .method = HTTP_POST, .handler = h_control,    .user_ctx = NULL },
        { .uri = "/dlna/ctl/ConnectionManager", .method = HTTP_POST, .handler = h_control,   .user_ctx = NULL },
    };
    for (size_t i = 0U; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        const esp_err_t err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
