/* Bounded, host-testable HTTP/ICY/playlist parsing used by the radio worker. */
#ifndef OMNIA_RADIO_PARSER_H
#define OMNIA_RADIO_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_RADIO_URL_CAP             384U
#define OMNIA_RADIO_STATION_CAP          96U
#define OMNIA_RADIO_TITLE_CAP            160U
#define OMNIA_RADIO_CONTENT_TYPE_CAP      64U
#define OMNIA_RADIO_PLAYLIST_CAP        4096U
#define OMNIA_RADIO_ICY_METADATA_CAP    1024U

typedef struct {
    bool playlist_mode;
    bool audio_mode;
    char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP];
    char station[OMNIA_RADIO_STATION_CAP];
    uint8_t playlist[OMNIA_RADIO_PLAYLIST_CAP];
    size_t playlist_len;

    uint32_t icy_interval;
    uint32_t icy_audio_left;
    uint32_t icy_meta_left;
    bool icy_length_next;
    char icy_metadata[OMNIA_RADIO_ICY_METADATA_CAP];
    size_t icy_metadata_len;
    char title[OMNIA_RADIO_TITLE_CAP];
    bool title_updated;
} omnia_radio_parser_t;

/* NUL-terminate a bounded copy. Supports src/dst overlap and cap == 0. */
void omnia_radio_copy_text(char *dst, size_t cap, const char *src);

/* Accept only an absolute HTTP(S) URL with a nonempty authority/host. */
bool omnia_radio_url_is_http(const uint8_t *url, size_t len);

/* Initialize one request/redirect hop; all parser state is reset. */
void omnia_radio_parser_init(omnia_radio_parser_t *parser, bool playlist_mode);

/* Parse one HTTP response header. Unknown headers are accepted and ignored.
 * Returns false for invalid pointers or a malformed/overflowing icy-metaint. */
bool omnia_radio_parser_header(omnia_radio_parser_t *parser,
                               const char *key, const char *value);

/* Append playlist bytes while reserving one byte for the terminating NUL.
 * On overflow, the input is rejected atomically and the previous body is kept. */
bool omnia_radio_playlist_append(uint8_t *dst, size_t cap, size_t *used,
                                 const uint8_t *src, size_t len);

/* Extract the first absolute HTTP(S) URL from a bounded M3U/PLS body. */
bool omnia_radio_playlist_extract_url(const uint8_t *body, size_t body_len,
                                      char *out, size_t out_cap);

/* Strip ICY length/metadata blocks. Emits at most audio_cap audio bytes and
 * reports how many input bytes were consumed (the caller may feed the rest).
 * title_updated is set when a nonempty StreamTitle was parsed. */
bool omnia_radio_icy_feed(omnia_radio_parser_t *parser,
                          const uint8_t *input, size_t input_len,
                          size_t *input_consumed,
                          uint8_t *audio_out, size_t audio_cap,
                          size_t *audio_len);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_PARSER_H */
