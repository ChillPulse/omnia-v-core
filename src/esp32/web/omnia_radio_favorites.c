/* Bounded radio favorites model and JSON parser; no ESP-IDF or heap dependency. */
#include "omnia_radio_favorites.h"

#include <stdint.h>
#include <string.h>

#include "omnia_lufs.h" /* OMNIA_LUFS_TRIM_*: рамки trim-поля станции */

typedef struct {
    const char *cursor;
    const char *end;
} json_cursor_t;

static bool json_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static void skip_space(json_cursor_t *json)
{
    while (json && json->cursor < json->end && json_space(*json->cursor)) {
        ++json->cursor;
    }
}

static bool take_char(json_cursor_t *json, char expected)
{
    if (!json) return false;
    skip_space(json);
    if (json->cursor >= json->end || *json->cursor != expected) return false;
    ++json->cursor;
    return true;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool read_u16_escape(json_cursor_t *json, uint16_t *value)
{
    if (!json || !value || (size_t)(json->end - json->cursor) < 4U) return false;
    uint16_t parsed = 0U;
    for (size_t i = 0U; i < 4U; ++i) {
        const int nibble = hex_value(json->cursor[i]);
        if (nibble < 0) return false;
        parsed = (uint16_t)((parsed << 4U) | (uint16_t)nibble);
    }
    json->cursor += 4;
    *value = parsed;
    return true;
}

static bool read_utf8_codepoint(json_cursor_t *json, uint8_t first,
                                uint32_t *codepoint)
{
    if (!json || !codepoint) return false;
    unsigned continuation_count;
    uint32_t value;
    uint32_t minimum;
    if (first >= 0xc2U && first <= 0xdfU) {
        continuation_count = 1U;
        value = (uint32_t)(first & 0x1fU);
        minimum = 0x80U;
    } else if (first >= 0xe0U && first <= 0xefU) {
        continuation_count = 2U;
        value = (uint32_t)(first & 0x0fU);
        minimum = 0x800U;
    } else if (first >= 0xf0U && first <= 0xf4U) {
        continuation_count = 3U;
        value = (uint32_t)(first & 0x07U);
        minimum = 0x10000U;
    } else {
        return false;
    }
    if ((size_t)(json->end - json->cursor) < continuation_count) return false;
    for (unsigned i = 0U; i < continuation_count; ++i) {
        const uint8_t next = (uint8_t)json->cursor[i];
        if ((next & 0xc0U) != 0x80U) return false;
        value = (value << 6U) | (uint32_t)(next & 0x3fU);
    }
    if (value < minimum || value > 0x10ffffU ||
        (value >= 0xd800U && value <= 0xdfffU)) return false;
    json->cursor += continuation_count;
    *codepoint = value;
    return true;
}

static bool append_codepoint(char *out, size_t cap, size_t *used, uint32_t codepoint)
{
    if (!used || codepoint == 0U || codepoint > 0x10ffffU ||
        (codepoint >= 0xd800U && codepoint <= 0xdfffU)) return false;

    uint8_t bytes[4];
    size_t count;
    if (codepoint <= 0x7fU) {
        bytes[0] = (uint8_t)codepoint;
        count = 1U;
    } else if (codepoint <= 0x7ffU) {
        bytes[0] = (uint8_t)(0xc0U | (codepoint >> 6U));
        bytes[1] = (uint8_t)(0x80U | (codepoint & 0x3fU));
        count = 2U;
    } else if (codepoint <= 0xffffU) {
        bytes[0] = (uint8_t)(0xe0U | (codepoint >> 12U));
        bytes[1] = (uint8_t)(0x80U | ((codepoint >> 6U) & 0x3fU));
        bytes[2] = (uint8_t)(0x80U | (codepoint & 0x3fU));
        count = 3U;
    } else {
        bytes[0] = (uint8_t)(0xf0U | (codepoint >> 18U));
        bytes[1] = (uint8_t)(0x80U | ((codepoint >> 12U) & 0x3fU));
        bytes[2] = (uint8_t)(0x80U | ((codepoint >> 6U) & 0x3fU));
        bytes[3] = (uint8_t)(0x80U | (codepoint & 0x3fU));
        count = 4U;
    }

    if (out) {
        if (cap == 0U || *used >= cap || count > cap - *used - 1U) return false;
        memcpy(out + *used, bytes, count);
    }
    *used += count;
    return true;
}

static bool parse_json_string(json_cursor_t *json, char *out, size_t out_cap)
{
    if (!json || (out && out_cap == 0U)) return false;
    skip_space(json);
    if (json->cursor >= json->end || *json->cursor != '"') return false;
    ++json->cursor;
    size_t used = 0U;

    while (json->cursor < json->end) {
        const uint8_t c = (uint8_t)*json->cursor++;
        if (c == (uint8_t)'"') {
            if (out) out[used] = '\0';
            return true;
        }
        if (c < 0x20U) return false;

        uint32_t codepoint = c;
        if (c >= 0x80U) {
            if (!read_utf8_codepoint(json, c, &codepoint)) return false;
        } else if (c == (uint8_t)'\\') {
            if (json->cursor >= json->end) return false;
            const char escape = *json->cursor++;
            switch (escape) {
            case '"': codepoint = '"'; break;
            case '\\': codepoint = '\\'; break;
            case '/': codepoint = '/'; break;
            case 'b': codepoint = '\b'; break;
            case 'f': codepoint = '\f'; break;
            case 'n': codepoint = '\n'; break;
            case 'r': codepoint = '\r'; break;
            case 't': codepoint = '\t'; break;
            case 'u': {
                uint16_t first;
                if (!read_u16_escape(json, &first)) return false;
                if (first >= 0xd800U && first <= 0xdbffU) {
                    if ((size_t)(json->end - json->cursor) < 6U ||
                        json->cursor[0] != '\\' || json->cursor[1] != 'u') return false;
                    json->cursor += 2;
                    uint16_t second;
                    if (!read_u16_escape(json, &second) ||
                        second < 0xdc00U || second > 0xdfffU) return false;
                    codepoint = 0x10000U +
                        (((uint32_t)first - 0xd800U) << 10U) +
                        ((uint32_t)second - 0xdc00U);
                } else if (first >= 0xdc00U && first <= 0xdfffU) {
                    return false;
                } else {
                    codepoint = first;
                }
                break;
            }
            default:
                return false;
            }
        }
        if (!append_codepoint(out, out_cap, &used, codepoint)) return false;
    }
    return false;
}

static bool skip_number(json_cursor_t *json)
{
    if (!json) return false;
    const char *p = json->cursor;
    if (p < json->end && *p == '-') ++p;
    if (p >= json->end) return false;
    if (*p == '0') {
        ++p;
        if (p < json->end && *p >= '0' && *p <= '9') return false;
    } else {
        if (*p < '1' || *p > '9') return false;
        do { ++p; } while (p < json->end && *p >= '0' && *p <= '9');
    }
    if (p < json->end && *p == '.') {
        ++p;
        if (p >= json->end || *p < '0' || *p > '9') return false;
        do { ++p; } while (p < json->end && *p >= '0' && *p <= '9');
    }
    if (p < json->end && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < json->end && (*p == '+' || *p == '-')) ++p;
        if (p >= json->end || *p < '0' || *p > '9') return false;
        do { ++p; } while (p < json->end && *p >= '0' && *p <= '9');
    }
    json->cursor = p;
    return true;
}

