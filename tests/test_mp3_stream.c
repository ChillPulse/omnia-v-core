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

    /* ID3v2.2 uses the same 10-byte header and syncsafe size, with no footer. */
    hdr[3] = 2; hdr[5] = 0;
    hdr[6] = 0; hdr[7] = 0; hdr[8] = 7; hdr[9] = 104;   /* payload 1000 Б */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 1000U + 10U);
    hdr[5] = 0x10;                                  /* зарезерв. бит, не footer */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 0);

    /* ID3v2.4 c footer (бит 0x10): payload 1000 Б + заголовок + footer. */
    hdr[3] = 4; hdr[5] = 0x10;
    hdr[6] = 0; hdr[7] = 0; hdr[8] = 7; hdr[9] = 104;   /* 7*128+104 = 1000 */
    assert(omnia_mp3_id3v2_size(hdr, sizeof(hdr)) == 1000U + 10U + 10U);

    /* Недостаточно байт заголовка → 0 (вызывающий ждёт накопления). */
    assert(omnia_mp3_id3v2_size(hdr, 9) == 0);
    assert(omnia_mp3_id3v2_size(NULL, sizeof(hdr)) == 0);
}

/* Толерантный MP3 (эталон Youradio findNextSync): битый префикс, ложные
 * синхрослова, чужой слой и мусор между кадрами пропускаются поиском
 * следующего валидного кадра — без остановки эфира. Зеркало веток
 * radio_decoder_task: ветка кадра → пропуск чужого слоя → burn по
 * frame_bytes == available → выравнивание по смещению → ожидание. */
static unsigned tolerant_run(const uint8_t *stream, size_t length, size_t chunk,
                             unsigned *bad_layer_skips)
{
    uint8_t ring_data[11003], window[RADIO_DECODE_WINDOW_BYTES];
    mp3dec_t decoder;
    mp3dec_init(&decoder);
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    omnia_byte_ring_t ring;
    omnia_byte_ring_init(&ring, ring_data, sizeof(ring_data));
    size_t position = 0;
    unsigned decoded = 0;
    if (bad_layer_skips) *bad_layer_skips = 0;
    for (unsigned iteration = 0; iteration < 200000; ++iteration) {
        if (position < length) {
            size_t n = length - position;
            if (n > chunk) n = chunk;
            position += omnia_byte_ring_write(&ring, stream + position, n);
        }
        size_t available = omnia_byte_ring_peek(&ring, window, sizeof(window));
        const bool eof = position == length;
        if (!available && eof) break;
        if (!eof && available < RADIO_MP3_DECODE_MIN_BYTES) continue;
        mp3dec_frame_info_t info = {0};
        const int samples = mp3dec_decode_frame(&decoder, window, (int)available,
                                                pcm, &info);
        if (info.frame_bytes > 0 && (info.hz > 0 || samples > 0)) {
            const size_t consumed = (size_t)info.frame_bytes;
            assert(consumed <= available);
            const bool frame_header_seen = info.hz > 0 && info.layer > 0;
            if ((frame_header_seen && info.layer != 3) ||
                (samples > 0 && !frame_header_seen)) {
                if (bad_layer_skips) ++*bad_layer_skips;
                assert(omnia_byte_ring_consume(&ring, consumed) == consumed);
                continue;
            }
            assert(omnia_byte_ring_consume(&ring, consumed) == consumed);
            if (samples > 0) ++decoded;
        } else if (eof) {
            (void)omnia_byte_ring_consume(&ring,
                                          omnia_mp3_no_sync_discard(available, true));
            mp3dec_init(&decoder);
        } else if ((size_t)info.frame_bytes >= available) {
            /* Всё окно — мусор: жечь сразу, хвост под частичный кадр. */
            if (available > RADIO_MP3_SYNC_RETAIN_BYTES)
                (void)omnia_byte_ring_consume(
                    &ring, omnia_mp3_no_sync_discard(available, false));
        } else if (info.frame_bytes > 0) {
            /* Синхр найден со смещением, кадр неполный — выравниваемся. */
            assert(omnia_byte_ring_consume(&ring, (size_t)info.frame_bytes) ==
                   (size_t)info.frame_bytes);
        }
        /* иначе: валидный кадр в голове, данных мало — ждём. */
    }
    return decoded;
}

static void put_l3_frame(uint8_t *dst, unsigned bitrate_index, unsigned rate_index)
{
    /* MPEG1 Layer III, без CRC, payload нулевой («без резервуара»). */
    uint8_t header[4] = {0xff, 0xfb, (uint8_t)(bitrate_index << 4U | rate_index << 2U), 0};
    const size_t frame_bytes = hdr_frame_bytes(header, 0);
    memset(dst, 0, frame_bytes);
    memcpy(dst, header, 4);
}

