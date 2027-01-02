/* Bounded, host-testable HTTP/ICY/playlist parsing used by the radio worker. */
#ifndef OMNIA_RADIO_PARSER_H
#define OMNIA_RADIO_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_RADIO_URL_CAP            1024U
#define OMNIA_RADIO_STATION_CAP          96U
#define OMNIA_RADIO_TITLE_CAP            160U
#define OMNIA_RADIO_CONTENT_TYPE_CAP      64U
#define OMNIA_RADIO_PLAYLIST_CAP        4096U
#define OMNIA_RADIO_ICY_METADATA_CAP    1024U
#define OMNIA_RADIO_TEXT_PROBE_CAP        16U

typedef struct {
    bool playlist_mode;
    bool audio_mode;
    bool text_plain_pending;
    uint8_t body_probe[OMNIA_RADIO_TEXT_PROBE_CAP];
    size_t body_probe_len;
    char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP];
    char station[OMNIA_RADIO_STATION_CAP];
    uint8_t playlist[OMNIA_RADIO_PLAYLIST_CAP];
    size_t playlist_len;

    uint32_t icy_interval;
    uint32_t icy_audio_left;
    uint32_t icy_meta_left;
    bool icy_length_next;
    /* Этап 2.1: icy-br / icy-bitrate — заявленный станцией битрейт, кбит/с
     * (0 = заголовок не приходил). Подсказка для /api/radio, пока поток не
     * измерен скользящим окном по входным байтам. */
    uint16_t bitrate_kbps;
    char icy_metadata[OMNIA_RADIO_ICY_METADATA_CAP];
    size_t icy_metadata_len;
    char title[OMNIA_RADIO_TITLE_CAP];
    bool title_updated;
} omnia_radio_parser_t;

/* NUL-terminate a bounded copy. Supports src/dst overlap and cap == 0. */
void omnia_radio_copy_text(char *dst, size_t cap, const char *src);

/* Accept only an absolute HTTP(S) URL with a nonempty authority/host. */
bool omnia_radio_url_is_http(const uint8_t *url, size_t len);

/* True when response Content-Type or URL indicates a progressive ISO BMFF
 * audio container (.m4a / .m4b / .mp4 / .m4s, audio/mp4, audio/x-m4a,
 * application/mp4, video/mp4). */
bool omnia_radio_mp4_is_m4a(const char *content_type, const char *url);

/* True when the first bytes of a stream start with a top-level ISO BMFF box
 * (ftyp / moov / wide / free / skip) — catches .m4a/.mp4 streams served by
 * NAS/DLNA servers with application/octet-stream or mislabelled MIME types. */
bool omnia_radio_mp4_sniff_box(const uint8_t *buf, size_t len);

/* Контейнер/кодек потока по трём подсказкам: стартовый sniff (ftyp для
 * MP4/M4A, fLaC, OggS, RIFF/WAVE, ID3, ADTS-синхронизация) главнее
 * Content-Type, тот — главнее расширения URL. Нужен локальным HTTP-серверам
 * телефонов (Symfonium/BubbleUPnP): их URL вида /content/12345 расширения
 * не имеют. head/len могут быть пустыми (NULL/0), content_type и url —
 * NULL или пустыми. ALAC выделяется отдельно: кодек не поддерживается. */
typedef enum {
    OMNIA_AUDIO_FMT_UNKNOWN = 0,
    OMNIA_AUDIO_FMT_MP3,
    OMNIA_AUDIO_FMT_AAC,
    OMNIA_AUDIO_FMT_MP4,     /* ISO BMFF: M4A/MP4 (AAC, FLAC внутри — потоковый демуксер) */
    OMNIA_AUDIO_FMT_FLAC,
    OMNIA_AUDIO_FMT_OGG,     /* Ogg-контейнер (Vorbis/Opus/FLAC внутри различает движок) */
    OMNIA_AUDIO_FMT_WAV,
    OMNIA_AUDIO_FMT_ALAC     /* Apple Lossless в ftyp — не поддерживается */
} omnia_audio_format_t;

omnia_audio_format_t omnia_radio_sniff_format(const char *content_type,
                                              const char *url,
                                              const uint8_t *head, size_t len);
/* Стабильное имя формата для логов ("MP3", "AAC", "MP4/M4A", "FLAC", "OGG",
 * "WAV", "ALAC", "UNKNOWN"). */