static bool skip_value(json_cursor_t *json, unsigned depth);

static bool skip_object(json_cursor_t *json, unsigned depth)
{
    if (!take_char(json, '{')) return false;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == '}') {
        ++json->cursor;
        return true;
    }
    for (;;) {
        if (!parse_json_string(json, NULL, 0U) || !take_char(json, ':') ||
            !skip_value(json, depth + 1U)) return false;
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == '}') {
            ++json->cursor;
            return true;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
}

static bool skip_array(json_cursor_t *json, unsigned depth)
{
    if (!take_char(json, '[')) return false;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == ']') {
        ++json->cursor;
        return true;
    }
    for (;;) {
        if (!skip_value(json, depth + 1U)) return false;
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == ']') {
            ++json->cursor;
            return true;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
}

static bool match_literal(json_cursor_t *json, const char *literal)
{
    const size_t length = strlen(literal);
    if (!json || (size_t)(json->end - json->cursor) < length ||
        memcmp(json->cursor, literal, length) != 0) return false;
    json->cursor += length;
    return true;
}

static bool skip_value(json_cursor_t *json, unsigned depth)
{
    if (!json || depth > 8U) return false;
    skip_space(json);
    if (json->cursor >= json->end) return false;
    switch (*json->cursor) {
    case '"': return parse_json_string(json, NULL, 0U);
    case '{': return skip_object(json, depth);
    case '[': return skip_array(json, depth);
    case 't': return match_literal(json, "true");
    case 'f': return match_literal(json, "false");
    case 'n': return match_literal(json, "null");
    default: return skip_number(json);
    }
}

static bool valid_name(const char *name, char *normalized, size_t cap)
{
    if (!name || !normalized || cap == 0U) return false;
    size_t length = 0U;
    while (length < cap && name[length] != '\0') ++length;
    if (length == 0U || length >= cap) return false;

    size_t first = 0U;
    while (first < length && (name[first] == ' ' || name[first] == '\t' ||
                              name[first] == '\r' || name[first] == '\n')) ++first;
    while (length > first && (name[length - 1U] == ' ' || name[length - 1U] == '\t' ||
                              name[length - 1U] == '\r' || name[length - 1U] == '\n')) --length;
    if (first == length) return false;

    const size_t normalized_len = length - first;
    if (normalized_len >= cap) return false;
    for (size_t i = first; i < length; ++i) {
        const uint8_t c = (uint8_t)name[i];
        if (c < 0x20U || c == 0x7fU) return false;
    }
    memmove(normalized, name + first, normalized_len);
    normalized[normalized_len] = '\0';
    return true;
}

static bool valid_entry(const char *name, const char *url,
                        char *normalized_name, size_t name_cap)
{
    if (!valid_name(name, normalized_name, name_cap) || !url) return false;
    /* Потолок — компактная запись хранилища (FAV_URL_CAP): URL, который не
     * влезает в элемент списка, отклоняется целиком, без тихого усечения —
     * усечённый URL не проигрывался бы. Старые слоты Flash с длинными URL
     * при загрузке усекает store (см. load_slot). */
    size_t url_len = 0U;
    while (url_len < OMNIA_RADIO_FAV_URL_CAP && url[url_len] != '\0') ++url_len;
    return url_len > 0U && url_len < OMNIA_RADIO_FAV_URL_CAP &&
           omnia_radio_url_is_http((const uint8_t *)url, url_len);
}

bool omnia_radio_favorites_upsert(omnia_radio_favorites_t *favorites,
                                  const char *name, const char *url)
{
    if (!favorites || favorites->count > OMNIA_RADIO_FAVORITES_MAX) return false;
    char normalized_name[OMNIA_RADIO_STATION_CAP];
    if (!valid_entry(name, url, normalized_name, sizeof(normalized_name))) return false;

    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, url) == 0) {
            omnia_radio_copy_text(favorites->items[i].name,
                                  sizeof(favorites->items[i].name), normalized_name);
            return true;
        }
    }
    if (favorites->count >= OMNIA_RADIO_FAVORITES_MAX) return false;
    omnia_radio_favorite_t *item = &favorites->items[favorites->count++];
    item->starred = false;
    /* §Часть2: INT8_MAX — маркер «ещё не откалибрована»; 0 — легальная
     * калибровка 0.0 дБ (без маркера их невозможно отличить). */
    item->lufs_trim_half_db = INT8_MAX;
    omnia_radio_copy_text(item->name, sizeof(item->name), normalized_name);
    omnia_radio_copy_text(item->url, sizeof(item->url), url);
    return true;
}

bool omnia_radio_favorites_set_star(omnia_radio_favorites_t *favorites,
                                    const char *url, bool starred)
{
    if (!favorites || !url || favorites->count > OMNIA_RADIO_FAVORITES_MAX) return false;
    for (size_t i = 0; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, url) == 0) {
            favorites->items[i].starred = starred;
            return true;
        }
    }
    return false; /* Never add an absent station implicitly. */
}

