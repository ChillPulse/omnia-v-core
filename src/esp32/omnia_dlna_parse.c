/**
 * @file    omnia_dlna_parse.c
 * @brief   Чистые хелперы DLNA (см. omnia_dlna_parse.h). Ни HTTP, ни сокетов:
 *          только строки — поэтому всё это покрыто хост-тестом.
 */

#include "omnia_dlna_parse.h"

#include <stdio.h>
#include <string.h>

/* --- Append-строитель ----------------------------------------------------- */

static void append_bytes(char *out, size_t cap, size_t *len,
                         const char *text, size_t n)
{
    if (!out || cap == 0U || !len) return;
    size_t room = (*len < cap - 1U) ? (cap - 1U) - *len : 0U;
    if (n > room) n = room;
    if (n > 0U) memcpy(out + *len, text, n);
    *len += n;
    out[*len] = '\0';
}

void omnia_dlna_append(char *out, size_t cap, size_t *len, const char *text)
{
    if (!text) return;
    append_bytes(out, cap, len, text, strlen(text));
}

void omnia_dlna_append_escaped(char *out, size_t cap, size_t *len,
                               const char *text)
{
    if (!text) return;
    for (const char *p = text; *p; ++p) {
        const char *ent = NULL;
        switch (*p) {
        case '&': ent = "&amp;"; break;
        case '<': ent = "&lt;"; break;
        case '>': ent = "&gt;"; break;
        case '"': ent = "&quot;"; break;
        case '\'': ent = "&apos;"; break;
        default: break;
        }
        if (ent) {
            append_bytes(out, cap, len, ent, strlen(ent));
        } else {
            append_bytes(out, cap, len, p, 1U);
        }
    }
}

/* --- XML unescape ---------------------------------------------------------- */

static bool entity_value(const char *begin, size_t n, char *decoded)
{
    static const char *names[] = { "amp", "lt", "gt", "quot", "apos" };
    static const char values[] = { '&', '<', '>', '"', '\'' };
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strlen(names[i]) == n && memcmp(begin, names[i], n) == 0) {
            *decoded = values[i];
            return true;
        }
    }
    if (n >= 2U && begin[0] == '#') {
        unsigned long value = 0UL;
        size_t i = 1U;
        bool hex = false;
        if (begin[i] == 'x' || begin[i] == 'X') {
            hex = true;
            ++i;
        }
        if (i >= n) return false;
        for (; i < n; ++i) {
            const char c = begin[i];
            unsigned digit;
            if (c >= '0' && c <= '9') {
                digit = (unsigned)(c - '0');
            } else if (hex && c >= 'a' && c <= 'f') {
                digit = (unsigned)(c - 'a') + 10U;
            } else if (hex && c >= 'A' && c <= 'F') {
                digit = (unsigned)(c - 'A') + 10U;
            } else {
                return false;
            }
            value = value * (hex ? 16UL : 10UL) + digit;
            if (value > 127UL) return false;   /* только ASCII-кодпоинты */
        }
        *decoded = (char)value;
        return true;
    }
    return false;
}

size_t omnia_dlna_xml_unescape(const char *in, char *out, size_t cap)
{
    if (!out || cap == 0U) return 0U;
    out[0] = '\0';
    if (!in) return 0U;
    size_t len = 0U;
    const size_t room = cap - 1U;
    for (const char *p = in; *p && len < room; ++p) {
        char decoded = *p;
        size_t advance = 1U;
        if (*p == '&') {
            const char *semi = strchr(p, ';');
            if (semi && (size_t)(semi - p) <= 10U &&
                entity_value(p + 1, (size_t)(semi - p) - 1U, &decoded)) {
                advance = (size_t)(semi - p) + 1U;
            }
        }
        out[len++] = decoded;
        p += advance - 1U;
    }
    out[len] = '\0';
    return len;
}

/* --- Поиск по XML ------------------------------------------------------------ */

