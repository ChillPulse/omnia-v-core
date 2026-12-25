#ifndef OMNIA_HLS_SEG_H
#define OMNIA_HLS_SEG_H

/* Извлечение аудио из HLS-сегментов (init EXT-X-MAP и media .m4s/.mp4/.ts):
 *  - три формы размера ISO BMFF: обычный uint32_t size >= 8, 64-битный
 *    size == 1 (uint64_t largesize в следующих 8 байтах) и size == 0
 *    (mdat до конца HTTP-ответа сегмента);
 *  - ADTS-wrapping сэмплов mdat по размерам из trun/stsz (AAC-плагин
 *    принимает только ADTS-поток); channelConfiguration 1..7 (включая
 *    6 = 5.1) уходит в7-байтовый ADTS-заголовок как есть;
 *  - fMP4 FLAC: STREAMINFO из stsd→fLaC→dfLa один раз перед первым
 *    медиасегментом (и после DISCONTINUITY) пишется в кольцо42-байтовым
 *    префиксом "fLaC" + метадата-block + STREAMINFO;
 *  - MPEG-TS (.ts): лёгкий демуксер — синхробайт0x47 с шагом188,
 *    PAT→PMT, аудио-PID AAC ADTS 0x0F / MP3 0x03,0x04 → PES payload
 *    в сжатое кольцо;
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
/* fMP4 FLAC: "fLaC"(4) + заголовок метаблока(4) + STREAMINFO(34). */
#define OMNIA_HLS_STREAMINFO_BYTES  34U
#define OMNIA_HLS_FLAC_PREFIX_BYTES (4U + 4U + OMNIA_HLS_STREAMINFO_BYTES)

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
    uint8_t adts_ch;        /* каналы 1..7 (6 = 5.1) — в ADTS как есть */
    uint32_t stsz_fixed;    /* фиксированный размер сэмпла (fallback trun) */
    uint32_t stsz_count;
    uint32_t stsz_var[OMNIA_HLS_MAX_SAMPLES];
    size_t stsz_var_count;
    /* fMP4 FLAC (RFC 9639): 34-байтовый STREAMINFO из stsd→fLaC→dfLa (FullBox:
     * version/flags(4) + заголовок метаблока(4) + STREAMINFO);
     * flac_header_sent — 42-байтовый префикс уже уходил в кольцо (сбрасывается
     * переинициализацией сессии после DISCONTINUITY). */
    uint8_t streaminfo[34];
    bool has_streaminfo;
    bool flac_header_sent;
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
    /* MPEG-TS (.ts): лёгкий демуксер — синхро0x47/шаг188, PAT→PMT,
     * аудио-PID (AAC ADTS0x0F / MP3 0x03,0x04), сборка пакета188 Б. */
    bool ts;
    bool ts_synced;
    uint16_t ts_pmt_pid;    /* 0 — PAT ещё не разобран */
    uint16_t ts_audio_pid;  /* 0 — PMT ещё не разобран */
    uint8_t ts_pkt[188];
    size_t ts_have;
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
/* fMP4 FLAC: 42-байтовый префикс "fLaC" + 80 00 00 22 + STREAMINFO — ровно
 * те байты, что уходят в кольцо перед первым байтом mdat. false — кодек не
 * FLAC либо dfLa не разобран (префикса не будет, декодер не стартует). */
bool omnia_hls_flac_prefix(const omnia_hls_mp4_session_t *session,
                           uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES]);
/* Частота/битность/каналы из разобранного STREAMINFO (для лога владельца). */
bool omnia_hls_flac_format(const omnia_hls_mp4_session_t *session,
                           uint32_t *rate_hz, uint8_t *bits, uint8_t *channels);
/* Свежий контекст сегмента. */
void omnia_hls_seg_begin(omnia_hls_seg_ctx_t *ctx, bool mp4, bool is_init);
/* Свежий контекст MPEG-TS-сегмента (.ts): демуксер включён вместо BMFF. */
void omnia_hls_seg_begin_ts(omnia_hls_seg_ctx_t *ctx);
/* Три формы размера ISO BMFF. false — заголовок неполон (ждём байты). */
bool omnia_hls_box_payload(const uint8_t *hdr, size_t hdr_len,
                           uint64_t *payload_left, size_t *consumed);
/* Один чанк тела сегмента → кольцо (write). false — ошибка записи/стоп.
 * session не-const: fMP4 FLAC помечает flac_header_sent после первого
 * выпуска42-байтового префикса. */
bool omnia_hls_seg_feed(omnia_hls_seg_ctx_t *ctx, const uint8_t *data, size_t len,
                        omnia_hls_mp4_session_t *session,
                        omnia_hls_seg_write_fn write, void *user);

