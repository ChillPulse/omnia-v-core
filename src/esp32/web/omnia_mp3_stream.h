/* Streaming policy around minimp3: failed sync is NOT permission to drop input. */
#ifndef OMNIA_MP3_STREAM_H
#define OMNIA_MP3_STREAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RADIO_DECODE_WINDOW_BYTES      (8U * 1024U)
#define RADIO_MP3_SYNC_RETAIN_BYTES    (4U * 1024U)
/* Two maximum 320 kbps / 44.1 kHz frames plus headers. Avoid probing partial
 * frames: minimp3 clears its bit reservoir when the next header is missing. */
#define RADIO_MP3_DECODE_MIN_BYTES     2304U
/* ID3v2: заголовок тега и потолок пропуска. Теги крупнее 4 МиБ (бесчестные
 * размеры) считаются мусором и уходят в обычный no-sync discard. */
#define RADIO_ID3V2_HEADER_BYTES       10U
#define RADIO_ID3V2_MAX_BYTES          (4U * 1024U * 1024U)

/* Полный размер ID3v2.3/v2.4-тега (заголовок 10 Б + payload [+ footer]),
 * либо 0, если байты не являются валидным заголовком ID3v2.
 *
 * Теги пропускаются ЦЕЛИКОМ любого размера — и в начале потока, и между
 * кадрами: длинный APIC-файл не должен съедать лимит «MP3 lock» или
 * оставлять декодер в вечном BUFFERING (аудит §7.1). Вызывать при
 * len >= RADIO_ID3V2_HEADER_BYTES. */
static inline uint32_t omnia_mp3_id3v2_size(const uint8_t *data, size_t len)
{
    if (!data || len < RADIO_ID3V2_HEADER_BYTES) return 0U;
    if (data[0] != 'I' || data[1] != 'D' || data[2] != '3') return 0U;
    if (data[3] < 2U || data[3] > 4U) return 0U;        /* ID3v2.2–ID3v2.4 */
    if (data[3] == 2U) {
        if ((data[5] & 0x3FU) != 0U) return 0U;         /* v2.2: 6 зарезерв. бит */
    } else if (data[3] == 3U) {
        if ((data[5] & 0x1FU) != 0U) return 0U;         /* v2.3: 5 зарезерв. бит */
    } else if ((data[5] & 0x0FU) != 0U) {
        return 0U;                                      /* v2.4: 4 зарезерв. бит */
    }
    uint32_t payload = 0U;
    for (int i = 6; i < 10; ++i) {
        if ((data[i] & 0x80U) != 0U) return 0U;         /* syncsafe: старший бит = 0 */
        payload = (payload << 7) | (uint32_t)data[i];
    }
    if (payload > RADIO_ID3V2_MAX_BYTES) return 0U;
    uint32_t total = payload + RADIO_ID3V2_HEADER_BYTES;
    if (data[3] == 4U && (data[5] & 0x10U) != 0U) {
        total += RADIO_ID3V2_HEADER_BYTES;              /* footer (только v2.4) */
    }
    return total;
}

static inline size_t omnia_mp3_no_sync_discard(size_t available, bool eof)
{
    if (eof) return available;
    return available >= RADIO_DECODE_WINDOW_BYTES
        ? available - RADIO_MP3_SYNC_RETAIN_BYTES : 0U;
}
#endif