bool omnia_dlna_xml_param(const char *body, const char *tag,
                          char *out, size_t cap)
{
    if (!body || !tag || !out || cap == 0U) return false;
    out[0] = '\0';
    char open[64];
    char close_tag[72];
    const int on = snprintf(open, sizeof(open), "<%s", tag);
    const int cn = snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    if (on < 0 || cn < 0 || (size_t)on >= sizeof(open) ||
        (size_t)cn >= sizeof(close_tag)) {
        return false;
    }
    const char *p = strstr(body, open);
    while (p) {
        const char after = p[on];
        if (after == '>' || after == ' ' || after == '\t' ||
            after == '\r' || after == '\n' || after == '/') {
            break;
        }
        p = strstr(p + 1, open);
    }
    if (!p) return false;
    const char *gt = strchr(p + on, '>');
    if (!gt) return false;
    const char *content = gt + 1;
    if (*content == '<') {           /* пустой элемент <tag/> или <tag></tag> */
        const char *close = strstr(content, close_tag);
        if (!close || close != content) return true;  /* пустое значение */
        return true;
    }
    const char *close = strstr(content, close_tag);
    if (!close) return false;
    const size_t n = (size_t)(close - content);
    /* Unescape напрямую в out, ограничиваясь длиной содержимого. */
    size_t len = 0U;
    const size_t room = cap - 1U;
    for (size_t i = 0U; i < n && len < room;) {
        const char c = content[i];
        char decoded = c;
        size_t advance = 1U;
        if (c == '&') {
            const char *semi = memchr(content + i, ';', n - i);
            if (semi && (size_t)(semi - (content + i)) <= 10U &&
                entity_value(content + i + 1,
                             (size_t)(semi - (content + i)) - 1U, &decoded)) {
                advance = (size_t)(semi - (content + i)) + 1U;
            }
        }
        out[len++] = decoded;
        i += advance;
    }
    out[len] = '\0';
    return true;
}

/* --- SOAP action ------------------------------------------------------------- */

bool omnia_dlna_soap_action(const char *body, char *out, size_t cap)
{
    if (!body || !out || cap == 0U) return false;
    out[0] = '\0';
    for (const char *p = body; *p; ++p) {
        if (*p != '<') continue;
        const char *name = p + 1;
        if (*name == '?' || *name == '!' || *name == '/') continue;
        /* Токен до '>', пробела или '/'. */
        const char *end = name;
        while (*end && *end != '>' && *end != ' ' && *end != '\t' &&
               *end != '\r' && *end != '\n' && *end != '/') {
            ++end;
        }
        const char *colon = NULL;
        for (const char *q = name; q < end; ++q) {
            if (*q == ':') colon = q;
        }
        const char *action = colon ? colon + 1 : name;
        const size_t n = (size_t)(end - action);
        if (n == 0U) continue;
        /* Оболочка SOAP — не действие. */
        if ((n == 8U && memcmp(action, "Envelope", 8U) == 0) ||
            (n == 4U && memcmp(action, "Header", 4U) == 0) ||
            (n == 4U && memcmp(action, "Body", 4U) == 0) ||
            (n == 5U && memcmp(action, "Fault", 5U) == 0)) {
            continue;
        }
        if (n >= cap) return false;
        memcpy(out, action, n);
        out[n] = '\0';
        return true;
    }
    return false;
}

bool omnia_dlna_action_from_soapaction(const char *header, char *out, size_t cap)
{
    if (!header || !out || cap == 0U) return false;
    out[0] = '\0';
    const char *hash = strchr(header, '#');
    const char *begin = hash ? hash + 1 : header;
    while (*begin == '"' || *begin == ' ' || *begin == '\t') ++begin;
    const char *end = begin;
    while (*end && *end != '"' && *end != ' ' && *end != '\t' &&
           *end != '\r' && *end != '\n') {
        ++end;
    }
    const size_t n = (size_t)(end - begin);
    if (n == 0U || n >= cap) return false;
    memcpy(out, begin, n);
    out[n] = '\0';
    return true;
}

/* --- DIDL-Lite ----------------------------------------------------------------- */

bool omnia_dlna_didl_title_artist(const char *meta,
                                  char *title, size_t title_cap,
                                  char *artist, size_t artist_cap)
{
    if (title && title_cap > 0U) title[0] = '\0';
    if (artist && artist_cap > 0U) artist[0] = '\0';
    if (!meta) return false;
    static const char *const title_tags[] = { "dc:title", "title" };
    static const char *const artist_tags[] = {
        "dc:creator", "upnp:artist", "artist",
    };
    bool found = false;
    if (title && title_cap > 0U) {
        for (size_t i = 0U; i < sizeof(title_tags) / sizeof(title_tags[0]); ++i) {
            if (omnia_dlna_xml_param(meta, title_tags[i], title, title_cap) &&
                title[0] != '\0') {
                found = true;
                break;
            }
        }
    }
    if (artist && artist_cap > 0U) {
        for (size_t i = 0U; i < sizeof(artist_tags) / sizeof(artist_tags[0]); ++i) {
            if (omnia_dlna_xml_param(meta, artist_tags[i], artist, artist_cap) &&
                artist[0] != '\0') {
                found = true;
                break;
            }
        }
    }
    return found;
}