static bool parse_bool(json_cursor_t *json, bool *value)
{
    skip_space(json);
    size_t left = (size_t)(json->end - json->cursor);
    if (left >= 4U && memcmp(json->cursor, "true", 4U) == 0) {
        *value = true; json->cursor += 4; return true;
    }
    if (left >= 5U && memcmp(json->cursor, "false", 5U) == 0) {
        *value = false; json->cursor += 5; return true;
    }
    return false;
}

/* Целое JSON-число (для lufs-trim: -24..+24). Без дробной части. */
static bool parse_json_int(json_cursor_t *json, int *value)
{
    skip_space(json);
    if (json->cursor >= json->end) return false;
    bool negative = false;
    if (*json->cursor == '-') {
        negative = true;
        ++json->cursor;
    }
    if (json->cursor >= json->end || *json->cursor < '0' || *json->cursor > '9')
        return false;
    long result = 0;
    while (json->cursor < json->end && *json->cursor >= '0' && *json->cursor <= '9') {
        result = result * 10 + (*json->cursor - '0');
        if (result > 1000000L) return false; /* защита от мусора */
        ++json->cursor;
    }
    *value = (int)(negative ? -result : result);
    return true;
}

bool omnia_radio_favorites_remove(omnia_radio_favorites_t *favorites,
                                  const char *url)
{
    if (!favorites || !url || favorites->count > OMNIA_RADIO_FAVORITES_MAX) return false;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, url) != 0) continue;
        if (i + 1U < favorites->count) {
            memmove(&favorites->items[i], &favorites->items[i + 1U],
                    (favorites->count - i - 1U) * sizeof(favorites->items[0]));
        }
        --favorites->count;
        memset(&favorites->items[favorites->count], 0, sizeof(favorites->items[0]));
        return true;
    }
    return false;
}

bool omnia_radio_favorites_rename(omnia_radio_favorites_t *favorites,
                                  const char *url, const char *name)
{
    if (!favorites || !url || favorites->count > OMNIA_RADIO_FAVORITES_MAX) return false;
    char normalized_name[OMNIA_RADIO_STATION_CAP];
    if (!valid_name(name, normalized_name, sizeof(normalized_name))) return false;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, url) == 0) {
            omnia_radio_copy_text(favorites->items[i].name,
                                  sizeof(favorites->items[i].name), normalized_name);
            return true;
        }
    }
    return false;
}

bool omnia_radio_favorites_move(omnia_radio_favorites_t *favorites,
                                const char *url, const char *before)
{
    if (!favorites || !url || !url[0] || favorites->count > OMNIA_RADIO_FAVORITES_MAX)
        return false;
    if (!before) before = "";
    size_t from = favorites->count;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, url) == 0) { from = i; break; }
    }
    if (from == favorites->count) return false; /* станции нет */
    if (before[0] == '\0') {
        /* В конец: вырезаем и дописываем. */
        omnia_radio_favorite_t moved = favorites->items[from];
        (void)memmove(&favorites->items[from], &favorites->items[from + 1U],
                      (favorites->count - from - 1U) * sizeof(moved));
        --favorites->count;
        favorites->items[favorites->count++] = moved;
        return true;
    }
    size_t to = favorites->count;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, before) == 0) { to = i; break; }
    }
    if (to == favorites->count) return false; /* опорной станции нет */
    if (to == from) return true;              /* уже на месте */
    omnia_radio_favorite_t moved = favorites->items[from];
    (void)memmove(&favorites->items[from], &favorites->items[from + 1U],
                  (favorites->count - from - 1U) * sizeof(moved));
    --favorites->count;
    /* После удаления индекс before пересчитываем поиском — без арифметики. */
    size_t insert = favorites->count;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (strcmp(favorites->items[i].url, before) == 0) { insert = i; break; }
    }
    /* before был найден до удаления и != url — поиск обязан пройти; на
     * всякий случай список не теряет станцию (добавляем в конец). */
    (void)memmove(&favorites->items[insert + 1U], &favorites->items[insert],
                  (favorites->count - insert) * sizeof(moved));
    favorites->items[insert] = moved;
    ++favorites->count;
    return true;
}

bool omnia_radio_favorites_validate(const omnia_radio_favorites_t *favorites)
{
    if (!favorites || favorites->count > OMNIA_RADIO_FAVORITES_MAX) return false;
    for (size_t i = 0U; i < favorites->count; ++i) {
        char normalized[OMNIA_RADIO_STATION_CAP];
        if (!valid_entry(favorites->items[i].name, favorites->items[i].url,
                         normalized, sizeof(normalized))) return false;
        for (size_t j = 0U; j < i; ++j) {
            if (strcmp(favorites->items[i].url, favorites->items[j].url) == 0) return false;
        }
    }
    return true;
}

bool omnia_radio_favorites_replace(omnia_radio_favorites_t *dst,
                                   const omnia_radio_favorites_t *src)
{
    if (!dst || !src || !omnia_radio_favorites_validate(src)) return false;
    if (dst != src) *dst = *src;
    for (size_t i = 0U; i < dst->count; ++i) {
        char normalized[OMNIA_RADIO_STATION_CAP];
        (void)valid_name(dst->items[i].name, normalized, sizeof(normalized));
        omnia_radio_copy_text(dst->items[i].name, sizeof(dst->items[i].name), normalized);
    }
    return true;
}

