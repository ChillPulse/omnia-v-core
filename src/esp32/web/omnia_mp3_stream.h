/* Streaming policy around minimp3: failed sync is NOT permission to drop input. */
#ifndef OMNIA_MP3_STREAM_H
#define OMNIA_MP3_STREAM_H
#include <stdbool.h>
#include <stddef.h>

#define RADIO_DECODE_WINDOW_BYTES      (8U * 1024U)
#define RADIO_MP3_SYNC_RETAIN_BYTES    (4U * 1024U)
/* Two maximum 320 kbps / 44.1 kHz frames plus headers. Avoid probing partial
 * frames: minimp3 clears its bit reservoir when the next header is missing. */
#define RADIO_MP3_DECODE_MIN_BYTES     2304U

static inline size_t omnia_mp3_no_sync_discard(size_t available, bool eof)
{
    if (eof) return available;
    return available >= RADIO_DECODE_WINDOW_BYTES
        ? available - RADIO_MP3_SYNC_RETAIN_BYTES : 0U;
}
#endif
