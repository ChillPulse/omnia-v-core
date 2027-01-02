/* Host safety tests for the radio HTTP/ICY/playlist parser. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "omnia_radio_parser.h"

static void test_bounded_status_copy(void)
{
    struct {
        uint32_t before;
        char text[8];
        uint32_t after;
    } guarded = { .before = 0x12345678U, .after = 0x87654321U };
    char long_text[4096];
    memset(long_text, 'S', sizeof(long_text) - 1U);
    long_text[sizeof(long_text) - 1U] = '\0';

    omnia_radio_copy_text(guarded.text, sizeof(guarded.text), long_text);
    assert(strlen(guarded.text) == sizeof(guarded.text) - 1U);
    assert(guarded.text[sizeof(guarded.text) - 1U] == '\0');
    assert(guarded.before == 0x12345678U && guarded.after == 0x87654321U);

    omnia_radio_copy_text(guarded.text, sizeof(guarded.text), "stopped");
    assert(strcmp(guarded.text, "stopped") == 0);
    omnia_radio_copy_text(guarded.text, sizeof(guarded.text), "skipped");
    assert(strcmp(guarded.text, "skipped") == 0);

    char one[1] = {'X'};
    omnia_radio_copy_text(one, sizeof(one), "long status");
    assert(one[0] == '\0');
    char zero_cap_guard[2] = {'L', 'R'};
    omnia_radio_copy_text(&zero_cap_guard[1], 0U, "must not write");
    assert(zero_cap_guard[0] == 'L' && zero_cap_guard[1] == 'R');
    omnia_radio_copy_text(guarded.text, sizeof(guarded.text), NULL);
    assert(guarded.text[0] == '\0');

    char overlap[16] = "abcdef";
    omnia_radio_copy_text(overlap + 1, 5U, overlap);
    assert(memcmp(overlap, "aabcd\0", 6U) == 0);
    omnia_radio_copy_text(overlap, sizeof(overlap), overlap + 1);
    assert(strcmp(overlap, "abcd") == 0);
    puts("[OK] radio status copy: stopped/skipped, long input, exact bounds");
}

static void test_http_headers(void)
{
    static omnia_radio_parser_t parser;
    static char long_value[8192];
    omnia_radio_parser_init(&parser, false);

    assert(omnia_radio_parser_header(&parser, "iCy-MeTaInT", " 16000\t"));
    assert(parser.icy_interval == 16000U && parser.icy_audio_left == 16000U);
    assert(!omnia_radio_parser_header(&parser, "icy-metaint", "4294967296"));
    assert(parser.icy_interval == 16000U); /* invalid input cannot partially update state */
    assert(!omnia_radio_parser_header(&parser, "icy-metaint", "-1"));
    assert(!omnia_radio_parser_header(&parser, "icy-metaint", "12x"));
    assert(!omnia_radio_parser_header(&parser, "icy-metaint", "   "));
    assert(omnia_radio_parser_header(&parser, "ICY-METAINT", "4294967295"));
    assert(parser.icy_interval == UINT32_MAX && parser.icy_audio_left == UINT32_MAX);

    /* Этап 2.1: icy-br / icy-bitrate — заявленный битрейт для бейджа;
     * мусор молча игнорируется (в отличие от icy-metaint, он не ломает
     * разбор потока), состояние при неверном значении не меняется. */
    assert(parser.bitrate_kbps == 0U);   /* init обнуляет новое поле */
    assert(omnia_radio_parser_header(&parser, "icy-br", "320"));
    assert(parser.bitrate_kbps == 320U);
    assert(omnia_radio_parser_header(&parser, "Icy-Bitrate", " 128\t"));
    assert(parser.bitrate_kbps == 128U);
    assert(omnia_radio_parser_header(&parser, "icy-br", "0x40"));
    assert(parser.bitrate_kbps == 128U);  /* не-десятичный мусор не применяется */
    assert(omnia_radio_parser_header(&parser, "icy-br", "999999"));
    assert(parser.bitrate_kbps == 128U);  /* выше потолка uint16 — отбрасывается */
    assert(omnia_radio_parser_header(&parser, "icy-br", "40000"));
    assert(parser.bitrate_kbps == 40000U);
    assert(omnia_radio_parser_header(&parser, "icy-br", "junk"));
    assert(parser.bitrate_kbps == 40000U);

    memset(long_value, 'N', sizeof(long_value) - 1U);
    long_value[sizeof(long_value) - 1U] = '\0';
    assert(omnia_radio_parser_header(&parser, "icy-name", long_value));
    assert(strlen(parser.station) == OMNIA_RADIO_STATION_CAP - 1U);
    assert(parser.station[OMNIA_RADIO_STATION_CAP - 1U] == '\0');

    /* Classification uses the complete header value, while its stored copy is bounded. */
    memset(long_value, 'x', sizeof(long_value) - 1U);
    memcpy(long_value + 2048U, "audio/mpeg", sizeof("audio/mpeg"));
    long_value[sizeof(long_value) - 1U] = '\0';
    assert(omnia_radio_parser_header(&parser, "Content-Type", long_value));
    assert(parser.audio_mode && !parser.playlist_mode);
    assert(strlen(parser.content_type) == OMNIA_RADIO_CONTENT_TYPE_CAP - 1U);
    assert(parser.content_type[OMNIA_RADIO_CONTENT_TYPE_CAP - 1U] == '\0');

    assert(omnia_radio_parser_header(&parser, "content-type", "application/vnd.apple.mpegurl"));
    assert(parser.playlist_mode && !parser.audio_mode);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "audio/mpeg"));
    assert(parser.audio_mode && !parser.playlist_mode);
    assert(omnia_radio_parser_header(&parser, "X-Unknown", long_value));
    assert(!omnia_radio_parser_header(NULL, "icy-name", "station"));
    assert(!omnia_radio_parser_header(&parser, NULL, "station"));
    puts("[OK] HTTP headers: case-insensitive fields, long values, strict metaint");
}