static bool parse_favorite_item(json_cursor_t *json,
                                char *name, size_t name_cap,
                                char *url, size_t url_cap, bool *starred)
{
    if (!json || !name || !url || name_cap == 0U || url_cap == 0U ||
        !take_char(json, '{')) return false;
    name[0] = '\0';
    url[0] = '\0';
    *starred = false;
    bool star_seen = false;
    /* Алиасы ключей — те же, что принимает импортёр браузера:
     * name|station|title и url|url_resolved (url_resolved приоритетнее). */
    bool alias_seen[5] = {false, false, false, false, false};
    bool name_filled = false;
    bool resolved_seen = false;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == '}') return false;

    for (;;) {
        char key[24];
        if (!parse_json_string(json, key, sizeof(key)) || !take_char(json, ':')) return false;
        int alias = -1;
        if (strcmp(key, "name") == 0) alias = 0;
        else if (strcmp(key, "station") == 0) alias = 1;
        else if (strcmp(key, "title") == 0) alias = 2;
        else if (strcmp(key, "url") == 0) alias = 3;
        else if (strcmp(key, "url_resolved") == 0) alias = 4;

        if (alias >= 0) {
            if (alias_seen[alias]) return false;   /* один и тот же ключ дважды */
            alias_seen[alias] = true;
            if (alias <= 2) {
                /* Первый непустой name-алиас выигрывает; поздние дубли
                 * пропускаются, но их значения обязаны быть валидным JSON. */
                if (name_filled) {
                    if (!parse_json_string(json, NULL, 0U)) return false;
                } else {
                    if (!parse_json_string(json, name, name_cap)) return false;
                    name_filled = true;
                }
            } else if (alias == 4 || !resolved_seen) {
                if (!parse_json_string(json, url, url_cap)) return false;
                if (alias == 4) resolved_seen = true;
            } else if (!parse_json_string(json, NULL, 0U)) {
                return false;   /* url после url_resolved: берём resolved */
            }
        } else if (strcmp(key, "starred") == 0) {
            if (star_seen || !parse_bool(json, starred)) return false;
            star_seen = true;
        } else if (!skip_value(json, 1U)) {
            return false;
        }
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == '}') {
            ++json->cursor;
            break;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
    /* Синтаксис валиден. URL может отсутствовать — строгие вызывающие
     * (replace) требуют его сами, импорт плейлиста пропускает такую запись. */
    return true;
}

static bool parse_items(json_cursor_t *json, omnia_radio_favorites_t *favorites)
{
    if (!favorites || !take_char(json, '[')) return false;
    favorites->count = 0U;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == ']') {
        ++json->cursor;
        return true;
    }
    for (;;) {
        char name[OMNIA_RADIO_STATION_CAP];
        char url[OMNIA_RADIO_URL_CAP];
        bool starred = false;
        if (!parse_favorite_item(json, name, sizeof(name), url, sizeof(url), &starred) ||
            !name[0] || !url[0] ||
            !omnia_radio_favorites_upsert(favorites, name, url)) return false;
        (void)omnia_radio_favorites_set_star(favorites, url, starred);
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == ']') {
            ++json->cursor;
            return true;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
}

bool omnia_radio_favorites_parse_request(const char *body, size_t len,
                                         omnia_radio_favorite_request_t *request,
                                         omnia_radio_favorites_t *items)
{
    if (!body || !request || len < 2U || len > OMNIA_RADIO_FAVORITES_JSON_MAX) return false;
    memset(request, 0, sizeof(*request));
    json_cursor_t json = { .cursor = body, .end = body + len };
    if (!take_char(&json, '{')) return false;

    bool action_seen = false;
    bool name_seen = false;
    bool url_seen = false;
    bool items_seen = false;
    bool star_seen = false;
    bool before_seen = false;
    bool trim_seen = false;
    skip_space(&json);
    if (json.cursor < json.end && *json.cursor == '}') return false;
    for (;;) {
        char key[24];
        if (!parse_json_string(&json, key, sizeof(key)) || !take_char(&json, ':')) return false;
        if (strcmp(key, "action") == 0) {
            if (action_seen || !parse_json_string(&json, request->action,
                                                  sizeof(request->action))) return false;
            action_seen = true;
        } else if (strcmp(key, "name") == 0 || strcmp(key, "station") == 0) {
            if (name_seen || !parse_json_string(&json, request->name,
                                                sizeof(request->name))) return false;
            name_seen = true;
        } else if (strcmp(key, "url") == 0) {
            if (url_seen || !parse_json_string(&json, request->url,
                                               sizeof(request->url))) return false;
            url_seen = true;
        } else if (strcmp(key, "before") == 0) {
            if (before_seen || !parse_json_string(&json, request->before,
                                                  sizeof(request->before))) return false;
            before_seen = true;
        } else if (strcmp(key, "trim") == 0) {
            if (trim_seen || !parse_json_int(&json, &request->trim_half_db)) return false;
            trim_seen = true;
        } else if (strcmp(key, "starred") == 0) {
            if (star_seen || !parse_bool(&json, &request->starred)) return false;
            star_seen = true;
        } else if (strcmp(key, "items") == 0) {
            if (items_seen || !items || !parse_items(&json, items)) return false;
            items_seen = true;
        } else if (!skip_value(&json, 1U)) {
            return false;
        }
        skip_space(&json);
        if (json.cursor >= json.end) return false;
        if (*json.cursor == '}') {
            ++json.cursor;
            break;
        }
        if (*json.cursor != ',') return false;
        ++json.cursor;
    }
    skip_space(&json);
    if (json.cursor != json.end || !action_seen) return false;
    request->has_items = items_seen;
    if (strcmp(request->action, "star") == 0) {
        /* Чужие ключи (trim/before) молча игнорировать нельзя — иначе
         * опечатка в теле выглядит как успех. */
        return star_seen && !items_seen && !name_seen && !before_seen &&
               !trim_seen && url_seen &&
               omnia_radio_url_is_http((const uint8_t *)request->url, strlen(request->url));
    }
    if (star_seen) return false;

    if (strcmp(request->action, "add") == 0) {
        char normalized[OMNIA_RADIO_STATION_CAP];
        return !items_seen && name_seen && url_seen &&
               valid_entry(request->name, request->url, normalized, sizeof(normalized));
    }
    if (strcmp(request->action, "rename") == 0) {
        char normalized[OMNIA_RADIO_STATION_CAP];
        return !items_seen && name_seen && url_seen &&
               valid_name(request->name, normalized, sizeof(normalized)) &&
               omnia_radio_url_is_http((const uint8_t *)request->url,
                                       strlen(request->url));
    }
    if (strcmp(request->action, "remove") == 0) {
        return !items_seen && url_seen && omnia_radio_url_is_http((const uint8_t *)request->url,
                                                                   strlen(request->url));
    }
    if (strcmp(request->action, "move") == 0) {
        /* Drag-and-drop: {action:"move", url, before} — before пуст/отсутствует
         * означает «в конец». Оба URL — валидные http(s). */
        if (items_seen || name_seen || star_seen || !url_seen ||
            !omnia_radio_url_is_http((const uint8_t *)request->url,
                                     strlen(request->url))) return false;
        if (!before_seen) return true; /* request->before уже "" (memset) */
        return request->before[0] == '\0' ||
               omnia_radio_url_is_http((const uint8_t *)request->before,
                                       strlen(request->before));
    }
    if (strcmp(request->action, "lufs") == 0) {
        /* LUFS-trim: {action:"lufs", url, trim} — trim в половинах дБ;
         * INT8_MAX (127) — сброс калибровки (маркер «не откалибрована»). */
        return !items_seen && !name_seen && !star_seen && trim_seen && url_seen &&
               ((request->trim_half_db >= OMNIA_LUFS_TRIM_MIN_HALF &&
                 request->trim_half_db <= OMNIA_LUFS_TRIM_MAX_HALF) ||
                request->trim_half_db == INT8_MAX) &&
               omnia_radio_url_is_http((const uint8_t *)request->url,
                                       strlen(request->url));
    }
    if (strcmp(request->action, "clear") == 0) return !items_seen && !name_seen && !url_seen;
    if (strcmp(request->action, "replace") == 0) return items_seen && !name_seen && !url_seen;
    /* Сброс всех LUFS-замеров: только action, никаких полей. */
    if (strcmp(request->action, "lufs_reset_all") == 0)
        return !items_seen && !name_seen && !url_seen && !trim_seen && !before_seen;
    return false;
}

