/* Чистая логика DLNA DMR (OMNIA V-CORE), раздел 5.4a. См. заголовок. */

#include "omnia_dlna_proto.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Служебные функции XML                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *b;
    size_t cap;
    size_t len;
    bool   ok;
} wr_t;

static void wr_init(wr_t *w, char *b, size_t cap)
{
    w->b = b;
    w->cap = cap;
    w->len = 0U;
    w->ok = (b != NULL && cap > 0U);
    if (w->ok) w->b[0] = '\0';
}

static void wr_s(wr_t *w, const char *s)
{
    if (!w->ok) return;
    const size_t n = strlen(s);
    if (w->len + n + 1U > w->cap) { w->ok = false; return; }
    memcpy(w->b + w->len, s, n);
    w->len += n;
    w->b[w->len] = '\0';
}

static void wr_esc(wr_t *w, const char *s)
{
    for (; w->ok && *s; ++s) {
        switch (*s) {
        case '&':  wr_s(w, "&amp;");  break;
        case '<':  wr_s(w, "&lt;");   break;
        case '>':  wr_s(w, "&gt;");   break;
        case '"':  wr_s(w, "&quot;"); break;
        case '\'': wr_s(w, "&apos;"); break;
        default: {
            char one[2] = { *s, '\0' };
            wr_s(w, one);
            break;
        }
        }
    }
}

static int wr_result(const wr_t *w)
{
    return w->ok ? (int)w->len : -1;
}

/* Длина имени тега, начинающегося с p (p — символ после '<'). */
static size_t tag_name_len(const char *p)
{
    size_t n = 0U;
    while (p[n] != '\0' && p[n] != ' ' && p[n] != '>' && p[n] != '/' &&
           p[n] != '\t' && p[n] != '\r' && p[n] != '\n') {
        ++n;
    }
    return n;
}

/* Локальная часть имени (без префикса «ns:»). */
static const char *local_part(const char *name, size_t len, size_t *llen)
{
    size_t start = 0U;
    for (size_t i = 0U; i < len; ++i) {
        if (name[i] == ':') start = i + 1U;
    }
    *llen = len - start;
    return name + start;
}

/* Числовая ссылка &#NNN; или &#xHHH; → кодовая точка. e указывает на символ
 * после '&', el — длина до ';'. Невалидная ссылка (пусто, слишком длинно,
 * 0, суррогаты, больше U+10FFFF) — ошибка. */