/* ============================================================================
 * Прогрессивный потоковый демуксер ISO BMFF (.m4a / .mp4)
 *
 * Вынесен в этот же модуль для локальных файлов M4A/MP4 (AAC mp4a + fLaC)
 * со смартфона/NAS (в т.ч. DLNA), отдаваемых обычным HTTP с Content-Type:
 * audio/mp4, audio/x-m4a, application/mp4, video/mp4 или расширением
 * .m4a/.mp4. Потоково разбирает ftyp, moov произвольного размера (с обложками
 * covr/JPEG и несколькими trak — выбирает аудио hdlr='soun'), stsd
 * (mp4a->esds / wave->esds и fLaC->dfLa), stsc/stsz/stco/co64 без жёсткого
 * потолка в 1024 сэмпла, все три формы размера mdat, несколько mdat и
 * фрагменты moof/trun без HLS-манифеста; произвольная нарезка HTTP-чанков.
 * ============================================================================ */

#define OMNIA_MP4_BOX_STACK_MAX 12U
#define OMNIA_MP4_BOX_BUF_CAP   1024U
#define OMNIA_MP4_STSC_INLINE   64U
#define OMNIA_MP4_STSZ_INLINE   1024U
#define OMNIA_MP4_STCO_INLINE   512U
#define OMNIA_MP4_TRUN_INLINE   512U

typedef enum {
    OMNIA_MP4_TOP_HDR = 0,
    OMNIA_MP4_TOP_SKIP,
    OMNIA_MP4_TOP_CONTAINER,
    OMNIA_MP4_TOP_MDAT,
} omnia_mp4_top_state_t;

typedef enum {
    OMNIA_MP4_LEAF_NONE = 0,
    OMNIA_MP4_LEAF_SKIP,     /* пропуск нерелевантного бокса (covr/udta/...) */
    OMNIA_MP4_LEAF_HDLR,
    OMNIA_MP4_LEAF_STSC,
    OMNIA_MP4_LEAF_STSZ,
    OMNIA_MP4_LEAF_STCO,
    OMNIA_MP4_LEAF_CO64,
    OMNIA_MP4_LEAF_STSD,
    OMNIA_MP4_LEAF_MP4A,
    OMNIA_MP4_LEAF_FLAC,
    OMNIA_MP4_LEAF_OPUS,
    OMNIA_MP4_LEAF_ESDS,
    OMNIA_MP4_LEAF_DFLA,
    OMNIA_MP4_LEAF_DOPS,
    OMNIA_MP4_LEAF_TRUN,
} omnia_mp4_leaf_kind_t;

typedef enum {
    OMNIA_MP4_MDAT_RAW = 0,      /* без таблицы: прямой passthrough (FLAC/Opus/ADTS) */
    OMNIA_MP4_MDAT_TABLE,        /* обычный MP4: stsc + stsz + stco/co64 */
    OMNIA_MP4_MDAT_FRAGMENT,     /* фрагментированный MP4: moof/trun */
} omnia_mp4_mdat_mode_t;

typedef struct {
    uint32_t first_chunk;        /* 1-based */
    uint32_t samples_per_chunk;
    uint32_t sample_desc_idx;
} omnia_mp4_stsc_entry_t;

typedef struct {
    omnia_hls_mp4_codec_t codec;
    uint8_t  adts_profile;
    uint8_t  adts_freq;
    uint8_t  adts_ch;
    uint32_t mp4a_hz;
    uint8_t  mp4a_ch;
    uint8_t  mp4a_ver;
    size_t   mp4a_hdr_need;      /* 28, 44 (v1) или 64 (v2) */
    uint8_t  streaminfo[OMNIA_HLS_STREAMINFO_BYTES];
    bool     has_streaminfo;
    bool     flac_header_sent;
    uint8_t  opus_head[19];
    bool     has_opus_head;
    bool     opus_ogg_hdr_sent;

    uint32_t hdlr;               /* 4CC handler_type ('soun' / 'vide' / 0) */
    bool     in_mdia;

    /* stsc: инлайн + опциональный динамический буфер (PSRAM/heap) */
    omnia_mp4_stsc_entry_t stsc_inline[OMNIA_MP4_STSC_INLINE];
    omnia_mp4_stsc_entry_t *stsc_dyn;
    uint32_t stsc_cap;
    uint32_t stsc_count;
    uint32_t stsc_expected;
    uint32_t stsc_parsed;
    uint8_t  stsc_hdr[12];
    size_t   stsc_hdr_have;

    /* stsz: инлайн + динамический буфер для длинных треков (>1024 сэмплов) */
    uint32_t stsz_fixed;
    uint32_t stsz_expected;
    uint32_t stsz_count;
    uint32_t stsz_parsed;
    uint32_t stsz_inline[OMNIA_MP4_STSZ_INLINE];
    uint32_t *stsz_dyn;
    uint32_t stsz_cap;
    uint8_t  stsz_hdr[12];
    size_t   stsz_hdr_have;

    /* stco (32-bit) / co64 (64-bit) */
    bool     stco_is_64;
    uint32_t stco_expected;
    uint32_t stco_count;
    uint32_t stco_parsed;
    uint32_t stco32_inline[OMNIA_MP4_STCO_INLINE];
    uint64_t *stco_dyn;
    uint32_t stco_cap;
    uint8_t  stco_hdr[8];
    size_t   stco_hdr_have;
    uint8_t  stco_entry_buf[8];
    size_t   stco_entry_have;
} omnia_mp4_trak_t;

