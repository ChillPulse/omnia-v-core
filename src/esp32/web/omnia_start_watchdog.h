/*
 * omnia_start_watchdog.h — «умный» стартовый watchdog эфира (Stage-2, §5.4;
 * Этап 2.1 — эксклюзивность на этапе запуска).
 *
 * Правила (спека: любой MP3 стартует за разумное время, 24/7 без вечного
 * BUFFERING):
 *   — жёсткий потолок старта: 16 с с первого НЕ-тегового байта сессии;
 *     потолок переживает быстрые переподключения (overall cap);
 *   — мягкое окно прогресса: 6 с без роста pcm/compressed в стартовой
 *     фазе → ровно ОДНО быстрое переподключение, повторный stall — ERROR
 *     («Буферизация зависла…») — но медленные AU/UY-серверы, растущие
 *     по чуть-чуть, окно не подводит (каждый рост сдвигает дедлайн);
 *   — после первого реального звука (start_completed) потолок и окно
 *     сняты навсегда: дальше работает штатный Auto-Heal 24/7.
 *
 * Этап 2.1 — единый watchdog на старте (устранение 35-секундных циклов
 * Auto-Heal со стенда): пока start_completed == false (станция НЕ перешла
 * в устойчивый PLAYING — PCM-поток открыт и adaptive prebuffer-гейт уже
 * пропустил кольцо в I2S), этот watchdog является ЕДИНСТВЕННЫМ контроллером
 * старта:
 *   — отдельный 6-секундный BUFFERING-watchdog в radio_decoder_task им
 *     не работает (он включается гейтом start_completed);
 *   — 5-попыточный Auto-Heal в autoheal_wait() тоже выключен: на старте
 *     максимум 1 быстрый реконнект (общий бюджет со STALL-окном), дальше —
 *     понятный STOP/ERROR с причиной;
 *   — если за OMNIA_START_TIMEOUT_US звук не пошёл — принудительная
 *     остановка потока (fail_stream → ERROR).
 * start_completed выставляет только radio_decoder_task, когда
 * !omnia_audio_pcm_is_buffering() — «первый кадр» звуком НЕ считается.
 *
 * Чистый C, без ESP-IDF — покрывается host-тестом test_start_watchdog.c.
 * Одно состояние на эфирную сессию (задача декодера); структура живёт
 * глобально, потому что потолок переживает смену HTTP-поколения.
 */
#ifndef OMNIA_START_WATCHDOG_H
#define OMNIA_START_WATCHDOG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Жёсткий потолок старта: первый байт → звук (см. arm()). */
#define OMNIA_START_TIMEOUT_US   (16LL * 1000000LL)
/* Мягкое окно «нет прогресса» в стартовой фазе. */
#define OMNIA_STALL_WINDOW_US    (6LL * 1000000LL)
/* Сетевая фаза старта — ОТДЕЛЬНЫЙ лимит: DNS + 302-редиректы + TLS handshake
 * до первых аудио-байтов (Radio locked) живут этими 8 с и НЕ едят кап 16 с
 * на набор PCM-подушки (дальние серверы: Чили/Тасмания — 3–4 с на соединение). */
#define OMNIA_START_NET_BUDGET_US (8LL * 1000000LL)

/* Сетевая фаза исчерпана: первые аудио-байты не пришли за 8 с от t0
 * (вход в run_station). После Radio locked или стартового PLAYING — никогда. */
static inline bool omnia_start_wd_net_expired(bool radio_locked,
                                              bool start_completed,
                                              int64_t net_t0_us,
                                              int64_t now_us)
{
    if (radio_locked || start_completed || net_t0_us == 0) return false;
    return (now_us - net_t0_us) >= OMNIA_START_NET_BUDGET_US;
}

typedef enum {
    OMNIA_WD_OK = 0,
    OMNIA_WD_STALL = 1,    /* 6 с без роста прогресса до старта звука */
    OMNIA_WD_EXPIRED = 2   /* потолок 16 с исчерпан, звук не пошёл */
} omnia_wd_action_t;

