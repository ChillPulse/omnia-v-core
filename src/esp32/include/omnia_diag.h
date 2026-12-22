/*
 * omnia_diag.h — телеметрия тракта в UART: строки [DIAG] каждые 250 мс
 * (по умолчанию выключено — остаётся штатный лог раз в 5 с) и мгновенные
 * события [DIAG-EVT] (underrun, открытие/закрытие гейта, Auto-Heal,
 * смена кодека/формата).
 *
 * Управление: тумблер «Подробный UART-лог буферов (250 мс)» в Сервисном
 * меню Web-UI -> GET/POST /api/diag/uart -> NVS omnia_cfg/diag_uart.
 *
 * Единый формат для любых источников: снапшот собирает omnia_diag.c из
 * общих звеньев (PCM-гейт, I2S DMA, куча) + пуш-данных активного
 * источника (NET/DEC от сетевого радио сейчас; USB/SD, BT и USB-DAC
 * подключатся теми же omnia_diag_net_update()/omnia_diag_dec_frame()).
 *
 * Форматирование — чистая функция в заголовке (без IDF), покрыта
 * хост-тестом tests/test_diag_format.c.
 */
#ifndef OMNIA_DIAG_H
#define OMNIA_DIAG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* NET: заполнение сжатого кольца, скорость скачивания, сокет */
    uint32_t    net_used_kb;
    uint32_t    net_pct;
    uint32_t    net_rate_kbs;
    const char *net_state;    /* READ / WAIT / RECONN / — */
    /* DEC: активный кодек, avg/max время кадра за окно, число кадров */
    const char *dec_codec;
    uint32_t    dec_avg_us;
    uint32_t    dec_max_us;
    uint32_t    dec_frames;
    /* PCM: заполнение кольца (мс) к цели, состояние гейта, underrun */
    uint32_t    pcm_fill_ms;
    uint32_t    pcm_target_ms;
    const char *pcm_gate;     /* OPEN / REBUF / — */
    uint32_t    pcm_underruns;
    /* I2S: заполнение DMA (мс) и свободная куча */
    uint32_t    i2s_dma_ms;
    uint32_t    internal_kb;
    uint32_t    dma_kb;
} omnia_diag_snapshot_t;

/* Компактная строка одного тика (без префикса тега ESP_LOG):
 * [DIAG] NET 512КБ 34% 42КБ/с READ | DEC FLAC avg 3.1 max 6.7 мс n=24 |
 *       PCM 640/1500 мс OPEN u=2 | I2S 45 мс | INTERNAL 82 КБ DMA 75 КБ
 * Возвращает длину без завершающего нуля (0 — ошибка). */
static inline size_t omnia_diag_format_line(const omnia_diag_snapshot_t *s,
                                            char *buf, size_t cap)
{
    if (!s || !buf || cap == 0U) return 0U;
    const unsigned avg_i = (unsigned)(s->dec_avg_us / 1000U);
    const unsigned avg_f = (unsigned)((s->dec_avg_us % 1000U) / 100U);
    const unsigned max_i = (unsigned)(s->dec_max_us / 1000U);
    const unsigned max_f = (unsigned)((s->dec_max_us % 1000U) / 100U);
    const int n = snprintf(buf, cap,
        "[DIAG] NET %luКБ %u%% %luКБ/с %s | DEC %s avg %u.%u max %u.%u мс n=%lu | "
        "PCM %lu/%lu мс %s u=%lu | I2S %lu мс | INTERNAL %lu КБ DMA %lu КБ",
        (unsigned long)s->net_used_kb, (unsigned)s->net_pct,
        (unsigned long)s->net_rate_kbs,
        (s->net_state && s->net_state[0]) ? s->net_state : "—",
        (s->dec_codec && s->dec_codec[0]) ? s->dec_codec : "—",
        avg_i, avg_f, max_i, max_f, (unsigned long)s->dec_frames,
        (unsigned long)s->pcm_fill_ms, (unsigned long)s->pcm_target_ms,
        (s->pcm_gate && s->pcm_gate[0]) ? s->pcm_gate : "—",
        (unsigned long)s->pcm_underruns,
        (unsigned long)s->i2s_dma_ms,
        (unsigned long)s->internal_kb, (unsigned long)s->dma_kb);
    if (n < 0) return 0U;
    return ((size_t)n < cap) ? (size_t)n : (cap - 1U);
}

/* Текущее состояние тумблера (NVS поднимается в omnia_diag_start). */
bool omnia_diag_enabled(void);
/* Сохранить тумблер в NVS. Вызывать ТОЛЬКО из httpd-задачи (NVS/flash
 * запрещены на PSRAM-стеках задач радио/аудио). */
void omnia_diag_set_enabled(bool on);
/* Инициализация: NVS + задача опроса 250 мс. Вызывается из app_main. */
void omnia_diag_start(void);

/* Мгновенное [DIAG-EVT]-событие (выводится только при включённом логе). */
void omnia_diag_event(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* Пуш-телеметрия от активного источника (сетевое радио; в будущем —
 * USB/SD, BT, USB-DAC). Вызывается только при включённом логе. */
void omnia_diag_net_update(uint32_t used_bytes, uint32_t total_bytes,
                           uint32_t rate_bytes_s, const char *state);
void omnia_diag_dec_frame(const char *codec, uint32_t duration_us);
/* Сброс имени кодека в [DIAG] («—»): ошибка подключения/остановка
 * станции не должны показывать устаревший DEC-кодек. */
void omnia_diag_dec_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DIAG_H */
