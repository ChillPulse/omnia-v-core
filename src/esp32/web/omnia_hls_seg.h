#ifndef OMNIA_HLS_SEG_H
#define OMNIA_HLS_SEG_H

/* Извлечение аудио из HLS-сегментов (init EXT-X-MAP и media .m4s/.mp4):
 *  - три формы размера ISO BMFF: обычный uint32_t size >= 8, 64-битный
 *    size == 1 (uint64_t largesize в следующих 8 байтах) и size == 0
 *    (mdat до конца HTTP-ответа сегмента);
 *  - ADTS-wrapping сэмплов mdat по размерам из trun/stsz (AAC-плагин
 *    принимает только ADTS-поток);
 *  - сырой аудиопоток без moof/mdat (fLaC, OggS, ADTS 0xFFF) и сегменты
 *    с moof больше OMNIA_HLS_PRE_CAP переключаются в прямой pass-through
 *    в кольцо без потери уже прочитанных байт.
 * Модуль чистый (без ESP-IDF): запись в кольцо и поколение потока —
 * колбэки владельца (src/esp32/web/omnia_radio.c), хост-тесты
 * tests/test_hls_seg.c гоняют ровно этот код. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Найденные верхнеуровневые боксы/события сегмента (для однократного
 * ESP_LOGI на первом init и первом медиасегменте). */
#define OMNIA_HLS_BOX_FTYP 0x01U
#define OMNIA_HLS_BOX_MOOV 0x02U
#define OMNIA_HLS_BOX_MOOF 0x04U
#define OMNIA_HLS_BOX_MDAT 0x08U
#define OMNIA_HLS_BOX_RAW  0x10U   /* сырой поток без moof/mdat */

/* Байты fMP4 до 'mdat' (ftyp+moov/moof). Пре-лимит медиасегмента: больше —
 * moof > 8 КиБ → pass-through. Для init (moov) лимит — только накопление
 * stsd, сверх него байты отбрасываются (moov декодер не нужен). */
#define OMNIA_HLS_PRE_CAP     8192U
#define OMNIA_HLS_MAX_SAMPLES 1024U

typedef enum {
    OMNIA_HLS_MP4_NONE = 0,
    OMNIA_HLS_MP4_AAC,
    OMNIA_HLS_MP4_FLAC,
    OMNIA_HLS_MP4_OPUS,
} omnia_hls_mp4_codec_t;

/* Состояние сессии по init-сегменту (stsd: mp4a/fLaC/Opus + esds/stsz).
 * Владеет радио; живёт в PSRAM (EXT_RAM_BSS_ATTR). */
typedef struct {
    omnia_hls_mp4_codec_t codec;
    uint8_t adts_profile;   /* object_type - 1 */
    uint8_t adts_freq;      /* частотный индекс ADTS */
    uint8_t adts_ch;        /* каналы */
    uint32_t stsz_fixed;    /* фиксированный размер сэмпла (fallback trun) */
    uint32_t stsz_count;
    uint32_t stsz_var[OMNIA_HLS_MAX_SAMPLES];
    size_t stsz_var_count;
} omnia_hls_mp4_session_t;

/* Контекст одного сегмента (memset на каждый fetch). */
typedef struct {
    bool mp4;               /* URL .mp4/.m4s — иначе сырой pass-through */
    bool init_segment;      /* EXT-X-MAP: moov, mdat в нём не бывает */
    bool in_mdat;
    bool passthrough;       /* сырой поток / moof > PRE_CAP → прямая запись */
    bool raw_checked;       /* первые 4 байта проверены на raw-сигнатуру */
    /* Пока mdat не найден, ВСЕ байты сегмента копируются сюда (полный
     * префикс потока) — разрезы чанками HTTP не требуют pend/carry:
     * боксы ищутся обходом по границам, заголовок mdat может быть
     * не дочитан и дорастает следующим чанком. */
    uint8_t pre[OMNIA_HLS_PRE_CAP];
    size_t pre_len;
    size_t box_scan_off;    /* инкрементальный скан top-level боксов в pre */
    uint64_t mdat_left;     /* payload до конца; UINT64_MAX = size == 0 */
    bool adts_started;      /* trun/stsz уже разобраны для сегмента */
    bool wrap_adts;         /* AAC: ADTS перед каждым сэмплом */
    size_t sample_idx;      /* индекс сэмпла в trun_sizes */
    size_t sample_pos;      /* байт сэмпла уже записано */
    uint32_t trun_sizes[OMNIA_HLS_MAX_SAMPLES];
    size_t trun_count;
    /* Телеметрия для однократного лога владельца. */
    uint32_t boxes_seen;
    uint32_t bytes_to_ring;
} omnia_hls_seg_ctx_t;

/* Запись извлечённых байт в сжатое кольцо (у owner — compressed_ring_write). */
typedef bool (*omnia_hls_seg_write_fn)(void *user, const uint8_t *data, size_t len);

void omnia_hls_mp4_session_init(omnia_hls_mp4_session_t *session);
/* init (ftyp+moov): кодек сессии по stsd + параметры ADTS + stsz. */
void omnia_hls_mp4_parse_init(omnia_hls_mp4_session_t *session,
                              const uint8_t *p, size_t n);
/* Свежий контекст сегмента. */
void omnia_hls_seg_begin(omnia_hls_seg_ctx_t *ctx, bool mp4, bool is_init);
/* Три формы размера ISO BMFF. false — заголовок неполон (ждём байты). */
bool omnia_hls_box_payload(const uint8_t *hdr, size_t hdr_len,
                           uint64_t *payload_left, size_t *consumed);
/* Один чанк тела сегмента → кольцо (write). false — ошибка записи/стоп. */
bool omnia_hls_seg_feed(omnia_hls_seg_ctx_t *ctx, const uint8_t *data, size_t len,
                        const omnia_hls_mp4_session_t *session,
                        omnia_hls_seg_write_fn write, void *user);

#endif /* OMNIA_HLS_SEG_H */
