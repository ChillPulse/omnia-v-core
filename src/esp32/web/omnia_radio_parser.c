/* Bounded, host-testable HTTP/ICY/playlist parsing used by the radio worker. */
#include "omnia_radio_parser.h"

#include <string.h>

static uint8_t ascii_lower(uint8_t c)
{
    return (c >= (uint8_t)'A' && c <= (uint8_t)'Z')
        ? (uint8_t)(c + ((uint8_t)'a' - (uint8_t)'A')) : c;
}

static bool ascii_space(uint8_t c)
{
    return c == (uint8_t)' ' || c == (uint8_t)'\t' || c == (uint8_t)'\r' ||
           c == (uint8_t)'\n' || c == (uint8_t)'\v' || c == (uint8_t)'\f';
}

static bool span_equal_ci(const uint8_t *text, size_t text_len,
                          const char *literal, size_t literal_len)
{
    if (!text || !literal || text_len < literal_len) return false;
    for (size_t i = 0U; i < literal_len; ++i) {
        if (ascii_lower(text[i]) != ascii_lower((uint8_t)literal[i])) return false;
    }
    return true;
}

static bool cstr_equal_ci(const char *text, const char *literal)
{
    if (!text || !literal) return false;
    size_t i = 0U;
    while (text[i] != '\0' && literal[i] != '\0' &&
           ascii_lower((uint8_t)text[i]) == ascii_lower((uint8_t)literal[i])) {
        ++i;
    }
    return text[i] == '\0' && literal[i] == '\0';
}

static bool contains_ci(const char *text, const char *needle)
{
    if (!text || !needle || needle[0] == '\0') return false;
    for (const char *p = text; *p != '\0'; ++p) {
        size_t i = 0U;
        while (needle[i] != '\0' && p[i] != '\0' &&
               ascii_lower((uint8_t)p[i]) == ascii_lower((uint8_t)needle[i])) {
            ++i;
        }
        if (needle[i] == '\0') return true;
    }
    return false;
}

void omnia_radio_copy_text(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0U) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t n = 0U;
    while (n < cap - 1U && src[n] != '\0') ++n;
    memmove(dst, src, n);
    dst[n] = '\0';
}

bool omnia_radio_url_is_http(const uint8_t *url, size_t len)
{
    if (!url || len == 0U) return false;

    size_t scheme_len;
    if (span_equal_ci(url, len, "http://", 7U)) {
        scheme_len = 7U;
    } else if (span_equal_ci(url, len, "https://", 8U)) {
        scheme_len = 8U;
    } else {
        return false;
    }
    if (len <= scheme_len) return false;

    size_t authority_end = scheme_len;
    while (authority_end < len && url[authority_end] != (uint8_t)'/' &&
           url[authority_end] != (uint8_t)'?' && url[authority_end] != (uint8_t)'#') {
        ++authority_end;
    }
    if (authority_end == scheme_len) return false;

    /* If userinfo is present, validate the host after its final '@'. */
    size_t host_start = scheme_len;
    for (size_t i = scheme_len; i < authority_end; ++i) {
        if (url[i] == (uint8_t)'@') host_start = i + 1U;
    }
    if (host_start >= authority_end) return false;

    size_t port_start = authority_end;
    if (url[host_start] == (uint8_t)'[') {
        size_t close = host_start + 1U;
        while (close < authority_end && url[close] != (uint8_t)']') ++close;
        if (close == authority_end || close == host_start + 1U) return false;
        if (close + 1U < authority_end) {
            if (url[close + 1U] != (uint8_t)':') return false;
            port_start = close + 2U;
        } else if (close + 1U == authority_end) {
            port_start = authority_end;
        }
    } else {
        size_t host_end = host_start;
        while (host_end < authority_end && url[host_end] != (uint8_t)':') ++host_end;
        if (host_end == host_start) return false;
        if (host_end < authority_end) port_start = host_end + 1U;
    }
    if (port_start < authority_end) {
        for (size_t i = port_start; i < authority_end; ++i) {
            if (url[i] < (uint8_t)'0' || url[i] > (uint8_t)'9') return false;
        }
    } else if (port_start == authority_end && authority_end > scheme_len &&
               url[authority_end - 1U] == (uint8_t)':') {
        return false; /* An explicit port cannot be empty. */
    }

    /* HTTP request targets cannot contain whitespace, controls or embedded NUL. */
    for (size_t i = 0U; i < len; ++i) {
        if (url[i] == 0U || url[i] <= 0x20U || url[i] == 0x7fU) return false;
    }
    return true;
}