const char *omnia_radio_format_name(omnia_audio_format_t fmt);

/* Initialize one request/redirect hop; all parser state is reset. */
void omnia_radio_parser_init(omnia_radio_parser_t *parser, bool playlist_mode);

/* Parse one HTTP response header. Unknown headers are accepted and ignored.
 * text/plain remains pending until the first body bytes identify a playlist or
 * audio; malformed/overflowing icy-metaint values are rejected. */
bool omnia_radio_parser_header(omnia_radio_parser_t *parser,
                               const char *key, const char *value);

/* Inspect text/plain body bytes incrementally. `consumed` is the number of
 * bytes copied into body_probe from this input; if classification is still
 * pending, all input bytes are consumed. Once decided, callers replay
 * body_probe and then process input[consumed..]. */
bool omnia_radio_parser_probe_text_plain(omnia_radio_parser_t *parser,
                                         const uint8_t *input, size_t input_len,
                                         size_t *consumed);

/* An incomplete/empty text/plain prefix is not a playlist: finalise it as
 * audio. Its buffered prefix remains available for the caller to replay. */
void omnia_radio_parser_finish_body(omnia_radio_parser_t *parser);

/* Resolve an HTTP(S) Location against an absolute HTTP(S) base URL. Supports
 * absolute, protocol-relative, root-relative, query-only, and path-relative
 * references. */
bool omnia_radio_url_resolve(const char *base_url, const char *location,
                             char *out, size_t out_cap);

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

/* ---- HLS (.m3u8) playlists: bounded, host-testable parsing ---- */

#define OMNIA_HLS_MAX_SEGMENTS          24U

typedef struct {
    char     uri[OMNIA_RADIO_URL_CAP];  /* URI as written (may be relative) */
    uint32_t duration_ms;               /* from #EXTINF:<seconds>, 0 = none */
    bool     discontinuity;             /* #EXT-X-DISCONTINUITY before it */
} omnia_hls_segment_t;

typedef struct {
    uint32_t target_duration_s;         /* #EXT-X-TARGETDURATION (0 = none) */
    uint32_t media_sequence;            /* #EXT-X-MEDIA-SEQUENCE (0 default) */
    bool     has_media_sequence;
    bool     end_list;                  /* #EXT-X-ENDLIST seen */
    bool     has_map;
    char     map_uri[OMNIA_RADIO_URL_CAP]; /* #EXT-X-MAP:URI="..." raw URI */
    size_t   segment_count;
    omnia_hls_segment_t segments[OMNIA_HLS_MAX_SEGMENTS];
} omnia_hls_media_t;

typedef struct {
    uint32_t bandwidth;                 /* BANDWIDTH attribute (0 = none) */
    bool     flac;                      /* CODECS mentions flac */
    char     uri[OMNIA_RADIO_URL_CAP];  /* URI as written (may be relative) */
} omnia_hls_variant_t;

/* True when the body carries HLS tags (#EXT-X-). */
bool omnia_hls_is_manifest(const uint8_t *body, size_t len);

/* Parse a master playlist (#EXT-X-STREAM-INF): keep the best variant —
 * FLAC beats non-FLAC, then the highest BANDWIDTH. URI is copied verbatim
 * (the caller resolves it against the master URL). */
bool omnia_hls_parse_master(const uint8_t *body, size_t len,
                            omnia_hls_variant_t *out);

/* Parse a media playlist: TARGETDURATION, MEDIA-SEQUENCE, EXT-X-MAP,
 * DISCONTINUITY flags and up to OMNIA_HLS_MAX_SEGMENTS #EXTINF entries.
 * Segments keep their raw (possibly relative) URIs. */
bool omnia_hls_parse_media(const uint8_t *body, size_t len,
                           omnia_hls_media_t *out);

/* Признак естественного EOF конечного HTTP-трека (2xx + чистый FIN + данные). */
bool omnia_radio_is_natural_http_eof(bool finite_track, int http_status,
                                      int body_result, bool received_audio);

/* Нужен ли Auto-Heal при завершении HTTP-чтения: для конечного трека или
 * естественного EOF конечного файла автопереподключение и ошибка запрещены. */
bool omnia_radio_should_autoheal_on_eof(bool finite_track, bool http_ok,
                                         int body_result, bool received_audio);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_PARSER_H */
