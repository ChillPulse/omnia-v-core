/**
 * @file    omnia_web.h
 * @brief   HTTP-сервер управления OMNIA (esp_http_server).
 *
 *          Истина о состоянии — OMNIA_EVT_STATUS от AT32 (см.
 *          docs/WEB_UI_ARCHITECTURE_RU.md). Веб-слой только шлёт команды и
 *          отдаёт последний статус; никакого «оптимистичного» UI.
 */

#ifndef OMNIA_WEB_H
#define OMNIA_WEB_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Заголовок, который обязана прислать любая изменяющая запрос: защита от CSRF
 * из браузера на другом сайте. Значение фиксированное: "1". */
#define OMNIA_WEB_CSRF_HEADER   "X-OMNIA"
#define OMNIA_WEB_CSRF_VALUE    "1"

/* Поднять HTTP-сервер (порт 80) и зарегистрировать все эндпоинты.
 * Вызывать после omnia_wifi_start(): адрес берётся из активного интерфейса. */
esp_err_t omnia_web_start(void);

/* Остановить сервер (для сценария «переключение Wi-Fi»). */
void omnia_web_stop(void);

/* Полный JSON состояния — один и тот же для GET /api/state и для WebSocket. */
esp_err_t omnia_web_build_state(char *out, size_t cap);

/* Запрошенная яркость экрана (0..100 %) и признак того, что она уже применена
 * к ШИМ. Значение живёт в RAM + NVS, поэтому ползунок в Web-UI не отпрыгивает
 * назад, даже когда дисплей ещё не подключён (applied == false). */
uint8_t omnia_web_backlight_target(void);
bool omnia_web_backlight_applied(void);

/* Автозапуск при включении (Этап 2.1): переключатель «Автозапуск» (NVS
 * omnia_cfg/autoplay, дефолт ON) и последний активный источник (last_src).
 * main.c при подаче питания возвращает тракт и возобновляет эфир. */
bool omnia_web_autoplay_enabled(void);
void omnia_web_set_autoplay(bool on);

/* Последняя пользовательская громкость из NVS (omnia_cfg/vol_db, десятые дБ).
 * Без сохранённого значения — безопасный старт -30 дБ (дефолт AT32).
 * app_main() восстанавливает её и отправляет на AT32 ДО автозапуска. */
float omnia_web_volume_db(void);
/* Дебаунс-сохранение громкости ползунка: запись в NVS через 1.5 с после
 * ПОСЛЕДНЕГО движения слайдера (окно перезапускается, flash не изнашивается). */
void  omnia_web_save_volume_db(float vol_db);
uint8_t omnia_web_last_source(void);
void omnia_web_save_last_source(uint8_t src);

/* Сетевой буфер радио (NVS omnia_cfg/radio_buf_ms): 600 / 1500 (дефолт) / 2500 мс.
 * Вызывать только со стека во внутренней SRAM (app_main / httpd). */
uint16_t omnia_web_radio_buffer_ms(void);
esp_err_t omnia_web_set_radio_buffer_ms(uint16_t ms);

/* Разрешён ли Origin для WebSocket: свой адрес (IP, omnia.local, mDNS-имя)
 * либо localhost. Чужие origin отбиваются — это CSRF-защита WS-канала. */
bool omnia_web_origin_allowed(const char *origin);

/* Подмена источника состояния для хостовых тестов; в прошивке — NULL. */
typedef struct {
    esp_err_t (*status_json)(char *out, size_t cap);
    esp_err_t (*apply_cmd)(uint8_t cmd, const void *payload, size_t len, uint32_t timeout_ms);
    esp_err_t (*tone)(bool on, float hz, float dbfs, uint8_t seconds);
} omnia_web_hooks_t;

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_WEB_H */