static bool append_url_part(char *out, size_t out_cap, size_t *used,
                            const char *part, size_t part_len)
{
    if (!out || !used || (!part && part_len > 0U) || *used >= out_cap ||
        part_len > out_cap - *used - 1U) {
        return false;
    }
    if (part_len > 0U) memmove(out + *used, part, part_len);
    *used += part_len;
    out[*used] = '\0';
    return true;
}

static bool normalize_http_url_path(char *url, size_t out_cap)
{
    size_t url_len = strlen(url);
    const size_t scheme_len = span_equal_ci((const uint8_t *)url, url_len,
                                             "https://", 8U) ? 8U : 7U;
    size_t authority_end = scheme_len;
    while (authority_end < url_len && url[authority_end] != '/' &&
           url[authority_end] != '?' && url[authority_end] != '#') {
        ++authority_end;
    }
    size_t path_end = authority_end;
    while (path_end < url_len && url[path_end] != '?' && url[path_end] != '#') {
        ++path_end;
    }
    if (path_end == authority_end) return true;

    /* Remove only literal dot segments. Work in place so repeated slashes and
     * all other path bytes remain unchanged. `path_end` excludes query/fragment. */
    const size_t path_start = authority_end;
    size_t pos = path_start;
    while (pos < path_end) {
        if (url[pos] != '/') {
            ++pos;
            continue;
        }

        if (pos + 2U < path_end && url[pos + 1U] == '.' &&
            url[pos + 2U] == '/') {
            /* /./ -> / */
            const size_t source = pos + 3U;
            memmove(url + pos + 1U, url + source, url_len - source + 1U);
            path_end -= 2U;
            url_len -= 2U;
            continue;
        }
        if (pos + 2U == path_end && url[pos + 1U] == '.') {
            /* A final /. is equivalent to the trailing slash. */
            const size_t source = pos + 2U;
            memmove(url + pos + 1U, url + source, url_len - source + 1U);
            --path_end;
            --url_len;
            pos = path_end;
            continue;
        }
        if (pos + 2U < path_end && url[pos + 1U] == '.' &&
            url[pos + 2U] == '.' &&
            (pos + 3U == path_end || url[pos + 3U] == '/')) {
            /* Remove the previous segment and /.., keeping the following '/'. */
            size_t remove_start = pos;
            size_t previous = pos;
            while (previous > path_start && url[previous - 1U] != '/') --previous;
            if (previous > path_start) remove_start = previous - 1U;
            const size_t source = pos + 3U;
            const size_t removed = source - remove_start;
            memmove(url + remove_start, url + source, url_len - source + 1U);
            path_end -= removed;
            url_len -= removed;
            if (source == path_end + removed &&
                (path_end == path_start || url[path_end - 1U] != '/')) {
                if (url_len + 1U >= out_cap) return false;
                memmove(url + path_end + 1U, url + path_end,
                        url_len - path_end + 1U);
                url[path_end] = '/';
                ++path_end;
                ++url_len;
            }
            pos = path_start;
            continue;
        }
        ++pos;
    }
    return true;
}

