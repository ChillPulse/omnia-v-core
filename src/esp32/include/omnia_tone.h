/**
 * @file    omnia_tone.h
 * @brief   Стендовый тестовый тон — общий модуль для консоли и Web-UI.
 *
 *          Почему не команда AT32: генератор живёт на ESP32, тон подаётся как
 *          обычный вход OMNIA_SRC_ESP32_I2S. Стартовый путь без ожиданий:
 *          MUTE -> bypass -> выбор входа -> генератор (первые 60 мс — нули,
 *          затем синус) -> UNMUTE. Кнопка активна сразу, подтверждение UNMUTE
 *          не ждём: тон либо звучит, либо гаснет в omnia_tone_poll().
 *          Пользовательская громкость не меняется.
 *          Web-UI и консоль вызывают один и тот же код.
 *
 *          Тон сам PING не шлёт: keepalive живёт в at32_bridge.c и работает
 *          всегда, независимо от источника. Иначе UART-watchdog AT32 (3 с)
 *          приглушил бы тракт и тон «умер» бы сам.
 */

#ifndef OMNIA_TONE_H
#define OMNIA_TONE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_TONE_MIN_SECONDS   1U
#define OMNIA_TONE_MAX_SECONDS   30U
#define OMNIA_TONE_DEFAULT_HZ    1000.0f
#define OMNIA_TONE_DEFAULT_DBFS  (-12.0f)

typedef enum {
    OMNIA_TONE_OK = 0,
    OMNIA_TONE_ERR_ALREADY_RUNNING,   /* тон уже идёт — сначала stop */
    OMNIA_TONE_ERR_UNSAFE,            /* нет статуса AT32 / K2 включён / DC-авария */
    OMNIA_TONE_ERR_BAD_ARG,           /* частота/уровень/длительность вне пределов */
    OMNIA_TONE_ERR_LINK               /* AT32 не подтвердил команду */
} omnia_tone_err_t;

const char *omnia_tone_err_name(omnia_tone_err_t err);

/* Запустить тон. Блокирующая: несколько команд AT32 с таймаутами (~0,3 с).
 * Уровень ограничен сверху -1 dBFS, частота 20..20000 Гц, длительность 1..30 с. */
omnia_tone_err_t omnia_tone_start(float freq_hz, float level_dbfs, uint8_t seconds);

/* Остановить тон и заглушить тракт (MUTE). Идемпотентна. */
esp_err_t omnia_tone_stop(void);

/* Периодический вызов из задачи (не чаще 100 мс): гасит тон по таймауту,
 * при пропаже телеметрии, включении K2 или DC-аварии.
 * Keepalive PING — забота at32_bridge.c (BRIDGE_KEEPALIVE_MS), не тона. */
void omnia_tone_poll(void);

bool     omnia_tone_is_running(void);
uint32_t omnia_tone_remaining_s(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_TONE_H */