static void test_text_plain_body_classification(void)
{
    static omnia_radio_parser_t parser;
    size_t consumed = 0U;

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain; charset=utf-8"));
    assert(parser.text_plain_pending && !parser.audio_mode && !parser.playlist_mode);
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"#EX", 3U,
                                                &consumed));
    assert(consumed == 3U && parser.text_plain_pending);
    const char m3u_tail[] = "TM3U\nhttp://";
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)m3u_tail,
                                                sizeof(m3u_tail) - 1U, &consumed));
    assert(consumed == 4U && !parser.text_plain_pending);
    assert(parser.playlist_mode && !parser.audio_mode);
    assert(parser.body_probe_len == 7U && memcmp(parser.body_probe, "#EXTM3U", 7U) == 0);

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain"));
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"[playlist]", 10U,
                                                &consumed));
    assert(consumed == 10U && parser.playlist_mode && !parser.audio_mode);

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain"));
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"https:", 6U,
                                                &consumed));
    assert(consumed == 6U && parser.text_plain_pending);
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"//cdn.example/live", 18U,
                                                &consumed));
    assert(consumed == 2U && parser.playlist_mode && !parser.audio_mode);
    assert(parser.body_probe_len == 8U && memcmp(parser.body_probe, "https://", 8U) == 0);

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain"));
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"http", 4U,
                                                &consumed));
    assert(consumed == 4U && parser.text_plain_pending);
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"://station", 10U,
                                                &consumed));
    assert(consumed == 3U && parser.playlist_mode && !parser.audio_mode);
    assert(parser.body_probe_len == 7U && memcmp(parser.body_probe, "http://", 7U) == 0);

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain"));
    const uint8_t mp3_prefix[] = {'I', 'D', '3', 0U, 1U};
    assert(omnia_radio_parser_probe_text_plain(&parser, mp3_prefix, sizeof(mp3_prefix),
                                                &consumed));
    assert(consumed == 1U && !parser.text_plain_pending);
    assert(parser.audio_mode && !parser.playlist_mode);
    assert(parser.body_probe_len == 1U && parser.body_probe[0] == 'I');
    assert(sizeof(mp3_prefix) - consumed == 4U); /* caller can immediately replay the rest */

    omnia_radio_parser_init(&parser, false);
    assert(omnia_radio_parser_header(&parser, "Content-Type", "text/plain"));
    assert(omnia_radio_parser_probe_text_plain(&parser, (const uint8_t *)"ht", 2U, &consumed));
    assert(parser.text_plain_pending && consumed == 2U);
    omnia_radio_parser_finish_body(&parser);
    assert(parser.audio_mode && !parser.playlist_mode && !parser.text_plain_pending);
    assert(parser.body_probe_len == 2U);
    puts("[OK] text/plain: split M3U/PLS/URL prefixes and immediate audio fallback");
}