typedef struct {
    int64_t  session_start_us;   /* момент arm() — первый не-теговый байт */
    int64_t  stall_deadline_us;  /* 0 = не взведён */
    uint64_t pcm_hw;             /* high-water роста PCM (кадры) */
    uint64_t compressed_hw;      /* high-water роста сжатого кольца (байты) */
    bool     armed;              /* первый не-теговый байт виден */
    bool     start_completed;    /* звук реально пошёл — кап снят */
    bool     fast_reconnect_used;/* бюджет «1 быстрый реконнект» исчерпан */
} omnia_start_wd_t;

/* Полный сброс: новая эфирная сессия (новая play-команда) либо ERROR. */
static inline void omnia_start_wd_init(omnia_start_wd_t *w)
{
    w->session_start_us = 0;
    w->stall_deadline_us = 0;
    w->pcm_hw = 0;
    w->compressed_hw = 0;
    w->armed = false;
    w->start_completed = false;
    w->fast_reconnect_used = false;
}

/* Смена HTTP-поколения (быстрый реконнект/autо-heal): НОВЫЙ отсчёт
 * прогресса, но потолок 16 с и бюджет быстрого реконнекта — те же
 * (overall cap). После успешного старта новая сессия начинается с
 * чистого листа — см. omnia_start_wd_restart_after_success(). */
static inline void omnia_start_wd_reconnect(omnia_start_wd_t *w)
{
    w->stall_deadline_us = 0;
    w->pcm_hw = 0;
    w->compressed_hw = 0;
    /* armed/session_start/fast_reconnect_used/start_completed — сохраняются. */
}

/* Звук пошёл: потолок и окно сняты навсегда (до следующей init()). */
static inline void omnia_start_wd_started(omnia_start_wd_t *w)
{
    w->start_completed = true;
    w->stall_deadline_us = 0;
}

/* Новая сессия ПОСЛЕ успешного старта (смена станции и т.п.). */
static inline void omnia_start_wd_restart_after_success(omnia_start_wd_t *w)
{
    if (w->start_completed) omnia_start_wd_init(w);
}

/* Первый не-теговый байт сессии: взводит потолок и окно прогресса. */
static inline void omnia_start_wd_arm(omnia_start_wd_t *w, int64_t now_us)
{
    if (w->armed) return;
    w->armed = true;
    w->session_start_us = now_us;
    w->stall_deadline_us = now_us + OMNIA_STALL_WINDOW_US;
}

/* Рост прогресса (pcm-кадры либо байты сжатого кольца) сдвигает окно. */
static inline void omnia_start_wd_progress(omnia_start_wd_t *w,
                                           uint64_t pcm_frames,
                                           uint64_t compressed_bytes,
                                           int64_t now_us)
{
    if (!w->armed || w->start_completed) return;
    bool grew = false;
    if (pcm_frames > w->pcm_hw) { w->pcm_hw = pcm_frames; grew = true; }
    if (compressed_bytes > w->compressed_hw) {
        w->compressed_hw = compressed_bytes;
        grew = true;
    }
    if (grew || w->stall_deadline_us == 0)
        w->stall_deadline_us = now_us + OMNIA_STALL_WINDOW_US;
}

/* Проверка каждую итерацию задачи декодера. */
static inline omnia_wd_action_t omnia_start_wd_tick(const omnia_start_wd_t *w,
                                                    int64_t now_us)
{
    if (w->start_completed) return OMNIA_WD_OK;
    if (w->armed && (now_us - w->session_start_us) >= OMNIA_START_TIMEOUT_US)
        return OMNIA_WD_EXPIRED;
    if (w->stall_deadline_us != 0 && now_us >= w->stall_deadline_us)
        return OMNIA_WD_STALL;
    return OMNIA_WD_OK;
}

/* Ровно ОДНО быстрое переподключение в стартовой фазе. */
static inline bool omnia_start_wd_take_fast_reconnect(omnia_start_wd_t *w)
{
    if (w->start_completed || w->fast_reconnect_used) return false;
    w->fast_reconnect_used = true;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_START_WATCHDOG_H */
