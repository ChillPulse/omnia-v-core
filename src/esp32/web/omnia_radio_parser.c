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

bool omnia_radio_mp4_is_m4a(const char *content_type, const char *url)
{
    if (content_type && content_type[0] != '\0') {
        if (contains_ci(content_type, "mp4") || contains_ci(content_type, "m4a") ||
            contains_ci(content_type, "m4b")) {
            return true;
        }
    }
    if (url && url[0] != '\0') {
        size_t len = 0U;
        while (url[len] != '\0' && url[len] != '?' && url[len] != '#') ++len;
        if ((len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".m4a", 4U)) ||
            (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".m4b", 4U)) ||
            (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".mp4", 4U)) ||
            (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".m4p", 4U)) ||
            (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".m4r", 4U)) ||
            (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".m4s", 4U))) {
            return true;
        }
    }
    return false;
}

bool omnia_radio_mp4_sniff_box(const uint8_t *buf, size_t len)
{
    if (!buf || len < 8U) return false;
    const uint32_t sz = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
                        ((uint32_t)buf[2] << 8)  |  (uint32_t)buf[3];
    if (sz != 0U && sz != 1U && (sz < 8U || sz > 0x10000000U)) return false;
    return memcmp(buf + 4U, "ftyp", 4U) == 0 ||
           memcmp(buf + 4U, "moov", 4U) == 0 ||
           memcmp(buf + 4U, "wide", 4U) == 0 ||
           memcmp(buf + 4U, "free", 4U) == 0 ||
           memcmp(buf + 4U, "skip", 4U) == 0;
}

/* ALAC-бренд внутри ftyp (major brand на смещении 8 и compatible brands
 * далее по коробке): Apple Lossless декодером не поддерживается. */
static bool ftyp_has_alac_brand(const uint8_t *buf, size_t len)
{
    if (!buf || len < 12U) return false;
    const size_t box_end = (len < 64U) ? len : 64U;
    for (size_t off = 8U; off + 4U <= box_end; off += 4U) {
        if (memcmp(buf + off, "alac", 4U) == 0) return true;
    }
    return false;
}

static omnia_audio_format_t format_from_content_type(const char *content_type)
{
    if (!content_type || content_type[0] == '\0') return OMNIA_AUDIO_FMT_UNKNOWN;
    if (contains_ci(content_type, "mpegurl")) return OMNIA_AUDIO_FMT_UNKNOWN;  /* HLS-манифест, не аудио */
    if (contains_ci(content_type, "alac")) return OMNIA_AUDIO_FMT_ALAC;
    if (contains_ci(content_type, "flac")) return OMNIA_AUDIO_FMT_FLAC;
    if (contains_ci(content_type, "ogg") || contains_ci(content_type, "opus") ||
        contains_ci(content_type, "vorbis")) return OMNIA_AUDIO_FMT_OGG;
    if (contains_ci(content_type, "wav") || contains_ci(content_type, "wave")) {
        return OMNIA_AUDIO_FMT_WAV;
    }
    if (omnia_radio_mp4_is_m4a(content_type, NULL)) return OMNIA_AUDIO_FMT_MP4;
    if (contains_ci(content_type, "aac")) return OMNIA_AUDIO_FMT_AAC;
    if (contains_ci(content_type, "mpeg") || contains_ci(content_type, "mp3")) {
        return OMNIA_AUDIO_FMT_MP3;
    }
    return OMNIA_AUDIO_FMT_UNKNOWN;
}

