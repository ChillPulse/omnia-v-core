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

int main(void)
{
    puts("=== Internet radio parser safety tests ===");
    test_bounded_status_copy();
    test_http_headers();
    test_url_validation_and_playlists();
    test_icy_stream_titles_and_bounds();
    puts("=== ALL RADIO PARSER TESTS PASSED ===");
    return 0;
}