static bool finish_resolved_url(char *out, size_t out_cap, size_t used)
{
    if (!out || out_cap == 0U) return false;
    if (used == 0U || used >= out_cap) {
        out[0] = '\0';
        return false;
    }
    out[used] = '\0';
    if (!normalize_http_url_path(out, out_cap)) {
        out[0] = '\0';
        return false;
    }
    used = strlen(out);
    if (!omnia_radio_url_is_http((const uint8_t *)out, used)) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool omnia_radio_url_resolve(const char *base_url, const char *location,
                             char *out, size_t out_cap)
{
    if (out && out_cap > 0U) out[0] = '\0';
    if (!base_url || !location || !out || out_cap == 0U) return false;

    const size_t base_len = strlen(base_url);
    if (!omnia_radio_url_is_http((const uint8_t *)base_url, base_len)) return false;

    size_t location_start = 0U;
    size_t location_end = strlen(location);
    while (location_start < location_end &&
           ascii_space((uint8_t)location[location_start])) ++location_start;
    while (location_end > location_start &&
           ascii_space((uint8_t)location[location_end - 1U])) --location_end;
    if (location_start == location_end) return false;
    const char *reference = location + location_start;
    size_t reference_len = location_end - location_start;
    for (size_t i = 0U; i < reference_len; ++i) {
        if (reference[i] == '#') {
            reference_len = i; /* Fragments are never part of an HTTP request. */
            break;
        }
    }

    /* Absolute HTTP(S) redirects need no base URL components. */
    if (span_equal_ci((const uint8_t *)reference, reference_len, "http://", 7U) ||
        span_equal_ci((const uint8_t *)reference, reference_len, "https://", 8U)) {
        if (reference_len == 0U || reference_len >= out_cap ||
            !omnia_radio_url_is_http((const uint8_t *)reference, reference_len)) {
            return false;
        }
        memmove(out, reference, reference_len);
        out[reference_len] = '\0';
        return finish_resolved_url(out, out_cap, reference_len);
    }

    /* Other URI schemes (for example ftp:) are not valid HTTP redirects.
     * A colon in the first path segment is not a relative-path reference. */
    size_t first_segment_end = 0U;
    while (first_segment_end < reference_len && reference[first_segment_end] != '/' &&
           reference[first_segment_end] != '?') {
        if (reference[first_segment_end] == ':') return false;
        ++first_segment_end;
    }

    const size_t scheme_len = span_equal_ci((const uint8_t *)base_url, base_len,
                                             "https://", 8U) ? 8U : 7U;
    size_t authority_end = scheme_len;
    while (authority_end < base_len && base_url[authority_end] != '/' &&
           base_url[authority_end] != '?' && base_url[authority_end] != '#') {
        ++authority_end;
    }

    size_t used = 0U;
    if (reference_len >= 2U && reference[0] == '/' && reference[1] == '/') {
        if (!append_url_part(out, out_cap, &used, base_url, scheme_len) ||
            !append_url_part(out, out_cap, &used, reference + 2U,
                             reference_len - 2U)) {
            return false;
        }
        return finish_resolved_url(out, out_cap, used);
    }

    /* A fragment-only Location resolves to the same resource without fragment. */
    if (reference_len == 0U) {
        size_t base_resource_len = 0U;
        while (base_resource_len < base_len && base_url[base_resource_len] != '#') {
            ++base_resource_len;
        }
        if (!append_url_part(out, out_cap, &used, base_url, base_resource_len)) return false;
        return finish_resolved_url(out, out_cap, used);
    }

    if (reference[0] == '/') {
        if (!append_url_part(out, out_cap, &used, base_url, authority_end) ||
            !append_url_part(out, out_cap, &used, reference, reference_len)) {
            return false;
        }
        return finish_resolved_url(out, out_cap, used);
    }

    size_t base_path_end = authority_end;
    while (base_path_end < base_len && base_url[base_path_end] != '?' &&
           base_url[base_path_end] != '#') {
        ++base_path_end;
    }
    if (reference[0] == '?') {
        if (!append_url_part(out, out_cap, &used, base_url, base_path_end) ||
            !append_url_part(out, out_cap, &used, reference, reference_len)) {
            return false;
        }
        return finish_resolved_url(out, out_cap, used);
    }

    size_t directory_end = base_path_end;
    while (directory_end > authority_end && base_url[directory_end - 1U] != '/') {
        --directory_end;
    }
    if (!append_url_part(out, out_cap, &used, base_url, directory_end)) return false;
    if (directory_end == authority_end &&
        (base_path_end == authority_end || base_url[directory_end] != '/')) {
        if (!append_url_part(out, out_cap, &used, "/", 1U)) return false;
    }
    if (!append_url_part(out, out_cap, &used, reference, reference_len)) return false;
    return finish_resolved_url(out, out_cap, used);
}

void omnia_radio_parser_init(omnia_radio_parser_t *parser, bool playlist_mode)
{
    if (!parser) return;
    memset(parser, 0, sizeof(*parser));
    parser->playlist_mode = playlist_mode;
    parser->audio_mode = !playlist_mode;
}

static bool parse_u32_decimal(const char *text, uint32_t *out)
{
    if (!text || !out) return false;
    const uint8_t *p = (const uint8_t *)text;
    while (ascii_space(*p)) ++p;
    if (*p < (uint8_t)'0' || *p > (uint8_t)'9') return false;

    uint32_t value = 0U;
    do {
        const uint32_t digit = (uint32_t)(*p - (uint8_t)'0');
        if (value > (UINT32_MAX - digit) / 10U) return false;
        value = value * 10U + digit;
        ++p;
    } while (*p >= (uint8_t)'0' && *p <= (uint8_t)'9');

    while (ascii_space(*p)) ++p;
    if (*p != 0U) return false;
    *out = value;
    return true;
}

static void copy_header_text(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0U) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0U;
    while (i < cap - 1U && src[i] != '\0') {
        const uint8_t c = (uint8_t)src[i];
        dst[i] = (c < 0x20U || c == 0x7fU) ? ' ' : (char)c;
        ++i;
    }
    dst[i] = '\0';
}