static omnia_audio_format_t format_from_url(const char *url)
{
    if (!url || url[0] == '\0') return OMNIA_AUDIO_FMT_UNKNOWN;
    size_t len = 0U;
    while (url[len] != '\0' && url[len] != '?' && url[len] != '#') ++len;
    if (omnia_radio_mp4_is_m4a(NULL, url)) return OMNIA_AUDIO_FMT_MP4;
    if (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".mp3", 4U)) {
        return OMNIA_AUDIO_FMT_MP3;
    }
    if (len >= 5U && span_equal_ci((const uint8_t *)(url + len - 5U), 5U, ".flac", 5U)) {
        return OMNIA_AUDIO_FMT_FLAC;
    }
    if (len >= 4U && (span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".ogg", 4U) ||
                      span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".oga", 4U))) {
        return OMNIA_AUDIO_FMT_OGG;
    }
    if (len >= 5U && span_equal_ci((const uint8_t *)(url + len - 5U), 5U, ".opus", 5U)) {
        return OMNIA_AUDIO_FMT_OGG;
    }
    if (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".wav", 4U)) {
        return OMNIA_AUDIO_FMT_WAV;
    }
    if (len >= 4U && span_equal_ci((const uint8_t *)(url + len - 4U), 4U, ".aac", 4U)) {
        return OMNIA_AUDIO_FMT_AAC;
    }
    if (len >= 5U && span_equal_ci((const uint8_t *)(url + len - 5U), 5U, ".adts", 5U)) {
        return OMNIA_AUDIO_FMT_AAC;
    }
    return OMNIA_AUDIO_FMT_UNKNOWN;
}

omnia_audio_format_t omnia_radio_sniff_format(const char *content_type,
                                              const char *url,
                                              const uint8_t *head, size_t len)
{
    /* 1. Стартовый sniff: сигнатуры байтов главнее MIME и расширения. */
    if (head && len >= 4U) {
        if (omnia_radio_mp4_sniff_box(head, len)) {
            return ftyp_has_alac_brand(head, len) ? OMNIA_AUDIO_FMT_ALAC
                                                  : OMNIA_AUDIO_FMT_MP4;
        }
        if (memcmp(head, "fLaC", 4U) == 0) return OMNIA_AUDIO_FMT_FLAC;
        if (memcmp(head, "OggS", 4U) == 0) {
            /* Внутри первых страниц Ogg может лежать FLAC: маркер Ogg-FLAC
             * в BOS-пакете — 0x7F "FLAC", нативный кадр — "fLaC". */
            const size_t lim = (len < 512U) ? len : 512U;
            for (size_t i = 4U; i + 4U <= lim; ++i) {
                if (memcmp(head + i, "fLaC", 4U) == 0 ||
                    memcmp(head + i, "FLAC", 4U) == 0) {
                    return OMNIA_AUDIO_FMT_FLAC;
                }
            }
            return OMNIA_AUDIO_FMT_OGG;
        }
        if (len >= 12U && memcmp(head, "RIFF", 4U) == 0 &&
            memcmp(head + 8U, "WAVE", 4U) == 0) {
            return OMNIA_AUDIO_FMT_WAV;
        }
        if (len >= 3U && memcmp(head, "ID3", 3U) == 0) return OMNIA_AUDIO_FMT_MP3;
    }
    if (head && len >= 2U && head[0] == 0xFFU) {
        /* ADTS: sync 11111111 1111xxxx, слой (биты 2..1) == 00 — AAC.
         * Прочий MPEG-sync (слой 01/10/11) — MP3-семейство (как в детекции
         * радио-движка без aac-MIME). */
        if ((head[1] & 0xF0U) == 0xF0U && (head[1] & 0x06U) == 0U) {
            return OMNIA_AUDIO_FMT_AAC;
        }
        if ((head[1] & 0xE0U) == 0xE0U) return OMNIA_AUDIO_FMT_MP3;
    }

    /* 2. Content-Type (локальные серверы телефонов часто честнее URL). */
    const omnia_audio_format_t by_type = format_from_content_type(content_type);
    if (by_type != OMNIA_AUDIO_FMT_UNKNOWN) return by_type;

    /* 3. Расширение URL (работает и для /content/12345 с честным MIME). */
    return format_from_url(url);
}