static void check_tolerant_stream(void)
{
    static uint8_t stream[60000];
    const size_t chunks[] = {333, 4096, 8192};

    /* A. Мусор-префикс 9 КБ (> окна декодера), включая ложные синхры
     * 0xFF 0xE0 (зарезервированная версия — не кадр), затем VBR-прыжки
     * битрейта: все валидные кадры должны декодироваться. */
    for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); ++c) {
        size_t n = 0;
        while (n < 9000) {
            stream[n++] = 0x55;
            if (n + 4 <= 9000 && n % 64 == 0) {
                stream[n++] = 0xff; stream[n++] = 0xe0;
                stream[n++] = 0x00; stream[n++] = 0x00;
            }
        }
        const unsigned vbr[] = {9, 14, 11, 13, 10, 12}; /* 128…384 kbps-прыжки */
        const size_t frames = 24;
        for (size_t i = 0; i < frames; ++i) {
            put_l3_frame(stream + n, vbr[i % 6], 0 /* 44.1 кГц */);
            n += hdr_frame_bytes(stream + n, 0);
        }
        assert(n < sizeof(stream));
        unsigned skips = 0;
        assert(tolerant_run(stream, n, chunks[c], &skips) == frames);
        assert(skips == 0);
    }

    /* B. Один битый байт между кадрами ПОСЛЕ лока (позиция > порога
     * RADIO_MP3_DECODE_MIN_BYTES): поток продолжается без обрыва. Ровно
     * один кадр — тот, что стоит прямо перед битым байтом, — пропускается:
     * minimp3 подтверждает кадр следующим заголовком, а битый байт
     * подтверждение ломает (кадр и есть «сбойный пакет»). Кадры после
     * мусора декодируются. */
    size_t n = 0;
    for (size_t i = 0; i < 8; ++i) { put_l3_frame(stream + n, 9, 0); n += hdr_frame_bytes(stream + n, 0); }
    stream[n++] = 0x55;
    for (size_t i = 0; i < 8; ++i) { put_l3_frame(stream + n, 14, 0); n += hdr_frame_bytes(stream + n, 0); }
    assert(tolerant_run(stream, n, 777, NULL) == 15);

    /* C. MPEG1 Layer II «подделка»: кадр чужого слоя пропускается веткой
     * layer != 3 (НЕ fail_stream/обрыв), оба кадра съедены, поток жив. */
    n = 0;
    {
        uint8_t l2[4] = {0xff, 0xfd, (uint8_t)(8 << 4U), 0}; /* L2, 128 kbps, 44.1 */
        const size_t l2_bytes = hdr_frame_bytes(l2, 0);
        memset(stream, 0, 2 * l2_bytes);
        memcpy(stream, l2, 4);
        memcpy(stream + l2_bytes, l2, 4);
        n = 2 * l2_bytes;
    }
    unsigned layer_skips = 0;
    assert(tolerant_run(stream, n, 8192, &layer_skips) == 0);
    /* Чужой слой должен пропускаться веткой layer != 3, а не ронять поток. */
    assert(layer_skips == 2);

    /* D. Xing/VBRI/LAME-кадр (VBR-индикация) декодируется как обычный кадр
     * и не останавливает поток: Xing-кадр + 5 обычных = 6. */
    n = 0;
    put_l3_frame(stream + n, 11, 0);
    {
        uint8_t *xing = stream + n + 4 + 32; /* MPEG1 stereo: Xing после side info */
        memcpy(xing, "Xing", 4);
        xing[4] = 0; xing[5] = 0; xing[6] = 0; xing[7] = 10; /* флаги + 10 кадров */
    }
    n += hdr_frame_bytes(stream + n, 0);
    for (size_t i = 0; i < 5; ++i) { put_l3_frame(stream + n, 9, 0); n += hdr_frame_bytes(stream + n, 0); }
    assert(tolerant_run(stream, n, 200, NULL) == 6);

    /* E. Хвост ID3v1 «TAG» встык за кадрами: тег съедается на EOF, поток
     * не роняется. Кадр, напрямую предшествующий тегу, minimp3 не
     * подтверждает (следующий «заголовок» — TAG) и пропускает — это
     * upstream-поведение, одна потеря на файл, не обрыв эфира. */
    n = 0;
    for (size_t i = 0; i < 5; ++i) { put_l3_frame(stream + n, 9, 0); n += hdr_frame_bytes(stream + n, 0); }
    memcpy(stream + n, "TAG", 3);
    memset(stream + n + 3, 0, 125);
    n += 128;
    assert(tolerant_run(stream, n, 200, NULL) == 4);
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
    check_tolerant_stream();
    puts("[OK] MP3 128–320 kbps / 44.1 & 48 kHz: split frames, wrapped FIFO, no lost frames");
    puts("[OK] ID3v2.2/v2.3/v2.4: заголовок/размер/footer валидируются, теги любого размера считаются");
    puts("[OK] Толерантный MP3: мусор-префикс, ложные синхры, чужой слой, Xing, ID3v1 — без обрыва эфира");
}
