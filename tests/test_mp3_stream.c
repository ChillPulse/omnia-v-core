#define MINIMP3_IMPLEMENTATION
#define MINIMP3_STATIC_SCRATCH
#include "../src/esp32/third_party/minimp3.h"
#include "omnia_mp3_stream.h"
#include "omnia_byte_ring.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned decode_chunks(unsigned bitrate_index, unsigned rate_index, size_t chunk)
{
    uint8_t stream[60000], ring_data[11003], window[RADIO_DECODE_WINDOW_BYTES];
    mp3dec_t decoder;
    mp3dec_init(&decoder);
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    /* MPEG1 Layer III silent, reservoir-free frames. No binary fixtures. */
    uint8_t header[4] = {0xff, 0xfb, (uint8_t)(bitrate_index << 4U | rate_index << 2U), 0};
    const unsigned frame_bytes = (unsigned)hdr_frame_bytes(header, 0);
    const unsigned total_frames = 40;
    const size_t leading = 8100; /* first complete header straddles the full window */
    memset(stream, 0, sizeof(stream));
    for (unsigned i = 0; i < total_frames; ++i)
        memcpy(stream + leading + i * frame_bytes, header, 4);
    const size_t length = leading + total_frames * frame_bytes;
    assert(length < sizeof(stream));
    omnia_byte_ring_t ring;
    omnia_byte_ring_init(&ring, ring_data, sizeof(ring_data));
    size_t position = 0;
    unsigned decoded = 0;
    for (unsigned iteration = 0; iteration < 200000; ++iteration) {
        if (position < length) {
            size_t n = length - position;
            if (n > chunk) n = chunk;
            position += omnia_byte_ring_write(&ring, stream + position, n);
        }
        size_t available = omnia_byte_ring_peek(&ring, window, sizeof(window));
        bool eof = position == length;
        if (!available && eof) break;
        if (!eof && available < RADIO_MP3_DECODE_MIN_BYTES) continue;
        mp3dec_frame_info_t info = {0};
        int samples = mp3dec_decode_frame(&decoder, window, (int)available, pcm, &info);
        if (info.frame_bytes > 0 && info.hz > 0) {
            assert(info.layer == 3 && samples == 1152);
            ++decoded;
            assert(omnia_byte_ring_consume(&ring, (size_t)info.frame_bytes) == (size_t)info.frame_bytes);
        } else {
            size_t skip = omnia_mp3_no_sync_discard(available, eof);
            (void)omnia_byte_ring_consume(&ring, skip);
        }
    }
    assert(decoded == total_frames);
    return decoded;
}
/* ID3v2-теги любого размера пропускаются точно по заголовку (аудит §7.1):
 * большой APIC-файл не должен съедать лимит «MP3 lock» или крутиться в
 * no-sync discard на валидном MP3-потоке. */
static void check_id3v2(void)
{
    uint8_t hdr[RADIO_ID3V2_HEADER_BYTES];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'I'; hdr[1] = 'D'; hdr[2] = '3';

    /* Не ID3v2 / мусор / битый syncsafe-размер → 0 (обычный no-sync путь). */
    hdr[3] = 3; hdr[4] = 0; hdr[5] = 0;
    hdr[6] = hdr[7] = hdr[8] = hdr[9] = 0x80;   /* старший бит запрещён */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);
    hdr[6] = 0x7F; hdr[7] = 0x7F; hdr[8] = 0x7F; hdr[9] = 0x7F; /* 28-бит максимум */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);        /* > 4 МиБ */
    hdr[0] = 'X';
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);
    hdr[0] = 'I';
    hdr[3] = 5;                                     /* ID3v2.5 не существует */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);
    hdr[3] = 4;
    hdr[5] = 0x0F;                                  /* зарезервированные биты */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);

    /* Валидный ID3v2.3: payload 0 → ровно заголовок 10 Б. */
    hdr[3] = 3; hdr[5] = 0;
    hdr[6] = hdr[7] = hdr[8] = hdr[9] = 0;
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == RADIO_ID3V2_HEADER_BYTES);

    /* ID3v2.4 c footer (бит 0x10): payload 1000 Б + заголовок + footer. */
    hdr[3] = 4; hdr[5] = 0x10;
    hdr[6] = 0; hdr[7] = 0; hdr[8] = 7; hdr[9] = 104;   /* 7*128+104 = 1000 */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 1000U + 10U + 10U);

    /* Недостаточно байт заголовка → 0 (вызывающий ждёт накопления). */
    assert(omnia_mp3_id3v2_size(hdr, 9) == 0);
    assert(omnia_mp3_id3v2_size(NULL, sizeof(hdr)) == 0);
}

int main(void)
{
    const unsigned indices[] = {9, 11, 12, 13, 14}; /* 128,192,224,256,320 kbps */
    const size_t chunks[] = {1, 3, 127, 511, 2048, 8192};
    for (size_t r = 0; r < 2; ++r)
        for (size_t b = 0; b < sizeof(indices) / sizeof(indices[0]); ++b)
            for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); ++c)
                decode_chunks(indices[b], (unsigned)r, chunks[c]);
    assert(omnia_mp3_no_sync_discard(123, false) == 0);
    assert(omnia_mp3_no_sync_discard(123, true) == 123);
    check_id3v2();
    puts("[OK] MP3 128–320 kbps / 44.1 & 48 kHz: split frames, wrapped FIFO, no lost frames");
    puts("[OK] ID3v2: заголовок/размер/footer валидируются, теги любого размера считаются");
}