typedef struct {
    char     type[4];
    uint64_t rem;
    bool     eof_box;
} omnia_mp4_box_frame_t;

typedef struct {
    omnia_mp4_top_state_t top_state;
    uint8_t  top_hdr[16];
    size_t   top_hdr_have;
    uint64_t top_box_rem;
    bool     top_box_eof;
    char     top_box_type[4];
    uint64_t file_pos;          /* абсолютное смещение от начала потока */

    /* Стек вложенных контейнеров внутри moov / moof (до 8 уровней). */
    omnia_mp4_box_frame_t stack[OMNIA_MP4_BOX_STACK_MAX];
    size_t   stack_depth;
    bool     in_moof;

    /* Текущий разбираемый листовой бокс (накапливается/стримится на лету). */
    omnia_mp4_leaf_kind_t leaf;
    uint64_t leaf_rem;
    bool     leaf_eof;
    char     leaf_type[4];
    uint8_t  box_buf[OMNIA_MP4_BOX_BUF_CAP];
    size_t   box_buf_len;
    size_t   box_skip_need;     /* пропуск заголовка/префикса до полезных данных */
    size_t   box_skip_done;

    /* Стейджинг текущего trak и зафиксированный аудио-трак. */
    bool     in_trak;
    omnia_mp4_trak_t cur_trak;
    omnia_mp4_trak_t audio;
    bool     has_moov;

    /* Фрагментированный MP4 (moof -> traf -> trun). */
    uint32_t trun_inline[OMNIA_MP4_TRUN_INLINE];
    uint32_t *trun_dyn;
    uint32_t trun_cap;
    uint32_t trun_count;
    uint32_t trun_idx;

    /* Состояние чтения mdat и выдачи сэмплов в сжатое кольцо. */
    bool     in_mdat;
    uint64_t mdat_rem;
    bool     mdat_eof;
    uint64_t mdat_payload_start;
    omnia_mp4_mdat_mode_t mdat_mode;
    bool     table_aligned;
    int64_t  table_offset_delta;
    bool     in_audio_sample;
    bool     sample_header_pending;
    uint8_t  sample_hdr[272]; /* до 42 Б fLaC / 7 Б ADTS / OggS+lacing Opus */
    uint32_t opus_ogg_seq;
    uint64_t opus_granule;
    size_t   sample_hdr_len;
    size_t   sample_hdr_sent;
    uint32_t sample_rem;
    uint32_t cur_chunk_idx;
    uint32_t cur_sample_idx;
    uint32_t chunk_samples_rem;
    bool     chunk_pos_initialized;
    uint64_t next_audio_offset;
    bool     unsupported_codec;
    bool     adts_passthrough_checked;
    uint8_t  adts_sniff[2];
    size_t   adts_sniff_len;

    /* Телеметрия для лога владельца. */
    uint32_t boxes_seen;
    uint32_t samples_emitted;
    uint32_t bytes_to_ring;
} omnia_mp4_prog_t;

/* Инициализация / сброс (освобождает динамические таблицы сэмплов). */
void omnia_mp4_prog_begin(omnia_mp4_prog_t *prog);
void omnia_mp4_prog_reset(omnia_mp4_prog_t *prog);

/* Потоковая подача очередного HTTP-чанка .m4a/.mp4 → write() (ADTS или FLAC).
 * false — ошибка записи в кольцо или остановка потока. */
bool omnia_mp4_prog_feed(omnia_mp4_prog_t *prog, const uint8_t *data, size_t len,
                         omnia_hls_seg_write_fn write, void *user);

/* Признаки разобранного файла для радио (выбор декодера и лог старта). */
omnia_hls_mp4_codec_t omnia_mp4_prog_codec(const omnia_mp4_prog_t *prog);
bool omnia_mp4_prog_has_streaminfo(const omnia_mp4_prog_t *prog);
bool omnia_mp4_prog_flac_format(const omnia_mp4_prog_t *prog,
                                uint32_t *sample_rate_hz,
                                uint8_t *bits_per_sample,
                                uint8_t *channels);
bool omnia_mp4_prog_unsupported(const omnia_mp4_prog_t *prog);
bool omnia_mp4_prog_saw_mdat(const omnia_mp4_prog_t *prog);
bool omnia_mp4_prog_saw_ftyp(const omnia_mp4_prog_t *prog);
bool omnia_mp4_prog_has_audio(const omnia_mp4_prog_t *prog);
void omnia_mp4_prog_aac_params(const omnia_mp4_prog_t *prog,
                               uint8_t *profile, uint8_t *freq, uint8_t *ch);

#endif /* OMNIA_HLS_SEG_H */