const char *omnia_radio_format_name(omnia_audio_format_t fmt)
{
    switch (fmt) {
    case OMNIA_AUDIO_FMT_MP3:  return "MP3";
    case OMNIA_AUDIO_FMT_AAC:  return "AAC";
    case OMNIA_AUDIO_FMT_MP4:  return "MP4/M4A";
    case OMNIA_AUDIO_FMT_FLAC: return "FLAC";
    case OMNIA_AUDIO_FMT_OGG:  return "OGG";
    case OMNIA_AUDIO_FMT_WAV:  return "WAV";
    case OMNIA_AUDIO_FMT_ALAC: return "ALAC";
    default:                   return "UNKNOWN";
    }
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
                   contains_ci(value, "application/octet-stream") ||
                   contains_ci(value, "application/mp4") ||
                   contains_ci(value, "video/mp4")) {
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

/* ---- HLS (.m3u8) playlists ---- */

bool omnia_hls_is_manifest(const uint8_t *body, size_t len)
{
    if (!body || len < 7U) return false; /* shortest interesting: "#EXT-X-" */
    for (size_t i = 0U; i + 7U <= len; ++i) {
        if (span_equal_ci(body + i, len - i, "#EXT-X-", 7U)) return true;
    }
    return false;
}

/* Next trimmed non-empty line; embedded NUL rejects the whole body. */
static bool hls_next_line(const uint8_t *body, size_t body_len, size_t *pos,
                          const uint8_t **line, size_t *line_len)
{
    if (!body || !pos || !line || !line_len) return false;
    size_t p = *pos;
    while (p < body_len) {
        const size_t start = p;
        while (p < body_len && body[p] != (uint8_t)'\r' &&
               body[p] != (uint8_t)'\n') {
            if (body[p] == 0U) return false;
            ++p;
        }
        size_t end = p;
        while (p < body_len && (body[p] == (uint8_t)'\r' ||
                                body[p] == (uint8_t)'\n')) {
            ++p;
        }
        size_t s = start, e = end;
        while (s < e && ascii_space(body[s])) ++s;
        while (e > s && ascii_space(body[e - 1U])) --e;
        *pos = p;
        if (e > s) {
            *line = body + s;
            *line_len = e - s;
            return true;
        }
    }
    return false;
}

/* Find `key=` (attribute name boundary: preceding char must not be a letter,
 * digit or '-'). Returns pointer/length of the raw value (quoted values keep
 * the quotes out: quoted=true means value spans value_start..value_end). */
static bool hls_attr(const uint8_t *line, size_t line_len, const char *key,
                     const uint8_t **value, size_t *value_len, bool *quoted)
{
    if (!line || !key || !value || !value_len) return false;
    const size_t key_len = strlen(key);
    if (line_len < key_len + 1U) return false;
    for (size_t i = 0U; i + key_len < line_len; ++i) {
        if (i > 0U) {
            const uint8_t prev = line[i - 1U];
            if ((prev >= (uint8_t)'a' && prev <= (uint8_t)'z') ||
                (prev >= (uint8_t)'A' && prev <= (uint8_t)'Z') ||
                (prev >= (uint8_t)'0' && prev <= (uint8_t)'9') ||
                prev == (uint8_t)'-') {
                continue;
            }
        }
        if (!span_equal_ci(line + i, line_len - i, key, key_len)) continue;
        if (i + key_len >= line_len || line[i + key_len] != (uint8_t)'=') continue;
        size_t v = i + key_len + 1U;
        if (v >= line_len) return false;
        if (quoted) *quoted = false;
        if (line[v] == (uint8_t)'"') {
            ++v;
            size_t end = v;
            while (end < line_len && line[end] != (uint8_t)'"') ++end;
            if (end >= line_len) return false;
            if (quoted) *quoted = true;
            *value = line + v;
            *value_len = end - v;
            return true;
        }
        size_t end = v;
        while (end < line_len && line[end] != (uint8_t)',') ++end;
        *value = line + v;
        *value_len = end - v;
        return true;
    }
    return false;
}

/* Parse an unsigned integer prefix ("123", "123.5" -> 123). */
static bool hls_u32_prefix(const uint8_t *text, size_t len, uint32_t *out)
{
    if (!text || !out || len == 0U) return false;
    size_t i = 0U;
    while (i < len && ascii_space(text[i])) ++i;
    if (i >= len || text[i] < (uint8_t)'0' || text[i] > (uint8_t)'9') return false;
    uint32_t value = 0U;
    while (i < len && text[i] >= (uint8_t)'0' && text[i] <= (uint8_t)'9') {
        const uint32_t digit = (uint32_t)(text[i] - (uint8_t)'0');
        if (value > (UINT32_MAX - digit) / 10U) return false;
        value = value * 10U + digit;
        ++i;
    }
    *out = value;
    return true;
}

/* "#EXTINF:6.006,Title" -> 6006 ms (integer part first, fractional ×1000). */
static bool hls_duration_ms(const uint8_t *text, size_t len, uint32_t *out)
{
    uint32_t seconds = 0U;
    if (!hls_u32_prefix(text, len, &seconds)) return false;
    size_t i = 0U;
    while (i < len && ascii_space(text[i])) ++i;
    while (i < len && text[i] >= (uint8_t)'0' && text[i] <= (uint8_t)'9') ++i;
    uint32_t millis = 0U;
    if (i < len && text[i] == (uint8_t)'.') {
        ++i;
        uint32_t scale = 100U;
        unsigned digits = 0U;
        while (i < len && text[i] >= (uint8_t)'0' && text[i] <= (uint8_t)'9' &&
               digits < 3U) {
            if (scale > 0U) {
                millis += (uint32_t)(text[i] - (uint8_t)'0') * scale;
                scale /= 10U;
            }
            ++i;
            ++digits;
        }
    }
    if (seconds > (UINT32_MAX - millis) / 1000U) return false;
    *out = seconds * 1000U + millis;
    return true;
}

static bool hls_copy_uri(const uint8_t *value, size_t value_len,
                         char *out, size_t out_cap)
{
    if (!value || !out || out_cap == 0U || value_len == 0U ||
        value_len >= out_cap) {
        return false;
    }
    memmove(out, value, value_len);
    out[value_len] = '\0';
    for (size_t i = 0U; i < value_len; ++i) {
        if ((uint8_t)out[i] <= 0x20U || (uint8_t)out[i] == 0x7fU) return false;
    }
    return true;
}

bool omnia_hls_parse_master(const uint8_t *body, size_t len,
                            omnia_hls_variant_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!body || len == 0U || !out) return false;

    size_t pos = 0U;
    const uint8_t *line = NULL;
    size_t line_len = 0U;
    bool awaiting_uri = false;
    bool best_found = false;
    omnia_hls_variant_t best;
    memset(&best, 0, sizeof(best));
    uint32_t pending_bw = 0U;
    bool pending_flac = false;

    while (hls_next_line(body, len, &pos, &line, &line_len)) {
        if (line[0] == (uint8_t)'#') {
            if (line_len >= 19U &&
                span_equal_ci(line, line_len, "#EXT-X-STREAM-INF", 17U)) {
                pending_bw = 0U;
                pending_flac = false;
                const uint8_t *value = NULL;
                size_t value_len = 0U;
                if (hls_attr(line, line_len, "BANDWIDTH",
                             &value, &value_len, NULL)) {
                    (void)hls_u32_prefix(value, value_len, &pending_bw);
                }
                if (hls_attr(line, line_len, "CODECS",
                             &value, &value_len, NULL)) {
                    /* CODECS value is a slice, not a C string — scan it
                     * span-wise for the flac codec id. */
                    for (size_t i = 0U; i + 4U <= value_len; ++i) {
                        if (span_equal_ci(value + i, value_len - i, "flac", 4U)) {
                            pending_flac = true;
                            break;
                        }
                    }
                }
                awaiting_uri = true;
            }
            continue;
        }
        if (awaiting_uri) {
            awaiting_uri = false;
            omnia_hls_variant_t candidate;
            memset(&candidate, 0, sizeof(candidate));
            candidate.bandwidth = pending_bw;
            candidate.flac = pending_flac;
            if (!hls_copy_uri(line, line_len, candidate.uri,
                              sizeof(candidate.uri))) {
                continue; /* unusable URI — keep looking */
            }
            if (!best_found || (candidate.flac && !best.flac) ||
                (candidate.flac == best.flac &&
                 candidate.bandwidth > best.bandwidth)) {
                best = candidate;
                best_found = true;
            }
        }
    }
    if (!best_found) return false;
    *out = best;
    return true;
}

