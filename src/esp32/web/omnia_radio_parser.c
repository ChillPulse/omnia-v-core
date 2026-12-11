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
    } else if (cstr_equal_ci(key, "content-type")) {
        copy_header_text(parser->content_type, sizeof(parser->content_type), value);
        if (contains_ci(value, "mpegurl") || contains_ci(value, "scpls") ||
            contains_ci(value, "application/pls+xml") || contains_ci(value, "text/plain")) {
            parser->playlist_mode = true;
            parser->audio_mode = false;
        } else if (contains_ci(value, "audio/") ||
                   contains_ci(value, "application/octet-stream")) {
            parser->playlist_mode = false;
            parser->audio_mode = true;
        }
    }
    return true;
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