static void test_url_validation_and_playlists(void)
{
    static omnia_radio_parser_t parser;
    omnia_radio_parser_init(&parser, true);

    const uint8_t m3u[] = "#EXTM3U\r\n#EXTINF:-1,Station\n\nhttps://radio.example/live\n";
    char url[64];
    assert(omnia_radio_playlist_extract_url(m3u, sizeof(m3u) - 1U, url, sizeof(url)));
    assert(strcmp(url, "https://radio.example/live") == 0);

    const uint8_t pls[] = "[playlist]\nNumberOfEntries=1\nFile1=http://radio.example:8000/live?x=1\n";
    assert(omnia_radio_playlist_extract_url(pls, sizeof(pls) - 1U, url, sizeof(url)));
    assert(strcmp(url, "http://radio.example:8000/live?x=1") == 0);

    const uint8_t no_host[] = "#EXTM3U\nhttps:///missing-host\n";
    assert(!omnia_radio_playlist_extract_url(no_host, sizeof(no_host) - 1U, url, sizeof(url)));
    const uint8_t short_scheme[] = "https://\n";
    assert(!omnia_radio_playlist_extract_url(short_scheme, sizeof(short_scheme) - 1U, url, sizeof(url)));
    const uint8_t embedded_nul[] = {'h','t','t','p',':','/','/','x',0,'\n'};
    assert(!omnia_radio_playlist_extract_url(embedded_nul, sizeof(embedded_nul), url, sizeof(url)));

    const uint8_t exact_url[] = {'h','t','t','p',':','/','/','r'};
    char exact[9];
    assert(omnia_radio_playlist_extract_url(exact_url, sizeof(exact_url), exact, sizeof(exact)));
    assert(strcmp(exact, "http://r") == 0);
    assert(!omnia_radio_playlist_extract_url(exact_url, sizeof(exact_url), exact, sizeof(exact) - 1U));
    assert(exact[0] == '\0');
    assert(omnia_radio_url_is_http(exact_url, sizeof(exact_url)));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://", 7U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://has space", 16U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"ftp://radio", 11U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://@/stream", 15U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://:8000/stream", 19U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://radio:", 13U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://radio:abc/", 17U));
    assert(!omnia_radio_url_is_http((const uint8_t *)"http://[::1/stream", 18U));
    assert(omnia_radio_url_is_http((const uint8_t *)"http://user:pass@radio:8000/live", 32U));
    assert(omnia_radio_url_is_http((const uint8_t *)"https://[::1]:8443/live", 23U));

    uint8_t playlist[32];
    uint8_t payload[31];
    memset(payload, 'p', sizeof(payload));
    size_t used = 0U;
    assert(omnia_radio_playlist_append(playlist, sizeof(playlist), &used, payload, sizeof(payload)));
    assert(used == sizeof(playlist) - 1U && playlist[used] == '\0');
    assert(!omnia_radio_playlist_append(playlist, sizeof(playlist), &used,
                                        (const uint8_t *)"x", 1U));
    assert(used == sizeof(playlist) - 1U && playlist[used] == '\0');
    assert(omnia_radio_playlist_append(playlist, sizeof(playlist), &used, NULL, 0U));
    assert(used == sizeof(playlist) - 1U && playlist[used] == '\0');
    puts("[OK] playlists: M3U/PLS, malformed/long URLs, append capacity boundary");
}

