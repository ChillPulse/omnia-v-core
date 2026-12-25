/**
 * @file    omnia_web_api.h
 * @brief   Чистая логика Web-API OMNIA, тестируемая на хосте (без ESP-IDF).
 *
 *          Здесь нет ни HTTP, ни FreeRTOS: только разбор JSON-тел запросов,
 *          валидация по той же политике, что и на AT32, и маппинг кодов ошибок
 *          протокола в HTTP-статусы и строки для UI.
 *
 *          Файл специально написан на C11 и не тянет IDF-заголовки, чтобы
 *          tests/test_web_api.c собирался обычным gcc в CI.
 */

#ifndef OMNIA_WEB_API_H
#define OMNIA_WEB_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "omnia_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* --- Пределы тела запроса и значений (те же границы, что в политике AT32) --- */
#define OMNIA_WEB_BODY_MAX          512U
#define OMNIA_WEB_VOLUME_MIN_DB     (-96.0f)
#define OMNIA_WEB_VOLUME_MAX_DB     0.0f
#define OMNIA_WEB_TONE_MIN_HZ       20.0f
#define OMNIA_WEB_TONE_MAX_HZ       20000.0f
/* Пределы тона: те же, что проверяет omnia_tone_start(). */
#define OMNIA_WEB_TONE_MIN_DBFS     (-96.0f)
#define OMNIA_WEB_TONE_MAX_DBFS     (-1.0f)
#define OMNIA_WEB_TONE_MIN_SECONDS  1U
#define OMNIA_WEB_TONE_MAX_SECONDS  30U

/* --- Результат разбора: код для HTTP + машиночитаемая строка для UI --- */
typedef enum {
    OMNIA_WEB_OK = 0,
    OMNIA_WEB_ERR_SYNTAX,       /* 400: не разобрали JSON */
    OMNIA_WEB_ERR_RANGE,        /* 422: значение вне допустимого диапазона */
    OMNIA_WEB_ERR_UNSUPPORTED,  /* 501/409: функция выключена в этой сборке */
    OMNIA_WEB_ERR_NOT_MUTED,    /* 409: AT32 требует MUTE перед операцией */
    OMNIA_WEB_ERR_TIMEOUT,      /* 504: AT32 не ответил */
    OMNIA_WEB_ERR_AT32          /* 502: AT32 ответил NACK иным кодом */
} omnia_web_err_t;

int         omnia_web_http_status(omnia_web_err_t err);
const char *omnia_web_err_name(omnia_web_err_t err);
/* Код ошибки протокола AT32 -> код Web-API (используется после ACK/NACK). */
omnia_web_err_t omnia_web_err_from_protocol(uint8_t status_code);
/* ESP-IDF esp_err_t -> Web-API: таймаут AT32 отдельно от прочих сбоев. */
omnia_web_err_t omnia_web_err_from_esp(int esp_err);

/* --- Минимальный разборщик плоского JSON-объекта ---
 * Поддерживает только то, что шлёт наш UI: {"key":123.5,"key2":true,"key3":"str"}.
 * Вложенных объектов нет. Это осознанно: полноценный парсер (cJSON) не нужен,
 * а поверхность атаки минимальна. Возвращает NULL, если ключ не найден. */

/* false, если тело не является корректным плоским JSON-объектом. */
bool omnia_web_json_valid(const char *body, size_t len);
/* Число по ключу. Возвращает false, если ключа нет или значение не число. */
bool omnia_web_json_number(const char *body, size_t len, const char *key, float *out);
/* Булево по ключу: принимает true/false и 0/1. */
bool omnia_web_json_bool(const char *body, size_t len, const char *key, bool *out);
/* Строка по ключу (без экранирования; кавычки обязательны). */
bool omnia_web_json_string(const char *body, size_t len, const char *key,
                           char *out, size_t out_cap);
/* Escape a C string as JSON string content (without quotes). The output is
 * always NUL-terminated when out != NULL and out_cap > 0. */
void omnia_web_json_escape(const char *in, char *out, size_t out_cap);

/* --- Разборчики команд (валидируют и заполняют payload протокола) --- */
bool omnia_web_parse_volume(const char *body, size_t len, omnia_cmd_volume_t *out);
bool omnia_web_parse_mute(const char *body, size_t len, bool *on, omnia_cmd_mute_t *out);
bool omnia_web_parse_fs(const char *body, size_t len, omnia_cmd_set_fs_t *out);
bool omnia_web_parse_source(const char *body, size_t len, omnia_cmd_source_t *out);
bool omnia_web_parse_mclk(const char *body, size_t len, bool *on);

/* Имя источника для JSON/UI -> omnia_i2s_source_t. Неизвестное имя -> false. */
bool omnia_web_source_from_name(const char *name, omnia_i2s_source_t *out);
/* omnia_i2s_source_t -> стабильное имя для JSON. */
const char *omnia_web_source_name(omnia_i2s_source_t src);

/* Округление громкости к шагу 0.5 дБ, чтобы слайдер не «дрожал» от float. */
float omnia_web_round_volume_db(float db);

/* --- Неблокируемый снимок состояния радио и привязка LUFS-сессии --- */
#define OMNIA_WEB_LUFS_UNCAL         127
#define OMNIA_WEB_STATE_URL_CAP      256U
#define OMNIA_WEB_STATE_LUFS_URL_CAP 256U

typedef struct {
    char     station_id[32];
    char     url[OMNIA_WEB_STATE_URL_CAP];
    char     requested_url[OMNIA_WEB_STATE_URL_CAP];
    char     lufs_url[OMNIA_WEB_STATE_LUFS_URL_CAP];
    char     state_name[16];
    uint16_t bitrate_kbps;
    uint8_t  bits_per_sample;
    int8_t   lufs_half_db;
} omnia_web_radio_snapshot_t;

void omnia_web_radio_snapshot_init(omnia_web_radio_snapshot_t *snap);
/* Нормализация URL потока (http/https эквивалентны, хост в нижнем регистре,
 * без хвостового '/'). false при пустом/невалидном или не помещающемся URL. */
bool omnia_web_url_key(const char *url, char *out, size_t cap);
bool omnia_web_url_keys_equal(const char *a, const char *b);
/* Возвращает lufs_trim только при активной откалиброванной сессии, чей
 * нормализованный lufs_url совпадает с нормализованным requested_url;
 * иначе возвращает OMNIA_WEB_LUFS_UNCAL (127). */
int8_t omnia_web_radio_lufs_report(bool lufs_session,
                                   bool lufs_calibrated,
                                   int8_t lufs_trim,
                                   const char *lufs_url,
                                   const char *requested_url);
/* Формирует JSON-фрагмент \"radio\":{...,\"lufs\":%d,\"lufs_url\":\"%s\"}.
 * Возвращает длину строки или -1 при ошибке/усечении. */
int omnia_web_format_radio_json(const omnia_web_radio_snapshot_t *snap,
                                char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_WEB_API_H */