static bool parse_char_ref(const char *e, size_t el, uint32_t *cp)
{
    if (el < 2U || e[0] != '#') return false;
    size_t i = 1U;
    unsigned base = 10U;
    size_t max_digits = 7U;
    if (e[1] == 'x' || e[1] == 'X') {
        base = 16U;
        max_digits = 6U;
        i = 2U;
    }
    const size_t nd = el - i;
    if (nd == 0U || nd > max_digits) return false;
    uint32_t v = 0U;
    for (; i < el; ++i) {
        const char c = e[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (base == 16U && c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10U;
        else if (base == 16U && c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10U;
        else return false;
        v = v * base + d;
    }
    if (v == 0U || v > 0x10FFFFU || (v >= 0xD800U && v <= 0xDFFFU)) return false;
    *cp = v;
    return true;
}

/* Кодирование кодовой точки в UTF-8; возвращает число байт (1..4). */
static size_t utf8_put(uint32_t cp, char *out)
{
    if (cp < 0x80U) {
        out[0] = (char)cp;
        return 1U;
    }
    if (cp < 0x800U) {
        out[0] = (char)(0xC0U | (cp >> 6));
        out[1] = (char)(0x80U | (cp & 0x3FU));
        return 2U;
    }
    if (cp < 0x10000U) {
        out[0] = (char)(0xE0U | (cp >> 12));
        out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (cp & 0x3FU));
        return 3U;
    }
    out[0] = (char)(0xF0U | (cp >> 18));
    out[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[3] = (char)(0x80U | (cp & 0x3FU));
    return 4U;
}

/* Декодирование XML-сущностей: пять именованных и числовые &#NNN; / &#xHHH; (UTF-8).
 * strict=true: неизвестная или невалидная сущность — ошибка (URI, громкость, SOAP).
 * strict=false: «голый» & и неизвестная сущность остаются литералом (DIDL-Lite,
 * который контроллеры присылают в разных кодировках). */
static bool decode_entities(const char *src, size_t n, char *dst, size_t cap, bool strict)
{
    size_t o = 0U;
    for (size_t i = 0U; i < n; ) {
        if (src[i] != '&') {
            if (o + 1U >= cap) return false;
            dst[o++] = src[i++];
            continue;
        }
        const char *semi = memchr(src + i, ';', n - i);
        if (!semi) {
            if (strict) return false;
            if (o + 1U >= cap) return false;
            dst[o++] = '&';
            i += 1U;
            continue;
        }
        const size_t el = (size_t)(semi - (src + i)) - 1U;
        const char *e = src + i + 1U;
        char out[4];
        size_t olen = 1U;
        size_t next = (size_t)(semi - src) + 1U;
        if (el == 3U && memcmp(e, "amp", 3) == 0)       out[0] = '&';
        else if (el == 2U && memcmp(e, "lt", 2) == 0)   out[0] = '<';
        else if (el == 2U && memcmp(e, "gt", 2) == 0)   out[0] = '>';
        else if (el == 4U && memcmp(e, "quot", 4) == 0) out[0] = '"';
        else if (el == 4U && memcmp(e, "apos", 4) == 0) out[0] = '\'';
        else {
            uint32_t cp = 0U;
            if (el > 0U && e[0] == '#' && parse_char_ref(e, el, &cp)) {
                olen = utf8_put(cp, out);
            } else {
                if (strict) return false;
                out[0] = '&';                 /* литерал: дальше разбираем как обычный текст */
                next = i + 1U;
            }
        }
        if (o + olen >= cap) return false;
        memcpy(dst + o, out, olen);
        o += olen;
        i = next;
    }
    if (o >= cap) return false;
    dst[o] = '\0';
    return true;
}

/* Сравнение имён без учёта регистра (XML-имена в SOAP контроллеры пишут по-разному). */
static bool ieq_len(const char *a, size_t al, const char *b, size_t bl)
{
    if (al != bl) return false;
    for (size_t i = 0U; i < al; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

void omnia_dlna_soap_sanitize(char *buf, size_t len)
{
    if (!buf) return;
    for (size_t i = 0U; i < len; ++i) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
}

/* Ищет первый открывающий тег с локальным именем want (без учёта регистра и
 * префикса), начиная с p. Возвращает указатель на '>' в конце тега; на '<' — через lt_out. */
static const char *find_open(const char *p, const char *want, const char **lt_out)
{
    const size_t wl = strlen(want);
    for (const char *lt = strchr(p, '<'); lt != NULL; lt = strchr(lt + 1, '<')) {
        if (lt[1] == '/' || lt[1] == '?' || lt[1] == '!') continue;
        size_t nl = tag_name_len(lt + 1);
        size_t ll = 0U;
        const char *ln = local_part(lt + 1, nl, &ll);
        if (ieq_len(ln, ll, want, wl)) {
            const char *gt = strchr(lt, '>');
            if (!gt) return NULL;
            if (lt_out) *lt_out = lt;
            return gt;
        }
    }
    return NULL;
}

/* Сначала внутри элемента действия (from), затем по всему конверту (xml):
 * порядок полей и вложенность у контроллеров не фиксированы. */
static const char *find_open_any(const char *from, const char *xml, const char *want,
                                 const char **lt_out)
{
    const char *gt = find_open(from, want, lt_out);
    if (!gt) gt = find_open(xml, want, lt_out);
    return gt;
}

/* Текст элемента от from до следующего '<' с декодированием сущностей. */
static bool capture_text(const char *from, char *dst, size_t cap, bool strict)
{
    const char *lt = strchr(from, '<');
    if (!lt) return false;
    return decode_entities(from, (size_t)(lt - from), dst, cap, strict);
}

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return p;
}

static bool ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* ------------------------------------------------------------------ */
/* Таблица действий                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    omnia_dlna_action_t act;
} action_entry_t;

static const action_entry_t k_actions[] = {
    { "GetProtocolInfo",       OMNIA_DLNA_ACT_GET_PROTOCOL_INFO },
    { "GetCurrentConnectionIDs", OMNIA_DLNA_ACT_GET_CONNECTION_IDS },
    { "GetCurrentConnectionInfo", OMNIA_DLNA_ACT_GET_CONNECTION_INFO },
    { "SetAVTransportURI",     OMNIA_DLNA_ACT_SET_AV_URI },
    { "SetNextAVTransportURI", OMNIA_DLNA_ACT_SET_NEXT_AV_URI },
    { "Play",                  OMNIA_DLNA_ACT_PLAY },
    { "Pause",                 OMNIA_DLNA_ACT_PAUSE },
    { "Stop",                  OMNIA_DLNA_ACT_STOP },
    { "GetTransportInfo",      OMNIA_DLNA_ACT_GET_TRANSPORT_INFO },
    { "GetPositionInfo",       OMNIA_DLNA_ACT_GET_POSITION_INFO },
    { "GetMediaInfo",          OMNIA_DLNA_ACT_GET_MEDIA_INFO },
    { "GetVolume",             OMNIA_DLNA_ACT_GET_VOLUME },
    { "SetVolume",             OMNIA_DLNA_ACT_SET_VOLUME },
    { "GetMute",               OMNIA_DLNA_ACT_GET_MUTE },
    { "SetMute",               OMNIA_DLNA_ACT_SET_MUTE },
    /* Отказ сразу (раздел 5.4a.6): GENA, ContentDirectory, Seek и остальные. */
    { "Seek",                  OMNIA_DLNA_ACT_REFUSED },
    { "Next",                  OMNIA_DLNA_ACT_REFUSED },
    { "Previous",              OMNIA_DLNA_ACT_REFUSED },
    { "Record",                OMNIA_DLNA_ACT_REFUSED },
    { "StartRecording",        OMNIA_DLNA_ACT_REFUSED },
    { "StopRecording",         OMNIA_DLNA_ACT_REFUSED },
    { "SetPlayMode",           OMNIA_DLNA_ACT_REFUSED },
    { "PrepareForConnection",  OMNIA_DLNA_ACT_REFUSED },
    { "ConnectionComplete",    OMNIA_DLNA_ACT_REFUSED },
    { "SelectPreset",          OMNIA_DLNA_ACT_REFUSED },
    { "SetEQ",                 OMNIA_DLNA_ACT_REFUSED },
    { "GetEQ",                 OMNIA_DLNA_ACT_REFUSED },
    { "SetLoudness",           OMNIA_DLNA_ACT_REFUSED },
    { "GetLoudness",           OMNIA_DLNA_ACT_REFUSED },
    { "Browse",                OMNIA_DLNA_ACT_REFUSED },
    { "Search",                OMNIA_DLNA_ACT_REFUSED },
};

omnia_dlna_action_t omnia_dlna_action_from_name(const char *name)
{
    if (!name) return OMNIA_DLNA_ACT_UNKNOWN;
    for (size_t i = 0U; i < sizeof(k_actions) / sizeof(k_actions[0]); ++i) {
        if (strcmp(name, k_actions[i].name) == 0) return k_actions[i].act;
    }
    return OMNIA_DLNA_ACT_UNKNOWN;
}

const char *omnia_dlna_action_name(omnia_dlna_action_t a)
{
    for (size_t i = 0U; i < sizeof(k_actions) / sizeof(k_actions[0]); ++i) {
        if (k_actions[i].act == a) return k_actions[i].name;
    }
    return "";
}

omnia_dlna_gate_t omnia_dlna_gate(omnia_dlna_action_t a, const omnia_dlna_flags_t *f)
{
    if (!f || !f->dlna_en) return OMNIA_DLNA_GATE_DISABLED;
    switch (a) {
    case OMNIA_DLNA_ACT_UNKNOWN:
    case OMNIA_DLNA_ACT_REFUSED:
        return OMNIA_DLNA_GATE_REFUSED;
    case OMNIA_DLNA_ACT_SET_NEXT_AV_URI:
        return f->next_en ? OMNIA_DLNA_GATE_OK : OMNIA_DLNA_GATE_DISABLED;
    case OMNIA_DLNA_ACT_SET_VOLUME:
    case OMNIA_DLNA_ACT_SET_MUTE:
        /* Корректный ответ без изменения громкости, если vol_en выключен. */
        return f->vol_en ? OMNIA_DLNA_GATE_OK : OMNIA_DLNA_GATE_NOOP;
    default:
        return OMNIA_DLNA_GATE_OK;
    }
}

bool omnia_dlna_play_allowed(const omnia_dlna_flags_t *f, bool source_dlna)
{
    if (!f || !f->dlna_en) return false;
    return f->takeover_en || source_dlna;
}

omnia_dlna_flags_t omnia_dlna_flags_effective(const omnia_dlna_flags_t *f)
{
    omnia_dlna_flags_t e = { false, false, false, false };
    if (f && f->dlna_en) {
        e.dlna_en = true;
        e.next_en = f->next_en;
        e.takeover_en = f->takeover_en;
        e.vol_en = f->vol_en;
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* Разбор SOAP                                                        */
/* ------------------------------------------------------------------ */

static bool parse_volume(const char *txt, int *out)
{
    const char *p = skip_ws(txt);
    if (*p < '0' || *p > '9') return false;
    long v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        if (v > 100) return false;
        ++p;
    }
    if (*skip_ws(p) != '\0') return false;
    *out = (int)v;
    return true;
}

static bool parse_bool_text(const char *txt, bool *out)
{
    const char *p = skip_ws(txt);
    if (strcmp(p, "1") == 0 || ieq(p, "true") || ieq(p, "yes")) { *out = true; return true; }
    if (strcmp(p, "0") == 0 || ieq(p, "false") || ieq(p, "no")) { *out = false; return true; }
    return false;
}

/* Запасной URL трека: <res ...>http(s)://...</res> в метаданных (уже декодированных)
 * или в сыром конверте. Берётся первый <res> с http:// или https://. */
static bool is_http_url(const char *s)
{
    const size_t n = strlen(s);
    if (n >= 7U && ieq_len(s, 7U, "http://", 7U)) return true;
    return n >= 8U && ieq_len(s, 8U, "https://", 8U);
}

static bool res_url(const char *s, char *out, size_t cap)
{
    if (!s || s[0] == '\0') return false;
    const char *from = s;
    for (;;) {
        const char *gt = find_open(from, "res", NULL);
        if (!gt) return false;
        char tmp[OMNIA_DLNA_URI_CAP];
        if (capture_text(gt + 1, tmp, sizeof(tmp), false)) {
            const char *u = skip_ws(tmp);
            size_t n = strlen(u);
            while (n > 0U && (u[n - 1U] == ' ' || u[n - 1U] == '\t' ||
                              u[n - 1U] == '\r' || u[n - 1U] == '\n')) {
                --n;
            }
            if (is_http_url(u) && n + 1U <= cap) {
                memcpy(out, u, n);
                out[n] = '\0';
                return true;
            }
        }
        from = gt + 1;
    }
}

bool omnia_dlna_soap_parse(const char *xml, omnia_dlna_soap_req_t *out)
{
    if (!xml || !out) return false;
    memset(out, 0, sizeof(*out));
    out->action = OMNIA_DLNA_ACT_UNKNOWN;
    out->err = "body_parse";        /* причина по умолчанию; уточняется ниже */
    if (strlen(xml) >= OMNIA_DLNA_SOAP_BODY_CAP) return false;
    /* Защита от «billion laughs»: внешние и внутренние сущности не принимаем. */
    if (strstr(xml, "<!DOCTYPE") != NULL || strstr(xml, "<!ENTITY") != NULL) return false;

    const char *body = find_open(xml, "Body", NULL);
    if (!body) return false;
    const char *p = skip_ws(body + 1);
    if (*p != '<' || p[1] == '/') return false;
    const char *act_gt = strchr(p, '>');
    if (!act_gt) return false;
    {
        size_t nl = tag_name_len(p + 1);
        size_t ll = 0U;
        const char *ln = local_part(p + 1, nl, &ll);
        if (ll == 0U || ll >= OMNIA_DLNA_NAME_CAP) return false;
        memcpy(out->action_name, ln, ll);
        out->action_name[ll] = '\0';
        out->action = omnia_dlna_action_from_name(out->action_name);
    }
    /* Аргументы — только внутри элемента действия (после его открывающего тега). */
    const char *from = act_gt + 1;
    const char *lt = NULL;
    const char *gt = NULL;

    /* URI — терпимо к «голому» & (query-строки контроллеров): strict = false.
     * Уже декодированные &amp; / &#NNN; / &#xHHH; дают символы, неизвестное
     * остаётся литералом. Отказ возможен только при переполнении или без '<'. */
    gt = find_open_any(from, xml, "CurrentURI", &lt);
    if (!gt) gt = find_open_any(from, xml, "NextURI", &lt);
    if (gt) {
        if (!capture_text(gt + 1, out->uri, sizeof(out->uri), false)) {
            out->err = "uri_parse";
            return false;
        }
        out->has_uri = true;
    }

    /* Метаданные — best-effort: их разбор не должен сорвать SetAVTransportURI.
     * Длинные или с нестандартной сущностью метаданные просто отбрасываются. */
    out->meta[0] = '\0';
    out->has_meta = false;
    gt = find_open_any(from, xml, "CurrentURIMetaData", &lt);
    if (!gt) gt = find_open_any(from, xml, "NextURIMetaData", &lt);
    if (gt && capture_text(gt + 1, out->meta, sizeof(out->meta), false) && out->meta[0] != '\0') {
        out->has_meta = true;
    } else {
        out->meta[0] = '\0';
    }

    /* Запасной URL: пустой или отсутствующий CurrentURI/NextURI — <res> из метаданных,
     * затем из сырого конверта. Непустой CurrentURI приоритетнее. */
    if (out->uri[0] == '\0') {
        const bool found = (out->has_meta && res_url(out->meta, out->uri, sizeof(out->uri))) ||
                           res_url(xml, out->uri, sizeof(out->uri));
        if (found) out->has_uri = true;
    }

    char tmp[32];
    gt = find_open(from, "DesiredVolume", &lt);
    if (gt) {
        if (!capture_text(gt + 1, tmp, sizeof(tmp), true)) return false;
        if (!parse_volume(tmp, &out->volume)) return false;
        out->has_volume = true;
    }

    gt = find_open(from, "DesiredMute", &lt);
    if (gt) {
        if (!capture_text(gt + 1, tmp, sizeof(tmp), true)) return false;
        if (!parse_bool_text(tmp, &out->mute)) return false;
        out->has_mute = true;
    }

    return true;
}

/* ------------------------------------------------------------------ */
/* DIDL-Lite и громкость                                              */
/* ------------------------------------------------------------------ */

bool omnia_dlna_didl_field(const char *didl, const char *field, char *out, size_t cap)
{
    if (!didl || !field || !out || cap == 0U) return false;
    out[0] = '\0';
    const char *gt = find_open(didl, field, NULL);
    if (!gt) return false;
    return capture_text(gt + 1, out, cap, false);
}

/* Краевая обрезка пробельных символов на месте (pretty-DIDL контроллеров). */
static void trim_inplace(char *s)
{
    if (!s || s[0] == '\0') return;
    char *lo = s;
    while (*lo == ' ' || *lo == '\t' || *lo == '\r' || *lo == '\n') ++lo;
    if (lo != s) {
        char *w = s;
        for (const char *r = lo; *r != '\0'; ++r) *w++ = *r;
        *w = '\0';
    }
    size_t n = strlen(s);
    while (n > 0U && (s[n - 1U] == ' ' || s[n - 1U] == '\t' ||
                     s[n - 1U] == '\r' || s[n - 1U] == '\n')) {
        s[--n] = '\0';
    }
}

bool omnia_dlna_didl_meta(const char *didl,
                          char *title, size_t title_cap,
                          char *artist, size_t artist_cap)
{
    if (!didl) return false;
    bool got = false;
    if (title && title_cap > 0U) {
        title[0] = '\0';
        if (omnia_dlna_didl_field(didl, "title", title, title_cap)) {
            trim_inplace(title);
            got = title[0] != '\0';
        }
    }
    if (artist && artist_cap > 0U) {
        artist[0] = '\0';
        /* <upnp:artist> в приоритете; пустой/отсутствующий — <dc:creator>. */
        if (!omnia_dlna_didl_field(didl, "artist", artist, artist_cap) ||
            artist[0] == '\0') {
            (void)omnia_dlna_didl_field(didl, "creator", artist, artist_cap);
        }
        trim_inplace(artist);
        got = got || artist[0] != '\0';
    }
    return got;
}

float omnia_dlna_volume_to_db(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    return (float)volume * 0.96f - 96.0f;
}

int omnia_dlna_db_to_volume(float db)
{
    if (!isfinite(db)) return 0;
    if (db <= -96.0f) return 0;
    if (db >= 0.0f) return 100;
    return (int)lroundf((db + 96.0f) / 0.96f);
}

omnia_dlna_transport_t omnia_dlna_transport_from_radio_name(const char *state_name)
{
    if (!state_name) return OMNIA_DLNA_TS_STOPPED;
    if (strcmp(state_name, "playing") == 0) return OMNIA_DLNA_TS_PLAYING;
    if (strcmp(state_name, "paused") == 0) return OMNIA_DLNA_TS_PAUSED;
    if (strcmp(state_name, "connecting") == 0 ||
        strcmp(state_name, "buffering") == 0) return OMNIA_DLNA_TS_TRANSITIONING;
    return OMNIA_DLNA_TS_STOPPED;
}

/* ------------------------------------------------------------------ */
/* Построение XML                                                     */
/* ------------------------------------------------------------------ */

static const char *service_urn(omnia_dlna_action_t a)
{
    switch (a) {
    case OMNIA_DLNA_ACT_GET_VOLUME:
    case OMNIA_DLNA_ACT_SET_VOLUME:
    case OMNIA_DLNA_ACT_GET_MUTE:
    case OMNIA_DLNA_ACT_SET_MUTE:
        return "urn:schemas-upnp-org:service:RenderingControl:1";
    case OMNIA_DLNA_ACT_GET_PROTOCOL_INFO:
    case OMNIA_DLNA_ACT_GET_CONNECTION_IDS:
    case OMNIA_DLNA_ACT_GET_CONNECTION_INFO:
        return "urn:schemas-upnp-org:service:ConnectionManager:1";
    default:
        return "urn:schemas-upnp-org:service:AVTransport:1";
    }
}

static const char *transport_text(omnia_dlna_transport_t t)
{
    switch (t) {
    case OMNIA_DLNA_TS_PLAYING:       return "PLAYING";
    case OMNIA_DLNA_TS_PAUSED:        return "PAUSED_PLAYBACK";
    case OMNIA_DLNA_TS_TRANSITIONING: return "TRANSITIONING";
    default:                          return "STOPPED";
    }
}

/* Аргументы ответа: пары имя/значение, значение экранируется. */
static void arg(wr_t *w, const char *name, const char *value)
{
    wr_s(w, "<");
    wr_s(w, name);
    wr_s(w, ">");
    wr_esc(w, value);
    wr_s(w, "</");
    wr_s(w, name);
    wr_s(w, ">");
}

static void arg_int(wr_t *w, const char *name, int value)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", value);
    arg(w, name, buf);
}

static void envelope_open(wr_t *w)
{
    wr_s(w, "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
            "<s:Body>");
}

static void envelope_close(wr_t *w)
{
    wr_s(w, "</s:Body></s:Envelope>");
}

int omnia_dlna_build_action_response(omnia_dlna_action_t a,
                                     const omnia_dlna_status_t *st,
                                     char *out, size_t cap)
{
    if (!st) return -1;
    wr_t w;
    wr_init(&w, out, cap);
    const char *name = omnia_dlna_action_name(a);
    if (name[0] == '\0') return -1;

    envelope_open(&w);
    wr_s(&w, "<u:");
    wr_s(&w, name);
    wr_s(&w, "Response xmlns:u=\"");
    wr_s(&w, service_urn(a));
    wr_s(&w, "\">");

    switch (a) {
    case OMNIA_DLNA_ACT_GET_PROTOCOL_INFO:
        /* MediaRenderer принимает поток: форматы объявляются в Sink, не Source. */
        arg(&w, "Source", "");
        arg(&w, "Sink",
            "http-get:*:audio/mpeg:*,http-get:*:audio/flac:*,"
            "http-get:*:audio/mp4:*,http-get:*:audio/aac:*,"
            "http-get:*:audio/ogg:*,http-get:*:audio/wav:*,http-get:*:*:*");
        break;
    case OMNIA_DLNA_ACT_GET_CONNECTION_IDS:
        arg(&w, "ConnectionIDs", "0");
        break;
    case OMNIA_DLNA_ACT_GET_CONNECTION_INFO:
        arg_int(&w, "RcsID", 0);
        arg_int(&w, "AVTransportID", 0);
        arg(&w, "ProtocolInfo", "");
        arg(&w, "PeerConnectionManager", "");
        arg_int(&w, "PeerConnectionID", -1);
        arg(&w, "Direction", "Input");
        arg(&w, "Status", "OK");
        break;
    case OMNIA_DLNA_ACT_GET_TRANSPORT_INFO:
        arg(&w, "CurrentTransportState", transport_text(st->transport));
        arg(&w, "CurrentTransportStatus", "OK");
        arg(&w, "CurrentSpeed", "1");
        break;
    case OMNIA_DLNA_ACT_GET_POSITION_INFO:
        arg_int(&w, "Track", 1);
        arg(&w, "TrackDuration", "NOT_IMPLEMENTED");
        arg(&w, "TrackMetaData", "");
        arg(&w, "TrackURI", st->uri);
        arg(&w, "RelTime", "NOT_IMPLEMENTED");
        arg(&w, "AbsTime", "NOT_IMPLEMENTED");
        arg(&w, "RelCount", "2147483647");
        arg(&w, "AbsCount", "2147483647");
        break;
    case OMNIA_DLNA_ACT_GET_MEDIA_INFO:
        arg_int(&w, "NrTracks", 1);
        arg(&w, "MediaDuration", "NOT_IMPLEMENTED");
        arg(&w, "CurrentURI", st->uri);
        arg(&w, "CurrentURIMetaData", "");
        arg(&w, "NextURI", st->next_set ? st->next_uri : "");
        arg(&w, "NextURIMetaData", "");
        arg(&w, "PlayMedium", "NETWORK");
        arg(&w, "RecordMedium", "NOT_IMPLEMENTED");
        arg(&w, "WriteStatus", "NOT_IMPLEMENTED");
        break;
    case OMNIA_DLNA_ACT_GET_VOLUME:
        arg_int(&w, "CurrentVolume", st->volume);
        break;
    case OMNIA_DLNA_ACT_GET_MUTE:
        arg_int(&w, "CurrentMute", st->mute ? 1 : 0);
        break;
    default:
        /* SetAVTransportURI, Play, Pause, Stop, SetVolume, SetMute и т.д. —
         * пустой ответ действия. */
        break;
    }

    wr_s(&w, "</u:");
    wr_s(&w, name);
    wr_s(&w, "Response>");
    envelope_close(&w);
    return wr_result(&w);
}

int omnia_dlna_build_fault(int code, const char *description, char *out, size_t cap)
{
    wr_t w;
    wr_init(&w, out, cap);
    char buf[16];
    envelope_open(&w);
    wr_s(&w, "<s:Fault><faultcode>s:Client</faultcode>"
             "<faultstring>UPnPError</faultstring><detail>"
             "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">");
    snprintf(buf, sizeof(buf), "%d", code);
    arg(&w, "errorCode", buf);
    arg(&w, "errorDescription", description ? description : "");
    wr_s(&w, "</UPnPError></detail></s:Fault>");
    envelope_close(&w);
    return wr_result(&w);
}

int omnia_dlna_build_description(const char *uuid, const char *ip,
                                 char *out, size_t cap)
{
    wr_t w;
    wr_init(&w, out, cap);
    wr_s(&w, "<?xml version=\"1.0\"?>"
             "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
             "<specVersion><major>1</major><minor>0</minor></specVersion>"
             "<device>"
             "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
             "<friendlyName>OMNIA V-CORE</friendlyName>"
             "<manufacturer>ChillPulse</manufacturer>"
             "<modelName>OMNIA V-CORE</modelName>"
             "<modelNumber>2.0</modelNumber>"
             "<UDN>uuid:");
    wr_esc(&w, uuid ? uuid : "");
    wr_s(&w, "</UDN><serviceList>"
             "<service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
             "<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
             "<SCPDURL>/dlna/AVTransport.xml</SCPDURL>"
             "<controlURL>/dlna/ctl/AVTransport</controlURL>"
             "<eventSubURL></eventSubURL></service>"
             "<service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
             "<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
             "<SCPDURL>/dlna/RenderingControl.xml</SCPDURL>"
             "<controlURL>/dlna/ctl/RenderingControl</controlURL>"
             "<eventSubURL></eventSubURL></service>"
             "<service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>"
             "<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
             "<SCPDURL>/dlna/ConnectionManager.xml</SCPDURL>"
             "<controlURL>/dlna/ctl/ConnectionManager</controlURL>"
             "<eventSubURL></eventSubURL></service>"
             "</serviceList>"
             "<presentationURL>http://");
    wr_esc(&w, ip ? ip : "");
    wr_s(&w, "/</presentationURL></device></root>");
    return wr_result(&w);
}

/* SCPD определяет форму запросов у контроллера: без argumentList для
 * SetAVTransportURI телефон присылает лишь имя действия, без CurrentURI.
 * Объявляем только поддерживаемые действия; eventing здесь не реализован. */
#define SCPD_ARG(name, dir, state) \
    "<argument><name>" name "</name><direction>" dir \
    "</direction><relatedStateVariable>" state "</relatedStateVariable></argument>"
#define SCPD_VAR(name, type) \
    "<stateVariable sendEvents=\"no\"><name>" name "</name><dataType>" type \
    "</dataType></stateVariable>"

static const char k_scpd_avtransport[] =
    "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>"
    "<action><name>SetAVTransportURI</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("CurrentURI", "in", "AVTransportURI")
    SCPD_ARG("CurrentURIMetaData", "in", "AVTransportURIMetaData")
    "</argumentList></action>"
    "<action><name>SetNextAVTransportURI</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("NextURI", "in", "NextAVTransportURI")
    SCPD_ARG("NextURIMetaData", "in", "NextAVTransportURIMetaData")
    "</argumentList></action>"
    "<action><name>Play</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Speed", "in", "A_ARG_TYPE_TransportPlaySpeed")
    "</argumentList></action>"
    "<action><name>Pause</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    "</argumentList></action>"
    "<action><name>Stop</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    "</argumentList></action>"
    "<action><name>GetTransportInfo</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("CurrentTransportState", "out", "TransportState")
    SCPD_ARG("CurrentTransportStatus", "out", "TransportStatus")
    SCPD_ARG("CurrentSpeed", "out", "TransportPlaySpeed")
    "</argumentList></action>"
    "<action><name>GetPositionInfo</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Track", "out", "CurrentTrack")
    SCPD_ARG("TrackDuration", "out", "CurrentTrackDuration")
    SCPD_ARG("TrackMetaData", "out", "CurrentTrackMetaData")
    SCPD_ARG("TrackURI", "out", "CurrentTrackURI")
    SCPD_ARG("RelTime", "out", "RelativeTimePosition")
    SCPD_ARG("AbsTime", "out", "AbsoluteTimePosition")
    SCPD_ARG("RelCount", "out", "RelativeCounterPosition")
    SCPD_ARG("AbsCount", "out", "AbsoluteCounterPosition")
    "</argumentList></action>"
    "<action><name>GetMediaInfo</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("NrTracks", "out", "NumberOfTracks")
    SCPD_ARG("MediaDuration", "out", "CurrentMediaDuration")
    SCPD_ARG("CurrentURI", "out", "AVTransportURI")
    SCPD_ARG("CurrentURIMetaData", "out", "AVTransportURIMetaData")
    SCPD_ARG("NextURI", "out", "NextAVTransportURI")
    SCPD_ARG("NextURIMetaData", "out", "NextAVTransportURIMetaData")
    SCPD_ARG("PlayMedium", "out", "PlaybackStorageMedium")
    SCPD_ARG("RecordMedium", "out", "RecordStorageMedium")
    SCPD_ARG("WriteStatus", "out", "RecordMediumWriteStatus")
    "</argumentList></action>"
    "</actionList><serviceStateTable>"
    SCPD_VAR("A_ARG_TYPE_InstanceID", "ui4")
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_TransportPlaySpeed</name>"
    "<dataType>string</dataType><allowedValueList><allowedValue>1</allowedValue>"
    "</allowedValueList></stateVariable>"
    SCPD_VAR("TransportState", "string")
    SCPD_VAR("TransportStatus", "string")
    SCPD_VAR("TransportPlaySpeed", "string")
    SCPD_VAR("AVTransportURI", "string")
    SCPD_VAR("AVTransportURIMetaData", "string")
    SCPD_VAR("NextAVTransportURI", "string")
    SCPD_VAR("NextAVTransportURIMetaData", "string")
    SCPD_VAR("NumberOfTracks", "ui4")
    SCPD_VAR("CurrentMediaDuration", "string")
    SCPD_VAR("CurrentTrack", "ui4")
    SCPD_VAR("CurrentTrackDuration", "string")
    SCPD_VAR("CurrentTrackMetaData", "string")
    SCPD_VAR("CurrentTrackURI", "string")
    SCPD_VAR("RelativeTimePosition", "string")
    SCPD_VAR("AbsoluteTimePosition", "string")
    SCPD_VAR("RelativeCounterPosition", "i4")
    SCPD_VAR("AbsoluteCounterPosition", "i4")
    SCPD_VAR("PlaybackStorageMedium", "string")
    SCPD_VAR("RecordStorageMedium", "string")
    SCPD_VAR("RecordMediumWriteStatus", "string")
    "</serviceStateTable></scpd>";

static const char k_scpd_rendering[] =
    "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>"
    "<action><name>GetVolume</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Channel", "in", "A_ARG_TYPE_Channel")
    SCPD_ARG("CurrentVolume", "out", "Volume")
    "</argumentList></action>"
    "<action><name>SetVolume</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Channel", "in", "A_ARG_TYPE_Channel")
    SCPD_ARG("DesiredVolume", "in", "Volume")
    "</argumentList></action>"
    "<action><name>GetMute</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Channel", "in", "A_ARG_TYPE_Channel")
    SCPD_ARG("CurrentMute", "out", "Mute")
    "</argumentList></action>"
    "<action><name>SetMute</name><argumentList>"
    SCPD_ARG("InstanceID", "in", "A_ARG_TYPE_InstanceID")
    SCPD_ARG("Channel", "in", "A_ARG_TYPE_Channel")
    SCPD_ARG("DesiredMute", "in", "Mute")
    "</argumentList></action>"
    "</actionList><serviceStateTable>"
    SCPD_VAR("A_ARG_TYPE_InstanceID", "ui4")
    "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType>"
    "<allowedValueList><allowedValue>Master</allowedValue></allowedValueList></stateVariable>"
    "<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType>"
    "<allowedValueRange><minimum>0</minimum><maximum>100</maximum><step>1</step>"
    "</allowedValueRange></stateVariable>"
    SCPD_VAR("Mute", "boolean")
    "</serviceStateTable></scpd>";

