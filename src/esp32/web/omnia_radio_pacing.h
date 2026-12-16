/*
 * omnia_radio_pacing.h — чистая (host-testable) логика плавного pacing'а
 * чтения HTTP/TLS-сокета и подтверждения валидных декодированных аудиофреймов
 * нового соединения после реконнекта (защита от TCP ZeroWindow и сброс Auto-Heal).
 */
#ifndef OMNIA_RADIO_PACING_H
#define OMNIA_RADIO_PACING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Минимальное свободное место в сжатом кольце перед чтением сокета:
 * сопоставимо с 1 кадром MP3 320 kbps (~1045 Б / ~26 мс), чтобы сокет
 * вычитывался часто и регулярно без блокировки внутри HTTP_EVENT_ON_DATA
 * и без дробления на однобайтовые чтения. */
#define OMNIA_RADIO_PACE_MIN_BYTES        1024U
/* Размер порции чтения в режиме плавного pacing'а (когда кольцо заполнено
 * ≥ 75 %): ~1–3 TCP MSS, при шаге 1 мс (HZ=1000) даёт до ~4 МБ/с — с большим
 * запасом даже для 24/192 FLAC, не упираясь резко в стенку полного кольца. */
#define OMNIA_RADIO_PACE_CHUNK_BYTES      4096U
#define OMNIA_RADIO_PACE_DELAY_MS         1U

/* Возвращает размер порции байт для esp_http_client_read() (0 = подождать
 * OMNIA_RADIO_PACE_DELAY_MS мс). При ring_free < high_free_bytes выставляет
 * *paced = true, чтобы цикл выдерживал короткий 1-мс шаг между чтениями. */
static inline size_t omnia_radio_pace_read_len(size_t ring_free,
                                               size_t high_free_bytes,
                                               size_t max_read_bytes,
                                               bool *paced)
{
    if (paced) *paced = false;
    if (max_read_bytes == 0U || ring_free < OMNIA_RADIO_PACE_MIN_BYTES) {
        return 0U;
    }
    size_t len = max_read_bytes;
    if (ring_free < high_free_bytes) {
        if (len > OMNIA_RADIO_PACE_CHUNK_BYTES) {
            len = OMNIA_RADIO_PACE_CHUNK_BYTES;
        }
        if (paced) *paced = true;
    }
    if (len > ring_free) len = ring_free;
    return len;
}

/* Отслеживание валидных декодированных аудиофреймов именно из НОВОГО
 * HTTP-соединения (а не из хвоста байт старого соединения в кольце). */
typedef struct {
    uint64_t connect_byte_mark;
    uint32_t frame_seq_base;
    bool     armed;
    bool     confirmed;
} omnia_radio_conn_confirm_t;

static inline void omnia_radio_conn_confirm_init(omnia_radio_conn_confirm_t *c,
                                                 uint64_t written_total)
{
    if (!c) return;
    c->connect_byte_mark = written_total;
    c->frame_seq_base = 0U;
    c->armed = false;
    c->confirmed = false;
}

/* Возвращает true ровно один раз, когда декодер:
 *  1) потребил байты строго после connect_byte_mark (новое соединение), и
 *  2) после этого выдал хотя бы один новый валидный аудиокадр при здоровом тракте. */
static inline bool omnia_radio_conn_confirm_step(omnia_radio_conn_confirm_t *c,
                                                 uint64_t consumed_total,
                                                 uint32_t decoded_frame_seq,
                                                 bool healthy)
{
    if (!c || c->confirmed || consumed_total <= c->connect_byte_mark) {
        return false;
    }
    if (!c->armed) {
        c->frame_seq_base = decoded_frame_seq;
        c->armed = true;
        return false;
    }
    if (decoded_frame_seq != c->frame_seq_base && healthy) {
        c->confirmed = true;
        return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_PACING_H */