bool omnia_radio_parser_header(omnia_radio_parser_t *parser,
                               const char *key, const char *value)
{
    if (!parser || !key || !value) return false;

    if (cstr_equal_ci(key, "icy-metaint")) {
        uint32_t interval;
        if (!parse_u32_decimal(value, &interval)) return false;
        parser->icy_interval = interval;
        parser->icy_audio_left = interval;
        parser->icy_meta_left = 0U;
        parser->icy_metadata_len = 0U;
        parser->icy_metadata[0] = '\0';
        parser->icy_length_next = false;
    } else if (cstr_equal_ci(key, "icy-name")) {
        copy_header_text(parser->station, sizeof(parser->station), value);
    } else if (cstr_equal_ci(key, "icy-br") ||
               cstr_equal_ci(key, "icy-bitrate")) {
        /* Этап 2.1: заявленный битрейт (кбит/с, поле uint16 — потолок 65535).
         * Мусорное значение молча игнорируем (в отличие от icy-metaint,
         * ломающего разбор ICY-потока). */
        uint32_t bitrate;
        if (parse_u32_decimal(value, &bitrate) && bitrate <= 65535U) {
            parser->bitrate_kbps = (uint16_t)bitrate;
        }
    } else if (cstr_equal_ci(key, "content-type")) {
        copy_header_text(parser->content_type, sizeof(parser->content_type), value);
        parser->text_plain_pending = false;
        parser->body_probe_len = 0U;
        if (contains_ci(value, "mpegurl") || contains_ci(value, "scpls") ||
            contains_ci(value, "application/pls+xml")) {
            parser->playlist_mode = true;
            parser->audio_mode = false;
        } else if (contains_ci(value, "text/plain")) {
            /* Many stations label both M3U documents and their MPEG stream as
             * text/plain. Do not buffer a live stream as a playlist until its
             * first body bytes actually match one of the playlist signatures. */
            parser->playlist_mode = false;
            parser->audio_mode = false;
            parser->text_plain_pending = true;
        } else if (contains_ci(value, "audio/") ||
                   contains_ci(value, "application/octet-stream")) {
            parser->playlist_mode = false;
            parser->audio_mode = true;
        }
    }
    return true;
}

static void classify_text_plain(omnia_radio_parser_t *parser, bool playlist)
{
    parser->text_plain_pending = false;
    parser->playlist_mode = playlist;
    parser->audio_mode = !playlist;
}