static const char k_scpd_cm[] =
    "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>"
    "<action><name>GetProtocolInfo</name><argumentList>"
    SCPD_ARG("Source", "out", "SourceProtocolInfo")
    SCPD_ARG("Sink", "out", "SinkProtocolInfo")
    "</argumentList></action>"
    "<action><name>GetCurrentConnectionIDs</name><argumentList>"
    SCPD_ARG("ConnectionIDs", "out", "CurrentConnectionIDs")
    "</argumentList></action>"
    "<action><name>GetCurrentConnectionInfo</name><argumentList>"
    SCPD_ARG("ConnectionID", "in", "A_ARG_TYPE_ConnectionID")
    SCPD_ARG("RcsID", "out", "A_ARG_TYPE_RcsID")
    SCPD_ARG("AVTransportID", "out", "A_ARG_TYPE_AVTransportID")
    SCPD_ARG("ProtocolInfo", "out", "A_ARG_TYPE_ProtocolInfo")
    SCPD_ARG("PeerConnectionManager", "out", "A_ARG_TYPE_PeerConnectionManager")
    SCPD_ARG("PeerConnectionID", "out", "A_ARG_TYPE_PeerConnectionID")
    SCPD_ARG("Direction", "out", "A_ARG_TYPE_Direction")
    SCPD_ARG("Status", "out", "A_ARG_TYPE_Status")
    "</argumentList></action>"
    "</actionList><serviceStateTable>"
    SCPD_VAR("SourceProtocolInfo", "string")
    SCPD_VAR("SinkProtocolInfo", "string")
    SCPD_VAR("CurrentConnectionIDs", "string")
    SCPD_VAR("A_ARG_TYPE_ConnectionID", "i4")
    SCPD_VAR("A_ARG_TYPE_RcsID", "i4")
    SCPD_VAR("A_ARG_TYPE_AVTransportID", "i4")
    SCPD_VAR("A_ARG_TYPE_ProtocolInfo", "string")
    SCPD_VAR("A_ARG_TYPE_PeerConnectionManager", "string")
    SCPD_VAR("A_ARG_TYPE_PeerConnectionID", "i4")
    SCPD_VAR("A_ARG_TYPE_Direction", "string")
    SCPD_VAR("A_ARG_TYPE_Status", "string")
    "</serviceStateTable></scpd>";

