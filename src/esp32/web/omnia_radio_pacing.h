/*
 * omnia_radio_pacing.h — чистая (host-testable) логика:
 *   1) выбора размера чтения HTTP/TLS-сокета (полные 16 КиБ пачки без
 *      дробления на 4 КБ и без искусственных пауз, пока в сжатом кольце
 *      свободно >= max_read_bytes);
 *   2) детекции 1- и 2-шагового цикла HTTP-редиректов (A -> A, A -> B -> A,
 *      например https <-> http);
 *   3) подтверждения валидных декодированных аудиофреймов нового соединения
 *      после реконнекта (сброс счётчика Auto-Heal);
 *   4) паузы 8-секундного таймера простоя для конечных треков (DLNA/.m4a/.mp4)
 *      при бэкпрешере/заполненном кольце или уже накопленном PCM и во время
 *      пользовательской паузы;
 *   5) 10-секундного watchdog'а зависания живого эфира в REBUF (PCM == 0)
 *      при нулевом приходе байт из сокета.
 */
#ifndef OMNIA_RADIO_PACING_H
#define OMNIA_RADIO_PACING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Минимальное свободное место в сжатом кольце перед чтением сокета:
 * при меньшем остатке отдаём тик 1 мс декодеру, чтобы не блокироваться
 * внутри HTTP_EVENT_ON_DATA и не дробить чтение на однобайтовые вызовы. */
#define OMNIA_RADIO_PACE_MIN_BYTES        1024U
#define OMNIA_RADIO_PACE_DELAY_MS         1U

/* Целевое заполнение сжатого кольца зависит от формата: MP3/AAC держим на
 * ~320 КиБ (внутри диапазона 256-384 КиБ), чтобы сокет вычитывался
 * регулярно каждые ~50-150 мс и не копил десятки секунд молчания с
 * последующим TCP ZeroWindow и обрывом Icecast. 0 — без лимита (FLAC и
 * Ogg-кодеки: полное кольцо 1.5 МиБ, как и раньше). */
#define OMNIA_RADIO_PACE_MP3_TARGET_BYTES (320U * 1024U)

/* Ограничивает свободное место кольца целевым заполнением: пока занято
 * меньше target_fill — отдаём min(ring_free, остаток до цели); при
 * достижении цели — 0 (сокет ждёт, декодер освобождает место). */
static inline size_t omnia_radio_pace_ring_free(size_t ring_free,
                                                size_t ring_used,
                                                size_t target_fill)
{
    if (target_fill == 0U) return ring_free;
    if (ring_used >= target_fill) return 0U;
    const size_t room = target_fill - ring_used;
    return (room < ring_free) ? room : ring_free;
}

/* Возвращает размер порции байт для esp_http_client_read() (0 = подождать
 * OMNIA_RADIO_PACE_DELAY_MS мс). Пока ring_free >= max_read_bytes (16384 Б),
 * всегда возвращает полные max_read_bytes без дробления и без пауз. В хвосте
 * перед полным заполнением (MIN_BYTES <= ring_free < max_read_bytes) читает
 * ровно ring_free, чтобы HTTP_EVENT_ON_DATA не блокировался. */
static inline size_t omnia_radio_pace_read_len(size_t ring_free,
                                               size_t max_read_bytes)
{
    if (max_read_bytes == 0U || ring_free < OMNIA_RADIO_PACE_MIN_BYTES) {
        return 0U;
    }
    return (ring_free >= max_read_bytes) ? max_read_bytes : ring_free;
}

/* Возвращает true, если переход current_url -> next_url образует 1-шаговый
 * (A -> A) или 2-шаговый (A -> B -> A, например https <-> http) цикл. */
static inline bool omnia_radio_is_redirect_loop(const char *prev_url,
                                                const char *current_url,
                                                const char *next_url)
{
    if (!next_url || next_url[0] == '\0') return false;
    if (current_url && strcmp(next_url, current_url) == 0) return true;
    if (prev_url && prev_url[0] != '\0' && strcmp(next_url, prev_url) == 0) {
        return true;
    }
    return false;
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

/* Возвращает true, если 8-секундный таймер отсутствия входных данных HTTP
 * следует поставить на паузу (сбросить отсчёт):
 *  - пользователь поставил воспроизведение на паузу (paused);
 *  - конечный трек (DLNA / локальный .m4a/.mp4) ждёт освобождения кольца
 *    (ring_full_or_wait) либо в PCM-буфере уже есть кадры (pcm_filled_frames > 0)
 *    и воспроизведение расходует накопленный запас. */
static inline bool omnia_radio_stall_timer_should_pause(bool paused,
                                                        bool finite_track,
                                                        bool ring_full_or_wait,
                                                        size_t pcm_filled_frames)
{
    if (paused) return true;
    if (finite_track && (ring_full_or_wait || pcm_filled_frames > 0U)) {
        return true;
    }
    return false;
}

/* Жёсткий потолок SO_RCVTIMEO (lwIP socket receive timeout) <= 4 с. */
#define OMNIA_RADIO_SOCKET_RCVTIMEO_MAX_MS          4000U

/* Порог зависания уже игравшего живого эфира: PCM == 0 (REBUF) и 0 новых байт
 * из сокета подряд в течение 10 с -> принудительное закрытие сокета и Auto-Heal. */
#define OMNIA_RADIO_LIVE_REBUF_STALL_TIMEOUT_US     (10LL * 1000000LL)

typedef struct {
    bool    active;
    int64_t zero_pcm_zero_bytes_since_us;
} omnia_radio_rebuf_wd_t;

static inline void omnia_radio_rebuf_wd_init(omnia_radio_rebuf_wd_t *wd,
                                             int64_t now_us)
{
    if (!wd) return;
    wd->active = false;
    wd->zero_pcm_zero_bytes_since_us = now_us;
}

static inline void omnia_radio_rebuf_wd_note_bytes(omnia_radio_rebuf_wd_t *wd,
                                                    int64_t now_us)
{
    if (!wd) return;
    wd->active = false;
    wd->zero_pcm_zero_bytes_since_us = now_us;
}

/* Возвращает true, если уже игравшая живая (!finite_track && was_playing)
 * станция (не на паузе) упала в REBUF (pcm_buffering && pcm_filled_frames == 0)
 * и не получила из сокета ни одного нового байта в течение 10 с подряд. */
static inline bool omnia_radio_rebuf_wd_step(omnia_radio_rebuf_wd_t *wd,
                                              bool paused,
                                              bool finite_track,
                                              bool was_playing,
                                              bool pcm_buffering,
                                              size_t pcm_filled_frames,
                                              bool new_socket_bytes,
                                              int64_t now_us)
{
    if (!wd) return false;
    if (paused || finite_track || !was_playing || new_socket_bytes ||
        !pcm_buffering || pcm_filled_frames > 0U) {
        wd->active = false;
        wd->zero_pcm_zero_bytes_since_us = now_us;
        return false;
    }
    if (!wd->active) {
        wd->active = true;
        wd->zero_pcm_zero_bytes_since_us = now_us;
        return false;
    }
    return (now_us - wd->zero_pcm_zero_bytes_since_us) >=
           OMNIA_RADIO_LIVE_REBUF_STALL_TIMEOUT_US;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_PACING_H */