bool omnia_radio_parser_probe_text_plain(omnia_radio_parser_t *parser,
                                         const uint8_t *input, size_t input_len,
                                         size_t *consumed)
{
    static const char *const signatures[] = {
        "#EXTM3U", "[playlist]", "http://", "https://"
    };
    if (consumed) *consumed = 0U;
    if (!parser || !consumed || (input_len > 0U && !input)) return false;
    if (!parser->text_plain_pending) return true;

    for (size_t i = 0U; i < input_len; ++i) {
        if (parser->body_probe_len >= sizeof(parser->body_probe)) {
            classify_text_plain(parser, false);
            return true;
        }
        parser->body_probe[parser->body_probe_len++] = input[i];
        *consumed = i + 1U;

        bool possible_prefix = false;
        bool complete_signature = false;
        for (size_t candidate = 0U;
             candidate < sizeof(signatures) / sizeof(signatures[0]); ++candidate) {
            const size_t signature_len = strlen(signatures[candidate]);
            if (parser->body_probe_len <= signature_len &&
                span_equal_ci(parser->body_probe, parser->body_probe_len,
                              signatures[candidate], parser->body_probe_len)) {
                possible_prefix = true;
                if (parser->body_probe_len == signature_len) {
                    complete_signature = true;
                }
            }
        }
        if (complete_signature) {
            classify_text_plain(parser, true);
            return true;
        }
        if (!possible_prefix) {
            classify_text_plain(parser, false);
            return true;
        }
    }
    return true;
}

void omnia_radio_parser_finish_body(omnia_radio_parser_t *parser)
{
    if (parser && parser->text_plain_pending) {
        classify_text_plain(parser, false);
    }
}

bool omnia_radio_playlist_append(uint8_t *dst, size_t cap, size_t *used,
                                 const uint8_t *src, size_t len)
{
    if (!dst || !used || cap == 0U || *used >= cap || (len > 0U && !src)) return false;
    const size_t available = cap - 1U - *used;
    if (len > available) return false;

    if (len > 0U) memmove(dst + *used, src, len);
    *used += len;
    dst[*used] = '\0';
    return true;
}

static bool url_line(const uint8_t *line, size_t line_len,
                     char *out, size_t out_cap)
{
    if (!omnia_radio_url_is_http(line, line_len) || line_len >= out_cap) return false;
    memmove(out, line, line_len);
    out[line_len] = '\0';
    return true;
}

bool omnia_radio_playlist_extract_url(const uint8_t *body, size_t body_len,
                                      char *out, size_t out_cap)
{
    if (out && out_cap > 0U) out[0] = '\0';
    if (!body || body_len == 0U || !out || out_cap == 0U) return false;

    size_t pos = 0U;
    while (pos < body_len) {
        const size_t line_start = pos;
        while (pos < body_len && body[pos] != (uint8_t)'\r' &&
               body[pos] != (uint8_t)'\n') {
            if (body[pos] == 0U) return false;
            ++pos;
        }
        size_t line_end = pos;
        while (pos < body_len && (body[pos] == (uint8_t)'\r' ||
                                  body[pos] == (uint8_t)'\n')) {
            ++pos;
        }

        size_t first = line_start;
        while (first < line_end && ascii_space(body[first])) ++first;
        while (line_end > first && ascii_space(body[line_end - 1U])) --line_end;
        if (first == line_end || body[first] == (uint8_t)'#' ||
            body[first] == (uint8_t)'[') {
            continue;
        }

        size_t value_start = first;
        if (line_end - first >= 4U && span_equal_ci(body + first, line_end - first, "File", 4U)) {
            size_t equals = first + 4U;
            while (equals < line_end && body[equals] != (uint8_t)'=') ++equals;
            if (equals == line_end) continue;
            value_start = equals + 1U;
            while (value_start < line_end && ascii_space(body[value_start])) ++value_start;
            while (line_end > value_start && ascii_space(body[line_end - 1U])) --line_end;
        }

        if (value_start < line_end &&
            (span_equal_ci(body + value_start, line_end - value_start, "http://", 7U) ||
             span_equal_ci(body + value_start, line_end - value_start, "https://", 8U))) {
            return url_line(body + value_start, line_end - value_start, out, out_cap);
        }
    }
    return false;
}