#undef SCPD_VAR
#undef SCPD_ARG

const char *omnia_dlna_scpd(const char *service)
{
    if (!service) return NULL;
    if (strcmp(service, "AVTransport") == 0) return k_scpd_avtransport;
    if (strcmp(service, "RenderingControl") == 0) return k_scpd_rendering;
    if (strcmp(service, "ConnectionManager") == 0) return k_scpd_cm;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* SSDP                                                               */
/* ------------------------------------------------------------------ */

/* Первые n символов строки совпадают с name без учёта регистра. */
static bool ieq_n_prefix(const char *line, const char *name, size_t n)
{
    for (size_t i = 0U; i < n; ++i) {
        char a = line[i], b = name[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return false;
    }
    return true;
}

/* Значение заголовка name (без учёта регистра) в HTTP-подобном пакете. */
static bool header_value(const char *pkt, const char *name, char *out, size_t cap)
{
    const size_t nl = strlen(name);
    for (const char *line = pkt; line && *line; ) {
        const char *eol = strstr(line, "\r\n");
        const size_t ll = eol ? (size_t)(eol - line) : strlen(line);
        if (ll > nl && line[nl] == ':' && ieq_n_prefix(line, name, nl)) {
            const char *v = skip_ws(line + nl + 1U);
            size_t vl = ll - (size_t)(v - line);
            while (vl > 0U && (v[vl - 1U] == ' ' || v[vl - 1U] == '\t')) --vl;
            if (vl + 1U > cap) return false;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return true;
        }
        if (!eol) break;
        line = eol + 2;
    }
    out[0] = '\0';
    return false;
}

bool omnia_dlna_ssdp_parse_msearch(const char *pkt, char *st_out, size_t cap)
{
    if (!pkt || !st_out || cap == 0U) return false;
    if (strncmp(pkt, "M-SEARCH * HTTP/1.1", 19) != 0) return false;
    return header_value(pkt, "ST", st_out, cap);
}

bool omnia_dlna_ssdp_st_matches(const char *st)
{
    if (!st) return false;
    return strcmp(st, "ssdp:all") == 0 ||
           strcmp(st, "upnp:rootdevice") == 0 ||
           strcmp(st, "urn:schemas-upnp-org:device:MediaRenderer:1") == 0 ||
           strcmp(st, "urn:schemas-upnp-org:service:AVTransport:1") == 0 ||
           strcmp(st, "urn:schemas-upnp-org:service:RenderingControl:1") == 0 ||
           strcmp(st, "urn:schemas-upnp-org:service:ConnectionManager:1") == 0;
}

int omnia_dlna_ssdp_build_reply(const char *st, const char *uuid,
                                const char *location, char *out, size_t cap)
{
    if (!st || !uuid || !location) return -1;
    /* USN для ssdp:all ведёт на корневое устройство. */
    const char *target = strcmp(st, "ssdp:all") == 0 ? "upnp:rootdevice" : st;
    wr_t w;
    wr_init(&w, out, cap);
    wr_s(&w, "HTTP/1.1 200 OK\r\n"
             "CACHE-CONTROL: max-age=1800\r\n"
             "EXT:\r\n"
             "LOCATION: ");
    wr_s(&w, location);
    wr_s(&w, "\r\nSERVER: UPnP/1.0 OMNIA-V-CORE/2.0\r\nST: ");
    wr_s(&w, st);
    wr_s(&w, "\r\nUSN: uuid:");
    wr_s(&w, uuid);
    wr_s(&w, "::");
    wr_s(&w, target);
    wr_s(&w, "\r\n\r\n");
    return wr_result(&w);
}

int omnia_dlna_ssdp_build_notify(const char *nts, const char *uuid,
                                 const char *location, char *out, size_t cap)
{
    if (!nts || !uuid || !location) return -1;
    wr_t w;
    wr_init(&w, out, cap);
    wr_s(&w, "NOTIFY * HTTP/1.1\r\n"
             "HOST: 239.255.255.250:1900\r\n"
             "CACHE-CONTROL: max-age=1800\r\n"
             "LOCATION: ");
    wr_s(&w, location);
    wr_s(&w, "\r\nNT: upnp:rootdevice\r\nNTS: ");
    wr_s(&w, nts);
    wr_s(&w, "\r\nSERVER: UPnP/1.0 OMNIA-V-CORE/2.0\r\nUSN: uuid:");
    wr_s(&w, uuid);
    wr_s(&w, "::upnp:rootdevice\r\n\r\n");
    return wr_result(&w);
}

/* ------------------------------------------------------------------ */
/* Очередь                                                            */
/* ------------------------------------------------------------------ */

void omnia_dlna_mailbox_init(omnia_dlna_mailbox_t *m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->op = OMNIA_DLNA_OP_NONE;
}

static void copy_bounded(char *dst, size_t cap, const char *src)
{
    if (!src) src = "";
    strncpy(dst, src, cap - 1U);
    dst[cap - 1U] = '\0';
}

bool omnia_dlna_mailbox_set_uri_meta(omnia_dlna_mailbox_t *m, const char *uri,
                                     const char *title, const char *artist,
                                     bool next)
{
    if (!m || !uri) return false;
    if (strlen(uri) >= OMNIA_DLNA_URI_CAP) return false;
    if (next) {
        m->has_next = true;
        copy_bounded(m->next_uri, sizeof(m->next_uri), uri);
        copy_bounded(m->next_title, sizeof(m->next_title), title);
        copy_bounded(m->next_artist, sizeof(m->next_artist), artist);
    } else {
        m->has_uri = true;
        copy_bounded(m->uri, sizeof(m->uri), uri);
        copy_bounded(m->uri_title, sizeof(m->uri_title), title);
        copy_bounded(m->uri_artist, sizeof(m->uri_artist), artist);
    }
    return true;
}

bool omnia_dlna_mailbox_set_uri(omnia_dlna_mailbox_t *m, const char *uri,
                                const char *title, bool next)
{
    return omnia_dlna_mailbox_set_uri_meta(m, uri, title, NULL, next);
}

void omnia_dlna_mailbox_set_op(omnia_dlna_mailbox_t *m, omnia_dlna_op_t op)
{
    if (m) m->op = op;
}

void omnia_dlna_mailbox_set_volume(omnia_dlna_mailbox_t *m, int volume)
{
    if (!m) return;
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    m->has_volume = true;
    m->volume = volume;
}

void omnia_dlna_mailbox_set_mute(omnia_dlna_mailbox_t *m, bool mute)
{
    if (!m) return;
    m->has_mute = true;
    m->mute = mute;
}

/* ------------------------------------------------------------------ */
/* JSON веб-API (минимальный разбор известных ключей)                 */
/* ------------------------------------------------------------------ */

/* Значение после "key": в json (строка в кавычках или литерал). */
static const char *json_value(const char *json, const char *key)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    p = skip_ws(p);
    if (*p != ':') return NULL;
    return skip_ws(p + 1);
}

static bool json_bool(const char *json, bool *on)
{
    const char *v = json_value(json, "on");
    if (!v) return false;
    if (strncmp(v, "true", 4) == 0) { *on = true; return true; }
    if (strncmp(v, "false", 5) == 0) { *on = false; return true; }
    return false;
}

bool omnia_dlna_parse_on(const char *json, bool *on)
{
    if (!json || !on) return false;
    return json_bool(json, on);
}

bool omnia_dlna_parse_flag_body(const char *json, char *key, size_t key_cap, bool *on)
{
    if (!json || !key || key_cap == 0U || !on) return false;
    const char *v = json_value(json, "key");
    if (!v || *v != '"') return false;
    ++v;
    const char *end = strchr(v, '"');
    if (!end) return false;
    const size_t kl = (size_t)(end - v);
    if (kl == 0U || kl + 1U > key_cap) return false;
    memcpy(key, v, kl);
    key[kl] = '\0';
    return json_bool(json, on);
}

bool omnia_dlna_flag_set_by_key(omnia_dlna_flags_t *f, const char *key, bool on)
{
    if (!f || !key) return false;
    if (strcmp(key, "dlna_en") == 0)     { f->dlna_en = on;     return true; }
    if (strcmp(key, "next_en") == 0)     { f->next_en = on;     return true; }
    if (strcmp(key, "takeover_en") == 0) { f->takeover_en = on; return true; }
    if (strcmp(key, "vol_en") == 0)      { f->vol_en = on;      return true; }
    return false;
}
