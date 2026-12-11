/**
 * @file    omnia_ws.h
 * @brief   WebSocket-канал состояния OMNIA поверх esp_http_server.
 *
 *          Схема (см. docs/WEB_UI_ARCHITECTURE_RU.md, раздел 2):
 *           - браузер открывает /ws; сервер сразу шлёт полный JSON состояния
 *             (тот же, что отдаёт GET /api/state), дальше — при каждом
 *             изменении: статус AT32 приходит ~1 Гц, плюс внеочередные
 *             обновления после действий пользователя;
 *           - команды идут обычным HTTP POST (CSRF-заголовок X-OMNIA
 *             остаётся), а результат прилетает уже по WS — HTTP-фолбэк
 *             GET /api/state остаётся для браузеров без WS;
 *           - WS-кадры шлёт ТОЛЬКО задача HTTP-сервера (httpd_queue_work), а
 *             UART-поток и httpd-обработчики лишь ставят «грязный» флаг.
 *             httpd_ws_send_frame_async() не потокобезопасен, поэтому прямо из
 *             at32_bridge его дёргать нельзя.
 */

#ifndef OMNIA_WS_H
#define OMNIA_WS_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Путь WebSocket-эндпоинта (регистрируется в omnia_web.c). */
#define OMNIA_WS_URI  "/ws"

/* Сколько клиентов держим одновременно (HTTP-сервер: max_open_sockets-1). */
#define OMNIA_WS_MAX_CLIENTS 3

/* Привязать сервер. Вызывать сразу после httpd_start(), до первого кадра. */
void omnia_ws_bind(httpd_handle_t server);

/* Обработчик эндпоинта OMNIA_WS_URI (httpd_uri_t.is_websocket = true). */
esp_err_t omnia_ws_handler(httpd_req_t *req);

/* «Состояние изменилось»: безопасно вызывать из любой задачи (UART, httpd,
 * таймер). Только взводит флаг и, если нужно, ставит задачу отправки в
 * очередь httpd — никаких сокетов в чужом потоке. */
void omnia_ws_notify(void);

/* Есть ли хотя бы один живой WS-клиент: пока он есть, UI не нужно поллить
 * /api/state по HTTP. */
bool omnia_ws_has_clients(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_WS_H */