/* ==========================================================================
 *  Пакетный импорт плейлиста (batch import): M3U/M3U8 или JSON одним телом
 * ========================================================================== */

/* Одна станция плейлиста: имя с фолбэком, полный список — дедупликация по URL.
 * Переполнение ёмкости — единственный жёсткий отказ (too_many). */
/* Нормализованный ключ URL — ЕДИНЫЙ для всех путей добавления (ручной
 * ввод в «Своей станции», импорт M3U/JSON): схема http/https = один
 * поток, схема и хост в нижнем регистре, query (стримовые подстановки)
 * сохраняется, завершающий '/' хоста срезается.
 *   https://SomaFM.com/live.mp3/  ->  somafm.com/live.mp3
 * Переполнение out (нет завершающего NUL) -> пустой ключ, -1 (caller
 * отвечает отказом). Методы локации/звёздочек НЕ нормализуют «https» из
 * исторических плейлистов — им нужен ровно тот URL, что в файле. */
static char favorites_ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool favorites_ascii_equal_ci(const char *text, const char *word,
                                     size_t len)
{
    for (size_t i = 0U; i < len; ++i) {
        if (favorites_ascii_lower(text[i]) != favorites_ascii_lower(word[i]))
            return false;
    }
    return true;
}

/* DLNA-маркер — отдельный токен в URL (/dlna/..., ?source=dlna и т.п.),
 * а не просто подстрока в имени обычной радиостанции. */
static bool favorites_url_has_dlna_marker(const char *url, size_t len)
{
    for (size_t i = 0U; i + 4U <= len; ++i) {
        if (!favorites_ascii_equal_ci(url + i, "dlna", 4U)) continue;
        const bool left_ok = (i == 0U) || url[i - 1U] == '/' ||
            url[i - 1U] == '?' || url[i - 1U] == '&' ||
            url[i - 1U] == '#' || url[i - 1U] == '=';
        const size_t after = i + 4U;
        const bool right_ok = (after == len) || url[after] == '/' ||
            url[after] == '?' || url[after] == '&' || url[after] == '#' ||
            url[after] == '=';
        if (left_ok && right_ok) return true;
    }
    return false;
}

bool omnia_radio_favorites_url_is_temporary_dlna(const char *url)
{
    if (!url || !url[0]) return false;
    const size_t len = strlen(url);
    size_t scheme_len = 0U;
    if (len >= 7U && favorites_ascii_equal_ci(url, "http://", 7U)) {
        scheme_len = 7U;
    } else if (len >= 8U && favorites_ascii_equal_ci(url, "https://", 8U)) {
        scheme_len = 8U;
    } else {
        return false;
    }
    if (favorites_url_has_dlna_marker(url, len)) return true;

    const char *authority = url + scheme_len;
    const char *authority_end = authority;
    while (*authority_end && *authority_end != '/' && *authority_end != '?' &&
           *authority_end != '#') {
        ++authority_end;
    }
    if (authority_end == authority) return false;

    /* Userinfo не является хостом: берём часть после последнего '@'. */
    const char *host = authority;
    for (const char *p = authority; p < authority_end; ++p) {
        if (*p == '@') host = p + 1;
    }
    if (host >= authority_end || *host == '[') return false; /* только IPv4 */

    const char *host_end = host;
    while (host_end < authority_end && *host_end != ':') ++host_end;
    if (host_end == host) return false;

    unsigned octets[4] = {0U, 0U, 0U, 0U};
    size_t octet_count = 0U;
    unsigned value = 0U;
    bool have_digit = false;
    for (const char *p = host; p <= host_end; ++p) {
        const char c = (p < host_end) ? *p : '.';
        if (c == '.') {
            if (!have_digit || octet_count >= 4U || value > 255U) return false;
            octets[octet_count++] = value;
            value = 0U;
            have_digit = false;
        } else if (c >= '0' && c <= '9') {
            value = value * 10U + (unsigned)(c - '0');
            if (value > 255U) return false;
            have_digit = true;
        } else {
            return false;
        }
    }
    if (octet_count != 4U) return false;

    /* Без явного порта это обычный HTTP(S)-адрес, не эфемерный DLNA-поток. */
    if (host_end >= authority_end || host_end + 1 >= authority_end) return false;
    const char *port = host_end + 1;
    unsigned port_value = 0U;
    for (const char *p = port; p < authority_end; ++p) {
        if (*p < '0' || *p > '9') return false;
        const unsigned digit = (unsigned)(*p - '0');
        if (port_value > 6553U || (port_value == 6553U && digit > 5U))
            return false;
        port_value = port_value * 10U + digit;
    }
    if (port_value < 1024U) return false;

    const unsigned a = octets[0];
    const unsigned b = octets[1];
    const bool local_ipv4 = (a == 0U) || (a == 10U) || (a == 127U) ||
        (a == 169U && b == 254U) ||
        (a == 172U && b >= 16U && b <= 31U) ||
        (a == 192U && b == 168U);
    return local_ipv4;
}