/* --- Громкость / время ---------------------------------------------------------- */

uint8_t omnia_dlna_db_to_percent(float db)
{
    float pct = (db - OMNIA_DLNA_VOLUME_MIN_DB) * 100.0f /
                (OMNIA_DLNA_VOLUME_MAX_DB - OMNIA_DLNA_VOLUME_MIN_DB);
    if (pct < 0.0f) pct = 0.0f;
    if (pct > 100.0f) pct = 100.0f;
    return (uint8_t)(pct + 0.5f);
}

float omnia_dlna_percent_to_db(uint8_t percent)
{
    if (percent > 100U) percent = 100U;
    return OMNIA_DLNA_VOLUME_MIN_DB +
           (float)percent * (OMNIA_DLNA_VOLUME_MAX_DB -
                             OMNIA_DLNA_VOLUME_MIN_DB) / 100.0f;
}

void omnia_dlna_format_time(uint32_t seconds, char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    (void)snprintf(out, cap, "%lu:%02lu:%02lu",
                   (unsigned long)(seconds / 3600U),
                   (unsigned long)((seconds % 3600U) / 60U),
                   (unsigned long)(seconds % 60U));
}

/* --- SSDP ------------------------------------------------------------------------ */

static char lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

bool omnia_dlna_ssdp_is_msearch(const char *request)
{
    return request && strncmp(request, "M-SEARCH", 8U) == 0;
}

bool omnia_dlna_ssdp_header(const char *request, const char *name,
                            char *out, size_t cap)
{
    if (!request || !name || !out || cap == 0U) return false;
    out[0] = '\0';
    const size_t name_len = strlen(name);
    const char *line = request;
    while (*line) {
        /* Сравнить имя заголовка (без учёта регистра) + ':'. */
        size_t i = 0U;
        while (i < name_len && line[i] &&
               lower_ascii(line[i]) == lower_ascii(name[i])) {
            ++i;
        }
        if (i == name_len && line[i] == ':') {
            const char *value = line + i + 1;
            while (*value == ' ' || *value == '\t') ++value;
            const char *end = value;
            while (*end && *end != '\r' && *end != '\n') ++end;
            while (end > value && (end[-1] == ' ' || end[-1] == '\t')) --end;
            size_t n = (size_t)(end - value);
            if (n >= cap) n = cap - 1U;
            memcpy(out, value, n);
            out[n] = '\0';
            return true;
        }
        const char *nl = strchr(line, '\n');
        if (!nl) break;
        line = nl + 1;
    }
    return false;
}

bool omnia_dlna_ssdp_st_matches(const char *st, const char *udn_with_prefix)
{
    if (!st) return false;
    static const char *const targets[] = {
        "upnp:rootdevice",
        OMNIA_DLNA_DEVICE_TYPE,
        OMNIA_DLNA_AV_TRANSPORT_TYPE,
        OMNIA_DLNA_RENDERING_CONTROL_TYPE,
        OMNIA_DLNA_CONNECTION_MANAGER_TYPE,
        "ssdp:all",
    };
    for (size_t i = 0U; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        if (strcmp(st, targets[i]) == 0) return true;
    }
    return udn_with_prefix && strcmp(st, udn_with_prefix) == 0;
}

/* --- Чистые политики EOF / автозапуска / SSDP-интерфейса -------------------- */

omnia_dlna_eof_action_t omnia_dlna_on_track_finished(bool has_next_uri)
{
    return has_next_uri ? OMNIA_DLNA_EOF_PLAY_NEXT : OMNIA_DLNA_EOF_STOP;
}

bool omnia_radio_should_save_autostart(bool save_last_requested,
                                       bool is_dlna_url)
{
    return save_last_requested && !is_dlna_url;
}

bool omnia_radio_is_natural_http_eof(bool finite_track, int http_status,
                                      int body_result, bool received_audio)
{
    return finite_track && http_status >= 200 && http_status < 300 &&
           body_result == 0 && received_audio;
}

bool omnia_radio_should_autoheal_on_eof(bool finite_track, bool http_ok,
                                         int body_result, bool received_audio)
{
    if (finite_track) return false;
    if (http_ok && body_result == 0 && received_audio) return true;
    return true;
}

omnia_dlna_ssdp_if_t omnia_dlna_ssdp_bind_interface(bool sta_has_ip,
                                                     bool sta_up,
                                                     bool ap_up)
{
    if (sta_has_ip && sta_up) return OMNIA_SSDP_IF_STA;
    if (ap_up) return OMNIA_SSDP_IF_AP;
    return OMNIA_SSDP_IF_NONE;
}
