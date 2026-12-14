/* Контракт плагина декодера OMNIA — подготовка к AAC/HE-AAC и 24-bit FLAC
 * (аудит §4.2–4.3, P3).
 *
 * Зачем отдельный ABI, а не ещё ветки в omnia_radio.c: текущий путь привязан
 * к MP3 и `int16_t`-адаптеру, через который нельзя провести 24-битный lossless.
 * Этот заголовок описывает ЕДИНСТВЕННЫЙ разговор сессии/контроллера с декодером:
 *
 *   сжатый вход  →  probe() / decode_chunk()  →  нативный int32 PCM (24-bit
 *   aligned, LSB выровнен по биту 8)  →  существующий PCM ring / sink.
 *
 * Правила ABI:
 *  - decode_chunk() всегда заполняет *consumed / *produced, даже при ERROR;
 *  - результат говорит, что делать ДАЛЬШЕ: NEED_INPUT (дай сжатых байтов),
 *    NEED_OUTPUT (забери PCM и повтори), FORMAT_CHANGED (параметры PCM
 *    изменились — перенастрой sink, затем повтори), EOF (граница сегмента),
 *    ERROR (сессия невосстановима);
 *  - reset() вызывается при смене поколения/сессии и перед discontinuity;
 *    плагин обязан не публиковать PCM старого поколения;
 *  - рабочие буферы плагина — статика/PSRAM BSS в пределах workspace_bytes,
 *    никаких malloc на realtime-пути; decode_chunk() получает вход порциями
 *    (см. RADIO_DECODE_WINDOW_BYTES) и ограничен max_output_frames сверху;
 *  - генерация/отмена принадлежит контроллеру сессии: плагин не шлёт UART,
 *    не трогает mute/Fs и не владеет кольцами.
 *
 * Миграция текущего MP3-пути на этот ABI — отдельный следующий PR; здесь —
 * только контракт и его хостовая проверка (tests/test_decoder_abi.c). */
#ifndef OMNIA_DECODER_H
#define OMNIA_DECODER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_DECODER_ABI_VERSION 1U

typedef enum {
    /* Входных байтов не хватило — нужна следующая порция сжатого потока. */
    OMNIA_DECODER_NEED_INPUT = 0,
    /* Выходной буфер заполнен — забери PCM и продолжи с новым пространством. */
    OMNIA_DECODER_NEED_OUTPUT = 1,
    /* Параметры PCM изменились (частота/каналы/биты) — перенастрой sink
     * через get_info() и повтори вызов. */
    OMNIA_DECODER_FORMAT_CHANGED = 2,
    /* Позиционная граница конца сегмента (файл/хвост соединения): байты
     * входа исчерпаны, хвостовые сэмплы выданы (flush) либо сегмент пуст. */
    OMNIA_DECODER_EOF = 3,
    /* Невосстановимая ошибка сессии: контроллер завершает/переподключает
     * поток, следующий decode_chunk() возможен только после reset(). */
    OMNIA_DECODER_ERROR = 4
} omnia_decoder_result_t;

/* Раскладка PCM в int32_t-контейнере (нативный выход декодеров). */
typedef enum {
    /* 24 значащих бита, выровнены по биту 8: значение = sample << 8,
     * байты 0..1 — нулевые. Формат Direct-пути AT32 (24-bit в 32-bit слотах). */
    OMNIA_DECODER_PCM_S32_24 = 0,
    /* 16 значащих бит в старшей половине: value = sample << 16. */
    OMNIA_DECODER_PCM_S32_16 = 1
} omnia_decoder_pcm_layout_t;

/* Параметры выходного потока декодера. */
typedef struct {
    uint32_t sample_rate_hz;      /* 44100 / 48000 — цели Policy 1 */
    uint16_t channels;            /* 1..2 (моно в sink расширяется в stereo) */
    uint16_t valid_bits;          /* 16 или 24 значащих бит */
    omnia_decoder_pcm_layout_t layout;
    uint32_t max_output_frames;   /* верхняя граница produced за один вызов */
} omnia_decoder_format_t;

/* Результат одной операции decode_chunk(). consumed/produced заполняются
 * ВСЕГДА (0..), чтобы контроллер видел прогресс и при EOF/ERROR. */
typedef struct {
    omnia_decoder_result_t result;
    size_t consumed;              /* сжатых байт, реально съедено из входа */
    size_t produced;              /* стерео/моно-фреймов, реально записано */
} omnia_decoder_io_t;

typedef struct omnia_decoder_ops {
    /* Версия ABI: контроллер отклоняет плагин с неизвестной версией. */
    uint32_t abi_version;
    /* Короткое имя для логов/статуса ("MP3", "FLAC", "AAC"). */
    const char *name;

    /* Первые байты сегмента походят ли этому декодеру (MIME-agnostic:
     * проверяет сигнатуру контейнера/кодека). Может быть NULL. */
    bool (*probe)(const uint8_t *data, size_t len);

    /* Декодирует одну порцию входа в нативный int32 PCM.
     *  in/in_len        — доступные сжатые байты (не обязана быть граница кадра);
     *  consumed         — сколько байт действительно съедено (всегда <= in_len);
     *  out/out_frames   — пространство PCM (interleaved L/R), frames >= 1;
     *  produced         — сколько фреймов записано (всегда <= out_frames);
     *  format           — актуальные параметры выхода (переживают вызов).
     * Контракт прогресса: если result != ERROR && consumed == 0 &&
     * produced == 0, контроллер обязан дать либо новые входные байты
     * (NEED_INPUT), либо новое выходное пространство (NEED_OUTPUT). */
    omnia_decoder_result_t (*decode_chunk)(void *ctx,
                                           const uint8_t *in, size_t in_len,
                                           size_t *consumed,
                                           int32_t *out, size_t out_frames,
                                           size_t *produced,
                                           omnia_decoder_format_t *format);

    /* Полный сброс состояния (смена станции/поколения, discontinuity).
     * После вызова ни один байт старого сегмента не должен быть выдан. */
    void (*reset)(void *ctx);

    /* Текущие параметры и имя кодека для /api/radio и диагностики. */
    void (*get_info)(const void *ctx, omnia_decoder_format_t *format,
                     const char **codec_name);
} omnia_decoder_ops_t;

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DECODER_H */