static bool parse_stream_title(const uint8_t *metadata, size_t metadata_len,
                               char *out, size_t out_cap)
{
    static const char field[] = "StreamTitle";
    if (!metadata || !out || out_cap == 0U) return false;

    for (size_t i = 0U; i + (sizeof(field) - 1U) <= metadata_len; ++i) {
        if (!span_equal_ci(metadata + i, metadata_len - i, field, sizeof(field) - 1U)) continue;

        size_t value = i + sizeof(field) - 1U;
        while (value < metadata_len && (metadata[value] == (uint8_t)' ' ||
                                        metadata[value] == (uint8_t)'\t')) ++value;
        if (value >= metadata_len || metadata[value] != (uint8_t)'=') continue;
        ++value;
        while (value < metadata_len && (metadata[value] == (uint8_t)' ' ||
                                        metadata[value] == (uint8_t)'\t')) ++value;

        uint8_t quote = 0U;
        if (value < metadata_len && (metadata[value] == (uint8_t)'\'' ||
                                     metadata[value] == (uint8_t)'"')) {
            quote = metadata[value++];
        }

        size_t cursor = value;
        size_t visible = 0U;
        while (cursor < metadata_len && metadata[cursor] != 0U &&
               !(quote != 0U && metadata[cursor] == quote) &&
               !(quote == 0U && metadata[cursor] == (uint8_t)';')) {
            if (metadata[cursor] == (uint8_t)'\\' && quote != 0U &&
                cursor + 1U < metadata_len && metadata[cursor + 1U] == quote) {
                cursor += 2U;
            } else {
                ++cursor;
            }
            ++visible;
        }
        if (visible == 0U) continue;

        /* Skip leading spaces without using a task-stack staging buffer. */
        while (value < cursor && ascii_space(metadata[value])) ++value;
        if (value == cursor) continue;
        size_t written = 0U;
        while (value < cursor && written < out_cap - 1U) {
            uint8_t c = metadata[value++];
            if (c == (uint8_t)'\\' && quote != 0U && value < cursor && metadata[value] == quote) {
                c = quote;
                ++value;
            }
            out[written++] = (c < 0x20U || c == 0x7fU) ? ' ' : (char)c;
        }
        out[written] = '\0';
        return written > 0U;
    }
    return false;
}

bool omnia_radio_icy_feed(omnia_radio_parser_t *parser,
                          const uint8_t *input, size_t input_len,
                          size_t *input_consumed,
                          uint8_t *audio_out, size_t audio_cap,
                          size_t *audio_len)
{
    if (!parser || !input_consumed || !audio_len || !audio_out || audio_cap == 0U ||
        (input_len > 0U && !input)) {
        return false;
    }
    *input_consumed = 0U;
    *audio_len = 0U;
    parser->title_updated = false;

    size_t in = 0U;
    size_t out = 0U;
    while (in < input_len && out < audio_cap) {
        if (parser->icy_interval == 0U) {
            size_t take = input_len - in;
            if (take > audio_cap - out) take = audio_cap - out;
            memmove(audio_out + out, input + in, take);
            in += take;
            out += take;
            continue;
        }

        if (parser->icy_length_next) {
            parser->icy_meta_left = (uint32_t)input[in++] * 16U;
            parser->icy_metadata_len = 0U;
            parser->icy_metadata[0] = '\0';
            parser->icy_length_next = false;
            if (parser->icy_meta_left == 0U) parser->icy_audio_left = parser->icy_interval;
            continue;
        }

        if (parser->icy_meta_left > 0U) {
            const uint8_t c = input[in++];
            if (parser->icy_metadata_len < sizeof(parser->icy_metadata) - 1U) {
                parser->icy_metadata[parser->icy_metadata_len++] = (char)c;
                parser->icy_metadata[parser->icy_metadata_len] = '\0';
            }
            --parser->icy_meta_left;
            if (parser->icy_meta_left == 0U) {
                if (parse_stream_title((const uint8_t *)parser->icy_metadata,
                                       parser->icy_metadata_len,
                                       parser->title, sizeof(parser->title))) {
                    parser->title_updated = true;
                }
                parser->icy_audio_left = parser->icy_interval;
            }
            continue;
        }

        if (parser->icy_audio_left == 0U) {
            /* Invalid caller/state combination: do not spin or underflow. */
            *input_consumed = in;
            *audio_len = out;
            return false;
        }
        size_t take = input_len - in;
        if (take > parser->icy_audio_left) take = parser->icy_audio_left;
        if (take > audio_cap - out) take = audio_cap - out;
        if (take == 0U) break;
        memmove(audio_out + out, input + in, take);
        in += take;
        out += take;
        parser->icy_audio_left -= (uint32_t)take;
        if (parser->icy_audio_left == 0U) parser->icy_length_next = true;
    }

    *input_consumed = in;
    *audio_len = out;
    return true;
}