bool omnia_hls_parse_media(const uint8_t *body, size_t len,
                           omnia_hls_media_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!body || len == 0U || !out) return false;

    size_t pos = 0U;
    const uint8_t *line = NULL;
    size_t line_len = 0U;
    uint32_t pending_duration_ms = 0U;
    bool pending_discontinuity = false;

    while (hls_next_line(body, len, &pos, &line, &line_len)) {
        if (line[0] == (uint8_t)'#') {
            if (line_len >= 22U &&
                span_equal_ci(line, line_len, "#EXT-X-TARGETDURATION:", 22U)) {
                uint32_t value = 0U;
                if (hls_u32_prefix(line + 22U, line_len - 22U, &value)) {
                    out->target_duration_s = value;
                }
            } else if (line_len >= 22U &&
                       span_equal_ci(line, line_len,
                                     "#EXT-X-MEDIA-SEQUENCE:", 22U)) {
                uint32_t value = 0U;
                if (hls_u32_prefix(line + 22U, line_len - 22U, &value)) {
                    out->media_sequence = value;
                    out->has_media_sequence = true;
                }
            } else if (line_len >= 15U &&
                       span_equal_ci(line, line_len, "#EXT-X-MAP:", 11U)) {
                const uint8_t *value = NULL;
                size_t value_len = 0U;
                if (hls_attr(line, line_len, "URI", &value, &value_len, NULL) &&
                    hls_copy_uri(value, value_len, out->map_uri,
                                 sizeof(out->map_uri))) {
                    out->has_map = true;
                }
            } else if (span_equal_ci(line, line_len, "#EXT-X-ENDLIST", 14U)) {
                out->end_list = true;
            } else if (span_equal_ci(line, line_len,
                                     "#EXT-X-DISCONTINUITY", 20U)) {
                pending_discontinuity = true;
            } else if (line_len >= 8U &&
                       span_equal_ci(line, line_len, "#EXTINF:", 8U)) {
                const uint8_t *comma = line + 8U;
                size_t rest = line_len - 8U;
                size_t i = 0U;
                while (i < rest && comma[i] != (uint8_t)',') ++i;
                uint32_t ms = 0U;
                if (hls_duration_ms(comma, i, &ms)) pending_duration_ms = ms;
            }
            continue;
        }
        /* Media segment URI (after #EXTINF, or bare in tolerant playlists). */
        if (out->segment_count >= OMNIA_HLS_MAX_SEGMENTS) continue;
        omnia_hls_segment_t *seg = &out->segments[out->segment_count];
        memset(seg, 0, sizeof(*seg));
        if (!hls_copy_uri(line, line_len, seg->uri, sizeof(seg->uri))) {
            continue;
        }
        seg->duration_ms = pending_duration_ms;
        seg->discontinuity = pending_discontinuity;
        pending_duration_ms = 0U;
        pending_discontinuity = false;
        ++out->segment_count;
    }
    return out->segment_count > 0U || out->has_map || out->end_list;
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