int omnia_radio_favorites_url_key(const char *url, char *out, size_t cap)
{
    if (!url || !out || cap < 4U) return -1;
    out[0] = '\0';
    const char *p = url;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;

    const char *host = p;
    const bool has_scheme = (strncmp(p, "http://", 7) == 0) ||
                            (strncmp(p, "https://", 8) == 0);
    if (has_scheme) {
        p += (p[4] == ':') ? 7 : 8;
        host = p;
    }
    /* Path/query начинается с первого '/'; пустой путь — ключ без '/'. */
    const char *slash = strchr(host, '/');
    const size_t host_len = slash ? (size_t)(slash - host) : strlen(host);
    if (host_len == 0U) return -1; /* не URL — ключ не строим */
    const char *rest = slash ? slash : host + host_len;

    size_t o = 0U;
    for (size_t i = 0U; i < host_len && o + 1U < cap; ++i) {
        const char c = host[i];
        out[o++] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    const size_t rest_len = strlen(rest);
    size_t rlen = rest_len;
    while (rlen > 0U && rest[rlen - 1U] == '/') --rlen;  /* завершающий '/' */
    if (o + rlen + 1U > cap) { out[0] = '\0'; return -1; }
    memcpy(out + o, rest, rlen);
    out[o + rlen] = '\0';
    return 0;
}

/* Индекс записи по нормализованному ключу (сравнение ключей ОБЕИХ
 * сторон: исторический плейлист может содержать http/https-варианты и
 * завершающие '/'), -1 — не найдено. Чистая функция над структурой —
 * блокировку держит caller. */
int omnia_radio_favorites_find_url(const omnia_radio_favorites_t *items,
                                   const char *url)
{
    if (!items || !url || !url[0]) return -1;
    char want[OMNIA_RADIO_FAV_URL_CAP], have[OMNIA_RADIO_FAV_URL_CAP];
    if (omnia_radio_favorites_url_key(url, want, sizeof(want)) != 0 ||
        want[0] == '\0')
        return -1;
    for (size_t i = 0U; i < items->count; ++i) {
        if (items->items[i].url[0] == '\0') continue;
        if (omnia_radio_favorites_url_key(items->items[i].url, have,
                                          sizeof(have)) != 0)
            continue;
        if (strcmp(want, have) == 0) return (int)i;
    }
    return -1;
}

/* Есть ли URL уже в списке (режим merge-импорта «Добавить к текущему») —
 * по НОРМАЛИЗОВАННОМУ ключу: импорт не плодит дубли http/https и
 * завершающих '/'. */
static bool playlist_url_present(const omnia_radio_favorites_t *items,
                                 const char *url)
{
    return omnia_radio_favorites_find_url(items, url) >= 0;
}

/* merge=false (замена списка): повторный URL (по нормализованному ключу —
 * http/https и завершающий '/' = один поток) обновляет имя на месте, ★
 * сохраняется. merge=true (дополнение к текущему плейлисту): уже
 * существующие URL ПРОПУСКАЮТСЯ — имя и ★ сохранённой станции не
 * трогаются, новые записи дописываются в конец. */
static bool playlist_add_entry(omnia_radio_favorites_t *items, const char *name,
                               const char *url, bool *too_many, bool merge)
{
    if (!items || !url || !url[0]) return true;
    const int dup = omnia_radio_favorites_find_url(items, url);
    if (dup >= 0) {
        if (merge) return true;    /* дубль не добавляем */
        char normalized_name[OMNIA_RADIO_STATION_CAP];
        if (valid_entry(name, url, normalized_name, sizeof(normalized_name)))
            omnia_radio_copy_text(items->items[dup].name,
                                  sizeof(items->items[dup].name),
                                  normalized_name);
        return true;
    }
    if (omnia_radio_favorites_upsert(items, name, url)) return true;
    if (items->count >= OMNIA_RADIO_FAVORITES_MAX) {
        if (too_many) *too_many = true;
        return false;
    }
    return omnia_radio_favorites_upsert(items, "Интернет-радио", url);
}

static bool playlist_append_json_items(json_cursor_t *json,
                                       omnia_radio_favorites_t *items,
                                       bool *too_many, bool merge)
{
    if (!items || !take_char(json, '[')) return false;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == ']') {
        ++json->cursor;
        return true;
    }
    for (;;) {
        char name[OMNIA_RADIO_STATION_CAP];
        char url[OMNIA_RADIO_URL_CAP];
        bool starred = false;
        if (!parse_favorite_item(json, name, sizeof(name), url, sizeof(url), &starred)) return false;
        /* В merge-режиме ★ файла не применяется к уже сохранённой станции. */
        const bool existed = merge && playlist_url_present(items, url);
        if (url[0] && !playlist_add_entry(items, name, url, too_many, merge)) return false;
        if (!existed) (void)omnia_radio_favorites_set_star(items, url, starred);
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == ']') {
            ++json->cursor;
            return true;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
}

/* JSON-экспорт вида {"items"|"favorites"|"stations":[…]} с произвольными
 * окружными ключами — как отдают каталоги станций. */
static bool playlist_append_json_object(json_cursor_t *json,
                                        omnia_radio_favorites_t *items,
                                        bool *too_many, bool merge)
{
    if (!items || !take_char(json, '{')) return false;
    skip_space(json);
    if (json->cursor < json->end && *json->cursor == '}') {
        ++json->cursor;
        return true;
    }
    for (;;) {
        char key[24];
        if (!parse_json_string(json, key, sizeof(key)) || !take_char(json, ':')) return false;
        if (strcmp(key, "items") == 0 || strcmp(key, "favorites") == 0 ||
            strcmp(key, "stations") == 0) {
            if (!playlist_append_json_items(json, items, too_many, merge)) return false;
        } else if (!skip_value(json, 1U)) {
            return false;
        }
        skip_space(json);
        if (json->cursor >= json->end) return false;
        if (*json->cursor == '}') {
            ++json->cursor;
            return true;
        }
        if (*json->cursor != ',') return false;
        ++json->cursor;
    }
}

static bool line_starts_ci(const char *line, size_t line_len, const char *prefix)
{
    for (size_t i = 0U; prefix[i] != '\0'; ++i) {
        if (i >= line_len) return false;
        char a = line[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static void playlist_url_host(const char *url, char *out, size_t cap)
{
    if (!url || !out || cap == 0U) return;
    out[0] = '\0';
    const char *p = strstr(url, "://");
    if (!p) return;
    p += 3;
    const char *end = p;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#' && *end != ':') ++end;
    const size_t n = (size_t)(end - p);
    if (n == 0U || n >= cap) return;
    memcpy(out, p, n);
    out[n] = '\0';
}

static void copy_trimmed(char *dst, size_t cap, const char *src, size_t len)
{
    if (!dst || cap == 0U) return;
    while (len > 0U && (src[0] == ' ' || src[0] == '\t')) { ++src; --len; }
    while (len > 0U && (src[len - 1U] == ' ' || src[len - 1U] == '\t')) --len;
    if (len >= cap) len = cap - 1U;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool playlist_append_m3u(const char *body, size_t len,
                                omnia_radio_favorites_t *items,
                                bool *too_many, bool merge)
{
    char pending_name[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
    char host[OMNIA_RADIO_STATION_CAP];
    pending_name[0] = '\0';
    size_t pos = 0U;
    while (pos < len) {
        size_t stop = pos;
        while (stop < len && body[stop] != '\n') ++stop;
        size_t start = pos;
        while (stop > start && (body[stop - 1U] == '\r' || body[stop - 1U] == ' ' ||
                                body[stop - 1U] == '\t')) --stop;
        while (start < stop && (body[start] == ' ' || body[start] == '\t')) ++start;
        const size_t line_len = stop - start;
        pos = stop < len ? stop + 1U : len;

        if (line_len == 0U) continue;
        const char *line = body + start;
        if (line[0] == '#') {
            if (line_starts_ci(line, line_len, "#EXTINF:")) {
                pending_name[0] = '\0';
                for (size_t i = 8U; i < line_len; ++i) {
                    if (line[i] == ',') {
                        copy_trimmed(pending_name, sizeof(pending_name),
                                     line + i + 1U, line_len - i - 1U);
                        break;
                    }
                }
            }
            continue;
        }
        if (line_len >= sizeof(url)) continue;   /* URL длиннее лимита — мимо */
        copy_trimmed(url, sizeof(url), line, line_len);
        if (!url[0] ||
            !omnia_radio_url_is_http((const uint8_t *)url, strlen(url))) continue;

        const char *name = pending_name[0] ? pending_name : NULL;
        if (!name) {
            playlist_url_host(url, host, sizeof(host));
            name = host[0] ? host : "Интернет-радио";
        }
        if (!playlist_add_entry(items, name, url, too_many, merge)) return false;
        pending_name[0] = '\0';
    }
    return true;
}

/* ==========================================================================
 *  CSV-импорт (Этап 2.1, совместимость с ё-радио / Youradio_Omnia_ESP32S3):
 *  «Название;URL» либо «Название;URL;Жанр», а также ТАБ-формат ё-радио
 *  «Название\tURL\t0» (3-я колонка — числовой флаг), UTF-8, разделитель
 *  ; или , или \t (автоопределение по первой строке с URL), экранирование
 *  кавычками RFC 4180: поле в двойных кавычках, внутренняя кавычка — "".
 * ========================================================================== */

#define CSV_MAX_FIELDS 6U

typedef struct {
    const char *ptr;
    size_t len;
    bool quoted;
} csv_field_t;

/* Разбор строки на поля (raw-срезы без копирования). Кавычечное поле может
 * содержать разделитель и удвоенные кавычки; хвост после закрывающей кавычки
 * до разделителя игнорируется (в формате ё-радио его нет). */
static size_t csv_split_line(const char *line, size_t len, char delim,
                             csv_field_t *fields, size_t max_fields)
{
    if (!line || !fields || max_fields == 0U) return 0U;
    size_t n = 0U;
    size_t i = 0U;
    while (i <= len && n < max_fields) {
        csv_field_t f;
        f.quoted = false;
        if (i < len && line[i] == '"') {
            f.quoted = true;
            ++i;
            f.ptr = line + i;
            while (i < len) {
                if (line[i] == '"') {
                    if (i + 1U < len && line[i + 1U] == '"') {
                        i += 2U;   /* "" — экранированная кавычка */
                        continue;
                    }
                    break;         /* закрывающая кавычка */
                }
                ++i;
            }
            f.len = (size_t)(line + i - f.ptr);
            if (i < len && line[i] == '"') ++i;
            while (i < len && line[i] != delim) ++i;   /* хвост поля */
        } else {
            const size_t start = i;
            while (i < len && line[i] != delim) ++i;
            f.ptr = line + start;
            f.len = i - start;
        }
        fields[n++] = f;
        if (i < len && line[i] == delim) {
            ++i;
            if (i >= len) {
                /* Завершающий разделитель — последнее пустое поле. */
                if (n < max_fields) {
                    fields[n].ptr = line + len;
                    fields[n].len = 0U;
                    fields[n].quoted = false;
                    ++n;
                }
                break;
            }
        } else {
            break;
        }
    }
    return n;
}

/* Копия поля в NUL-терминированный буфер: кавычки раскрываются ("" → "),
 * некотированное поле обрезается по краям. */
static void csv_field_copy(const csv_field_t *f, char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    if (!f || f->len == 0U) {
        out[0] = '\0';
        return;
    }
    if (f->quoted) {
        size_t o = 0U;
        for (size_t i = 0U; i < f->len && o + 1U < cap; ++i) {
            char c = f->ptr[i];
            if (c == '"' && i + 1U < f->len && f->ptr[i + 1U] == '"') ++i;
            out[o++] = c;
        }
        out[o] = '\0';
        return;
    }
    size_t start = 0U;
    size_t stop = f->len;
    while (start < stop && (f->ptr[start] == ' ' || f->ptr[start] == '\t')) ++start;
    while (stop > start && (f->ptr[stop - 1U] == ' ' || f->ptr[stop - 1U] == '\t')) --stop;
    size_t n = stop - start;
    if (n >= cap) n = cap - 1U;
    memcpy(out, f->ptr + start, n);
    out[n] = '\0';
}

static bool csv_field_is_http(const csv_field_t *f)
{
    return f && f->len > 0U &&
           omnia_radio_url_is_http((const uint8_t *)f->ptr, f->len);
}

/* Автоопределение разделителя: первая строка, в которой http(s)-URL стоит НЕ
 * первым полем (формат «Название;URL»), даёт и файл, и разделитель. Кандидаты
 * — ';', ',' и '\t': реальные .csv из ё-радио (Youradio_Omnia_ESP32S3)
 * разделены ТАБУЛЯЦИЕЙ, формат строки «Название\tURL\t0» (3-я колонка —
 * числовой флаг, парсер её отбрасывает). Один bare-URL из M3U (URL —
 * единственное поле) CSV не детектит: парсер останется m3u. Возвращает
 * false, если CSV-строк с URL нет. */
static bool csv_detect_delim(const char *body, size_t len, char *delim_out)
{
    if (!body || !delim_out || len == 0U) return false;
    static const char delims[3] = { ';', ',', '\t' };
    size_t pos = 0U;
    while (pos < len) {
        size_t stop = pos;
        while (stop < len && body[stop] != '\n') ++stop;
        size_t line_end = stop;
        while (line_end > pos && (body[line_end - 1U] == '\r' ||
                                  body[line_end - 1U] == ' ')) --line_end;
        const char *line = body + pos;
        const size_t line_len = line_end - pos;
        for (size_t d = 0U; d < 3U; ++d) {
            csv_field_t fields[CSV_MAX_FIELDS];
            const size_t n = csv_split_line(line, line_len, delims[d],
                                            fields, CSV_MAX_FIELDS);
            for (size_t i = 1U; i < n; ++i) {
                if (csv_field_is_http(&fields[i])) {
                    *delim_out = delims[d];
                    return true;
                }
            }
        }
        pos = stop < len ? stop + 1U : len;
    }
    return false;
}

static bool playlist_append_csv(const char *body, size_t len, char delim,
                                omnia_radio_favorites_t *items, bool *too_many,
                                bool merge)
{
    if (!body || !items || len == 0U) return false;
    char name[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
    char host[OMNIA_RADIO_STATION_CAP];
    size_t pos = 0U;
    while (pos < len) {
        size_t stop = pos;
        while (stop < len && body[stop] != '\n') ++stop;
        size_t line_end = stop;
        while (line_end > pos && (body[line_end - 1U] == '\r')) --line_end;
        const char *line = body + pos;
        const size_t line_len = line_end - pos;
        pos = stop < len ? stop + 1U : len;
        if (line_len == 0U) continue;

        csv_field_t fields[CSV_MAX_FIELDS];
        const size_t n = csv_split_line(line, line_len, delim,
                                        fields, CSV_MAX_FIELDS);
        /* URL — первое http-поле после названия («Название;URL[;Жанр]»);
         * строки без него (заголовок «Название;URL», пустые, комментарии)
         * пропускаются. */
        size_t url_idx = n;
        for (size_t i = 1U; i < n; ++i) {
            if (csv_field_is_http(&fields[i])) {
                url_idx = i;
                break;
            }
        }
        if (url_idx == n) continue;
        csv_field_copy(&fields[url_idx], url, sizeof(url));
        if (!url[0] ||
            !omnia_radio_url_is_http((const uint8_t *)url, strlen(url))) continue;
        /* Название — поле перед URL («Название;URL[;Жанр]»); без него
         * (заголовок «Название;URL», пустая ячейка) — host как в M3U. */
        name[0] = '\0';
        if (url_idx > 0U) csv_field_copy(&fields[url_idx - 1U], name, sizeof(name));
        const char *entry_name;
        if (name[0]) {
            entry_name = name;
        } else {
            playlist_url_host(url, host, sizeof(host));
            entry_name = host[0] ? host : "Интернет-радио";
        }
        if (!playlist_add_entry(items, entry_name, url, too_many, merge))
            return false;
    }
    return true;
}

static bool parse_playlist_common(const char *body, size_t len,
                                  omnia_radio_favorites_t *items,
                                  bool *too_many, bool merge)
{
    if (too_many) *too_many = false;
    if (!body || !items || len < 1U || len > OMNIA_RADIO_FAVORITES_JSON_MAX)
        return false;
    if (!merge) items->count = 0U;   /* замена: полный новый список */

    size_t start = 0U;
    if (len >= 3U && (uint8_t)body[0] == 0xefU && (uint8_t)body[1] == 0xbbU &&
        (uint8_t)body[2] == 0xbfU) start = 3U;   /* UTF-8 BOM */
    while (start < len && json_space(body[start])) ++start;
    if (start >= len) return false;

    bool ok;
    if (body[start] == '[' || body[start] == '{') {
        json_cursor_t json = { .cursor = body + start, .end = body + len };
        ok = body[start] == '['
            ? playlist_append_json_items(&json, items, too_many, merge)
            : playlist_append_json_object(&json, items, too_many, merge);
        skip_space(&json);
        if (ok && json.cursor != json.end) ok = false;
    } else {
        /* Этап 2.1: CSV ё-радио распознаётся до M3U (bare-URL M3U в CSV не
         * превращаются: нужен http как НЕ первое поле строки). */
        char delim = ';';
        if (csv_detect_delim(body + start, len - start, &delim)) {
            ok = playlist_append_csv(body + start, len - start, delim,
                                     items, too_many, merge);
        } else {
            ok = playlist_append_m3u(body + start, len - start, items,
                                     too_many, merge);
        }
    }
    return ok && items->count > 0U;
}

bool omnia_radio_favorites_parse_playlist(const char *body, size_t len,
                                          omnia_radio_favorites_t *items,
                                          bool *too_many)
{
    return parse_playlist_common(body, len, items, too_many, false);
}

bool omnia_radio_favorites_parse_playlist_merge(const char *body, size_t len,
                                                omnia_radio_favorites_t *items,
                                                bool *too_many)
{
    /* Режим «Добавить к текущему» (Б6): items — КОПИЯ сохранённого
     * плейлиста, список НЕ сбрасывается; записи с существующим URL
     * пропускаются (имя и ★ не меняются), новые дописываются в конец. */
    return parse_playlist_common(body, len, items, too_many, true);
}