static void test_redirect_url_resolution_and_long_urls(void)
{
    char resolved[OMNIA_RADIO_URL_CAP];
    const char *base = "https://radio.example/path/list.m3u?old=1";
    assert(omnia_radio_url_resolve(base, "https://cdn.example/live", resolved,
                                   sizeof(resolved)));
    assert(strcmp(resolved, "https://cdn.example/live") == 0);
    assert(omnia_radio_url_resolve(base, "//cdn.example/live", resolved,
                                   sizeof(resolved)));
    assert(strcmp(resolved, "https://cdn.example/live") == 0);
    assert(omnia_radio_url_resolve(base, "/stream/live", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/stream/live") == 0);
    assert(omnia_radio_url_resolve(base, "/a/./b/../live", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/a/live") == 0);
    assert(omnia_radio_url_resolve(base, "/audio//path", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/audio//path") == 0);
    assert(omnia_radio_url_resolve(base, "https://cdn.example/a/../live", resolved,
                                   sizeof(resolved)));
    assert(strcmp(resolved, "https://cdn.example/live") == 0);
    assert(omnia_radio_url_resolve(base, "live", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/path/live") == 0);
    assert(omnia_radio_url_resolve(base, "../live", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/live") == 0);
    assert(omnia_radio_url_resolve(base, "./live", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/path/live") == 0);
    assert(omnia_radio_url_resolve(base, "?token=2", resolved, sizeof(resolved)));
    assert(strcmp(resolved, "https://radio.example/path/list.m3u?token=2") == 0);
    assert(omnia_radio_url_resolve("http://radio.example", "live", resolved,
                                   sizeof(resolved)));
    assert(strcmp(resolved, "http://radio.example/live") == 0);
    assert(!omnia_radio_url_resolve(base, "ftp://cdn.example/live", resolved,
                                    sizeof(resolved)));
    assert(resolved[0] == '\0');

    assert(OMNIA_RADIO_URL_CAP == 1024U);
    char long_url[OMNIA_RADIO_URL_CAP];
    const char prefix[] = "https://cdn.example/stream?token=";
    const size_t prefix_len = sizeof(prefix) - 1U;
    memcpy(long_url, prefix, prefix_len);
    memset(long_url + prefix_len, 'a', sizeof(long_url) - prefix_len - 1U);
    long_url[sizeof(long_url) - 1U] = '\0';
    const size_t long_len = strlen(long_url);
    assert(long_len == OMNIA_RADIO_URL_CAP - 1U);
    assert(omnia_radio_url_is_http((const uint8_t *)long_url, long_len));
    assert(omnia_radio_url_resolve("https://redirect.example/", long_url,
                                   resolved, sizeof(resolved)));
    assert(strcmp(resolved, long_url) == 0);

    uint8_t long_playlist[OMNIA_RADIO_URL_CAP];
    char extracted[OMNIA_RADIO_URL_CAP];
    char too_small[OMNIA_RADIO_URL_CAP - 1U];
    memcpy(long_playlist, long_url, long_len);
    assert(omnia_radio_playlist_extract_url(long_playlist, long_len,
                                            extracted, sizeof(extracted)));
    assert(strcmp(extracted, long_url) == 0);
    assert(!omnia_radio_playlist_extract_url(long_playlist, long_len,
                                             too_small, sizeof(too_small)));
    assert(too_small[0] == '\0');
    puts("[OK] redirects: absolute/relative Location and 1023-byte CDN URL bounds");
}

static void feed_chunks(omnia_radio_parser_t *parser,
                        const uint8_t *input, size_t input_len,
                        size_t feed_chunk, size_t audio_cap,
                        uint8_t *audio, size_t audio_storage,
                        size_t *audio_used, char *title, size_t title_cap)
{
    size_t offset = 0U;
    *audio_used = 0U;
    if (title && title_cap > 0U) title[0] = '\0';
    while (offset < input_len) {
        size_t request = input_len - offset;
        if (request > feed_chunk) request = feed_chunk;
        uint8_t chunk[32];
        assert(audio_cap <= sizeof(chunk));
        size_t consumed = 0U;
        size_t produced = 0U;
        assert(omnia_radio_icy_feed(parser, input + offset, request, &consumed,
                                    chunk, audio_cap, &produced));
        assert(consumed <= request && produced <= audio_cap);
        assert(consumed != 0U || produced != 0U);
        assert(*audio_used + produced <= audio_storage);
        if (produced > 0U) memcpy(audio + *audio_used, chunk, produced);
        *audio_used += produced;
        offset += consumed;
        if (parser->title_updated && title && title_cap > 0U) {
            omnia_radio_copy_text(title, title_cap, parser->title);
        }
    }
}

static void test_icy_stream_titles_and_bounds(void)
{
    static omnia_radio_parser_t parser;
    static uint8_t oversized_metadata_stream[1U + 1U + 255U * 16U + 1U];
    uint8_t stream[3U + 1U + 16U + 2U];
    uint8_t audio[32];
    char title[OMNIA_RADIO_TITLE_CAP];
    size_t audio_used = 0U;

    const char meta[] = "StreamTitle='X';";
    assert(sizeof(meta) - 1U == 16U);
    memcpy(stream, "abc", 3U);
    stream[3] = 1U; /* one 16-byte ICY metadata block */
    memcpy(stream + 4U, meta, 16U);
    memcpy(stream + 20U, "de", 2U);

    omnia_radio_parser_init(&parser, false);
    parser.icy_interval = 3U;
    parser.icy_audio_left = 3U;
    feed_chunks(&parser, stream, sizeof(stream), 1U, 1U,
                audio, sizeof(audio), &audio_used, title, sizeof(title));
    assert(audio_used == 5U && memcmp(audio, "abcde", 5U) == 0);
    assert(strcmp(title, "X") == 0);
    assert(parser.icy_metadata_len == 16U && parser.icy_metadata[16] == '\0');

    /* Controls inside a title are replaced, not copied into the API status. */
    static uint8_t control_stream[1U + 1U + 32U];
    memset(control_stream, ' ', sizeof(control_stream));
    control_stream[0] = 'a';
    control_stream[1] = 2U;
    memcpy(control_stream + 2U, "StreamTitle='Line\nTwo';", 23U);
    omnia_radio_parser_init(&parser, false);
    parser.icy_interval = 1U;
    parser.icy_audio_left = 1U;
    feed_chunks(&parser, control_stream, sizeof(control_stream), 7U, 4U,
                audio, sizeof(audio), &audio_used, title, sizeof(title));
    assert(strcmp(title, "Line Two") == 0);

    /* Maximum ICY length byte (4080 metadata bytes) is drained while only the
     * fixed 1023-byte title workspace is retained. */
    memset(oversized_metadata_stream, ' ', sizeof(oversized_metadata_stream));
    oversized_metadata_stream[0] = 'a';
    oversized_metadata_stream[1] = 255U;
    memcpy(oversized_metadata_stream + 2U, "StreamTitle='long title';", 25U);
    oversized_metadata_stream[sizeof(oversized_metadata_stream) - 1U] = 'z';
    omnia_radio_parser_init(&parser, false);
    parser.icy_interval = 1U;
    parser.icy_audio_left = 1U;
    feed_chunks(&parser, oversized_metadata_stream, sizeof(oversized_metadata_stream), 53U, 13U,
                audio, sizeof(audio), &audio_used, title, sizeof(title));
    assert(audio_used == 2U && memcmp(audio, "az", 2U) == 0);
    assert(strcmp(title, "long title") == 0);
    assert(parser.icy_metadata_len == OMNIA_RADIO_ICY_METADATA_CAP - 1U);
    assert(parser.icy_metadata[parser.icy_metadata_len] == '\0');

    /* Zero-length metadata block resumes audio; interval zero is a plain stream. */
    const uint8_t zero_meta[] = {'a', 'b', 0U, 'c', 'd'};
    omnia_radio_parser_init(&parser, false);
    parser.icy_interval = 2U;
    parser.icy_audio_left = 2U;
    feed_chunks(&parser, zero_meta, sizeof(zero_meta), 5U, 8U,
                audio, sizeof(audio), &audio_used, title, sizeof(title));
    assert(audio_used == 4U && memcmp(audio, "abcd", 4U) == 0);

    const uint8_t plain[] = "plain-stream";
    omnia_radio_parser_init(&parser, false);
    size_t consumed = 0U;
    size_t produced = 0U;
    uint8_t small[5];
    assert(omnia_radio_icy_feed(&parser, plain, sizeof(plain) - 1U, &consumed,
                                small, sizeof(small), &produced));
    assert(consumed == sizeof(small) && produced == sizeof(small));
    assert(memcmp(small, "plain", sizeof(small)) == 0);

    assert(!omnia_radio_icy_feed(&parser, plain, 1U, &consumed, small, 0U, &produced));
    parser.icy_interval = 1U;
    parser.icy_audio_left = 0U;
    parser.icy_length_next = false;
    assert(!omnia_radio_icy_feed(&parser, plain, 1U, &consumed, small, sizeof(small), &produced));
    puts("[OK] ICY: split blocks, StreamTitle, controls, 4080-byte metadata boundary");
}


static void test_hls_master_playlist(void)
{
    static const uint8_t master[] =
        "#EXTM3U\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=64000,CODECS=\"mp4a.40.2\"\r\n"
        "aac/low.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=512000,CODECS=\"flac,mp4a.40.2\"\r\n"
        "flac/hi.m3u8\r\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=128000,CODECS=\"flac\"\r\n"
        "flac/mid.m3u8\r\n";
    omnia_hls_variant_t best;
    assert(omnia_hls_is_manifest(master, sizeof(master) - 1U));
    assert(omnia_hls_parse_master(master, sizeof(master) - 1U, &best));
    /* FLAC beats AAC regardless of raw bandwidth ranking among flac entries. */
    assert(best.flac && best.bandwidth == 512000U);
    assert(strcmp(best.uri, "flac/hi.m3u8") == 0);

    /* Relative variant URI resolves against the master playlist URL. */
    char resolved[OMNIA_RADIO_URL_CAP];
    assert(omnia_radio_url_resolve("http://host:8000/live/master.m3u8",
                                   best.uri, resolved, sizeof(resolved)));
    assert(strcmp(resolved, "http://host:8000/live/flac/hi.m3u8") == 0);

    /* A non-FLAC variant wins only when nothing FLAC is offered. */
    static const uint8_t aac_only[] =
        "#EXTM3U\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=700000,CODECS=\"mp4a.40.2\"\n"
        "http://cdn.example/hi.aac.m3u8\n";
    assert(omnia_hls_parse_master(aac_only, sizeof(aac_only) - 1U, &best));
    assert(!best.flac && best.bandwidth == 700000U);
    assert(strcmp(best.uri, "http://cdn.example/hi.aac.m3u8") == 0);

    /* No stream inf -> not a master playlist. */
    static const uint8_t not_master[] = "#EXTM3U\n#EXT-X-TARGETDURATION:6\n";
    assert(!omnia_hls_parse_master(not_master, sizeof(not_master) - 1U, &best));
    assert(!omnia_hls_parse_master(NULL, 0U, &best));
    puts("[OK] HLS master: flac priority, bandwidth, relative URI resolve");
}

static void test_hls_media_playlist(void)
{
    static const uint8_t media[] =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:6\n"
        "#EXT-X-MEDIA-SEQUENCE:1042\n"
        "#EXT-X-MAP:URI=\"init/init.mp4\"\n"
        "#EXTINF:6.006,\n"
        "seg/1042.m4s\n"
        "#EXT-X-DISCONTINUITY\n"
        "#EXTINF:5.5,\n"
        "seg/1043.m4s\n"
        "#EXTINF:6.0,\n"
        "http://cdn.example/seg/1044.m4s\n";
    omnia_hls_media_t playlist;
    assert(omnia_hls_parse_media(media, sizeof(media) - 1U, &playlist));
    assert(playlist.target_duration_s == 6U);
    assert(playlist.has_media_sequence && playlist.media_sequence == 1042U);
    assert(!playlist.end_list);
    assert(playlist.has_map);
    assert(strcmp(playlist.map_uri, "init/init.mp4") == 0);
    assert(playlist.segment_count == 3U);
    assert(playlist.segments[0].duration_ms == 6006U);
    assert(!playlist.segments[0].discontinuity);
    assert(strcmp(playlist.segments[0].uri, "seg/1042.m4s") == 0);
    assert(playlist.segments[1].discontinuity);
    assert(playlist.segments[1].duration_ms == 5500U);
    assert(strcmp(playlist.segments[2].uri,
                  "http://cdn.example/seg/1044.m4s") == 0);

    /* Relative map + segment URIs resolve against the media playlist URL. */
    char resolved[OMNIA_RADIO_URL_CAP];
    assert(omnia_radio_url_resolve("http://host:8000/hls/live/media.m3u8",
                                   playlist.map_uri, resolved, sizeof(resolved)));
    assert(strcmp(resolved, "http://host:8000/hls/live/init/init.mp4") == 0);
    assert(omnia_radio_url_resolve("http://host:8000/hls/live/media.m3u8",
                                   playlist.segments[0].uri,
                                   resolved, sizeof(resolved)));
    assert(strcmp(resolved, "http://host:8000/hls/live/seg/1042.m4s") == 0);

    /* ENDLIST marks a finite (VOD) playlist. */
    static const uint8_t vod[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4.0,\ns0.ts\n#EXT-X-ENDLIST\n";
    assert(omnia_hls_parse_media(vod, sizeof(vod) - 1U, &playlist));
    assert(playlist.end_list && playlist.segment_count == 1U);
    assert(playlist.media_sequence == 0U && !playlist.has_media_sequence);

    /* Segment cap: extra entries are dropped, state stays bounded. */
    static uint8_t big[8192];
    size_t n = (size_t)snprintf((char *)big, sizeof(big), "#EXTM3U\n");
    for (unsigned i = 0U; i < 40U; ++i) {
        n += (size_t)snprintf((char *)big + n, sizeof(big) - n,
                              "#EXTINF:2.0,\nseg%u.m4s\n", i);
    }
    assert(n < sizeof(big));
    assert(omnia_hls_parse_media(big, n, &playlist));
    assert(playlist.segment_count == OMNIA_HLS_MAX_SEGMENTS);
    assert(strcmp(playlist.segments[0].uri, "seg0.m4s") == 0);

    /* Not a media playlist / bad input. */
    static const uint8_t empty[] = "#EXTM3U\n";
    assert(!omnia_hls_parse_media(empty, sizeof(empty) - 1U, &playlist));
    assert(!omnia_hls_parse_media(NULL, 0U, &playlist));
    assert(!omnia_hls_is_manifest((const uint8_t *)"#EXTM3U\n", 8U));
    puts("[OK] HLS media: targetduration, sequence, EXT-X-MAP, discontinuity");
}

static void test_progressive_m4a_mp4_content_types(void)
{
    static const char *const mp4_types[] = {
        "audio/mp4",
        "audio/mp4; codecs=\"mp4a.40.2\"",
        "audio/x-m4a",
        "application/mp4",
        "video/mp4",
        "video/mp4; codecs=\"mp4a.40.2\"",
    };
    omnia_radio_parser_t parser;
    for (size_t i = 0U; i < sizeof(mp4_types) / sizeof(mp4_types[0]); ++i) {
        omnia_radio_parser_init(&parser, false);
        assert(omnia_radio_parser_header(&parser, "Content-Type", mp4_types[i]));
        assert(parser.audio_mode);
        assert(!parser.playlist_mode);
        assert(omnia_radio_mp4_is_m4a(parser.content_type, "http://nas/track.bin"));
    }
    /* Расширения .m4a/.mp4/.m4b распознаются даже при application/octet-stream. */
    assert(omnia_radio_mp4_is_m4a("application/octet-stream", "http://nas/song.m4a"));
    assert(omnia_radio_mp4_is_m4a("application/octet-stream", "http://nas/album.mp4?token=1"));
    assert(omnia_radio_mp4_is_m4a("", "http://nas/audio.m4b"));
    assert(!omnia_radio_mp4_is_m4a("audio/mpeg", "http://nas/stream.mp3"));
    assert(!omnia_radio_mp4_is_m4a("video/webm", "http://nas/clip.webm"));
    puts("[OK] Progressive M4A/MP4: audio/mp4, audio/x-m4a, application/mp4, video/mp4, URL suffixes");
}

static void test_sniff_format_extensionless(void)
{
    /* Локальные серверы телефонов: URL без расширения (/content/12345). */
    const char *extless = "http://192.168.1.20:8200/content/12345";

    /* Content-Type решает при бесрасширном URL. */
    assert(omnia_radio_sniff_format("audio/flac", extless, NULL, 0U) == OMNIA_AUDIO_FMT_FLAC);
    assert(omnia_radio_sniff_format("audio/x-m4a", extless, NULL, 0U) == OMNIA_AUDIO_FMT_MP4);
    assert(omnia_radio_sniff_format("audio/ogg", extless, NULL, 0U) == OMNIA_AUDIO_FMT_OGG);
    assert(omnia_radio_sniff_format("audio/wav", extless, NULL, 0U) == OMNIA_AUDIO_FMT_WAV);
    assert(omnia_radio_sniff_format("audio/aac", extless, NULL, 0U) == OMNIA_AUDIO_FMT_AAC);
    assert(omnia_radio_sniff_format("audio/mpeg", extless, NULL, 0U) == OMNIA_AUDIO_FMT_MP3);
    assert(omnia_radio_sniff_format("AUDIO/FLAC; charset=binary", extless, NULL, 0U) == OMNIA_AUDIO_FMT_FLAC);
    /* Честный CT главнее расширения URL. */
    assert(omnia_radio_sniff_format("audio/flac", "http://p/song.mp3", NULL, 0U) == OMNIA_AUDIO_FMT_FLAC);

    /* application/octet-stream + бесширный URL — неизвестность без sniff. */
    assert(omnia_radio_sniff_format("application/octet-stream", extless, NULL, 0U) == OMNIA_AUDIO_FMT_UNKNOWN);
    assert(omnia_radio_sniff_format(NULL, NULL, NULL, 0U) == OMNIA_AUDIO_FMT_UNKNOWN);
    assert(omnia_radio_sniff_format("", "", NULL, 0U) == OMNIA_AUDIO_FMT_UNKNOWN);

    /* Стартовый sniff главнее и CT, и расширения. */
    static const uint8_t flac_head[] = {'f','L','a','C',0,0,0,34};
    assert(omnia_radio_sniff_format("application/octet-stream", extless,
                                    flac_head, sizeof(flac_head)) == OMNIA_AUDIO_FMT_FLAC);
    assert(omnia_radio_sniff_format("audio/mpeg", extless,
                                    flac_head, sizeof(flac_head)) == OMNIA_AUDIO_FMT_FLAC);

    /* ftyp: размер бокса + "ftyp" + major brand isom → MP4/M4A. */
    static const uint8_t ftyp_isom[] = {
        0,0,0,24,'f','t','y','p','i','s','o','m',0,0,0,0,'i','s','o','m','i','s','o','2'
    };
    assert(omnia_radio_mp4_sniff_box(ftyp_isom, sizeof(ftyp_isom)));
    assert(omnia_radio_sniff_format(NULL, extless,
                                    ftyp_isom, sizeof(ftyp_isom)) == OMNIA_AUDIO_FMT_MP4);

    /* ALAC внутри ftyp (major brand alac) — отдельный формат для предупреждения. */
    static const uint8_t ftyp_alac[] = {
        0,0,0,24,'f','t','y','p','a','l','a','c',0,0,0,0,'a','l','a','c','M','4','A',' '
    };
    assert(omnia_radio_sniff_format("audio/mp4", extless,
                                    ftyp_alac, sizeof(ftyp_alac)) == OMNIA_AUDIO_FMT_ALAC);
    /* ALAC как compatible brand (не первый) тоже ловится. */
    static const uint8_t ftyp_compat_alac[] = {
        0,0,0,28,'f','t','y','p','M','4','A',' ',0,0,0,0,'i','s','o','m','a','l','a','c','M','4','A',' '
    };
    assert(omnia_radio_sniff_format(NULL, extless, ftyp_compat_alac,
                                    sizeof(ftyp_compat_alac)) == OMNIA_AUDIO_FMT_ALAC);
    assert(omnia_radio_sniff_format("audio/x-alac", extless, NULL, 0U) == OMNIA_AUDIO_FMT_ALAC);

    /* OggS, включая Ogg-FLAC (fLaC внутри BOS-страницы). */
    static const uint8_t ogg_head[] = {'O','g','g','S',0,2,0,0,0,0,0,0,0,0,0,0};
    assert(omnia_radio_sniff_format(NULL, extless,
                                    ogg_head, sizeof(ogg_head)) == OMNIA_AUDIO_FMT_OGG);
    static const uint8_t ogg_flac[] = {'O','g','g','S',0,2,0,0,0,0,0,0,0x7F,'F','L','A','C'};
    assert(omnia_radio_sniff_format("audio/ogg", extless,
                                    ogg_flac, sizeof(ogg_flac)) == OMNIA_AUDIO_FMT_FLAC);

    /* RIFF/WAVE, ID3, ADTS (FF F1: sync + layer 00), MP3 sync (FF FB). */
    static const uint8_t wav_head[] = {'R','I','F','F',0x24,0,0,0,'W','A','V','E','f','m','t',' '};
    assert(omnia_radio_sniff_format(NULL, extless,
                                    wav_head, sizeof(wav_head)) == OMNIA_AUDIO_FMT_WAV);
    static const uint8_t id3_head[] = {'I','D','3',3,0,0,0,0,0,0};
    assert(omnia_radio_sniff_format("application/octet-stream", extless,
                                    id3_head, sizeof(id3_head)) == OMNIA_AUDIO_FMT_MP3);
    static const uint8_t adts_head[] = {0xFF,0xF1,0x50,0x80,0,0,0};
    assert(omnia_radio_sniff_format(NULL, extless,
                                    adts_head, sizeof(adts_head)) == OMNIA_AUDIO_FMT_AAC);
    static const uint8_t mp3_head[] = {0xFF,0xFB,0x90,0x00};
    assert(omnia_radio_sniff_format("audio/aac", extless,
                                    mp3_head, sizeof(mp3_head)) == OMNIA_AUDIO_FMT_MP3);

    /* Расширение URL — третья подсказка (query не мешает). */
    assert(omnia_radio_sniff_format(NULL, "http://p/a.flac?tok=1", NULL, 0U) == OMNIA_AUDIO_FMT_FLAC);
    assert(omnia_radio_sniff_format(NULL, "http://p/a.m4a", NULL, 0U) == OMNIA_AUDIO_FMT_MP4);
    assert(omnia_radio_sniff_format(NULL, "http://p/a.OPUS", NULL, 0U) == OMNIA_AUDIO_FMT_OGG);
    assert(omnia_radio_sniff_format(NULL, "http://p/a.wav#frag", NULL, 0U) == OMNIA_AUDIO_FMT_WAV);
    assert(omnia_radio_sniff_format(NULL, "http://p/a.aac", NULL, 0U) == OMNIA_AUDIO_FMT_AAC);
    assert(omnia_radio_sniff_format("text/html", "http://p/page", NULL, 0U) == OMNIA_AUDIO_FMT_UNKNOWN);

    /* Короткий/битый head не считается sniff'ом. */
    static const uint8_t short_head[] = {'f','L'};
    assert(omnia_radio_sniff_format("audio/flac", extless,
                                    short_head, sizeof(short_head)) == OMNIA_AUDIO_FMT_FLAC);

    /* Имена для логов стабильны. */
    assert(strcmp(omnia_radio_format_name(OMNIA_AUDIO_FMT_MP3), "MP3") == 0);
    assert(strcmp(omnia_radio_format_name(OMNIA_AUDIO_FMT_MP4), "MP4/M4A") == 0);
    assert(strcmp(omnia_radio_format_name(OMNIA_AUDIO_FMT_ALAC), "ALAC") == 0);
    assert(strcmp(omnia_radio_format_name(OMNIA_AUDIO_FMT_UNKNOWN), "UNKNOWN") == 0);
    puts("[OK] sniff format: Content-Type/URL для /content/12345, ftyp/fLaC/OggS/RIFF/ID3/ADTS, ALAC");
}

static void test_finite_eof_policies(void)
{
    /* Естественный EOF конечного трека: 2xx + чистый FIN + принятое аудио. */
    assert(omnia_radio_is_natural_http_eof(true, 200, 0, true));
    assert(!omnia_radio_is_natural_http_eof(false, 200, 0, true));
    assert(!omnia_radio_is_natural_http_eof(true, 200, -1, true));
    assert(!omnia_radio_is_natural_http_eof(true, 200, 0, false));
    assert(!omnia_radio_is_natural_http_eof(true, 404, 0, true));
    /* Конечный трек никогда не уходит в Auto-Heal; бесконечный поток — да. */
    assert(!omnia_radio_should_autoheal_on_eof(true, true, 0, true));
    assert(!omnia_radio_should_autoheal_on_eof(true, true, -1, true));
    assert(omnia_radio_should_autoheal_on_eof(false, true, 0, true));
    assert(omnia_radio_should_autoheal_on_eof(false, false, -1, true));
    puts("[OK] finite-track EOF gate: natural EOF and no Auto-Heal for files");
}

int main(void)
{
    puts("=== Internet radio parser safety tests ===");
    test_finite_eof_policies();
    test_bounded_status_copy();
    test_http_headers();
    test_text_plain_body_classification();
    test_url_validation_and_playlists();
    test_redirect_url_resolution_and_long_urls();
    test_icy_stream_titles_and_bounds();
    test_hls_master_playlist();
    test_hls_media_playlist();
    test_progressive_m4a_mp4_content_types();
    test_sniff_format_extensionless();
    puts("=== ALL RADIO PARSER TESTS PASSED ===");
    return 0;
}
