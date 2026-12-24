/**
 * @file    omnia_dlna.h
 * @brief   Встроенный DLNA MediaRenderer «OMNIA V-CORE»: SSDP-дискавери
 *          (UDP 239.255.255.250:1900) + UPnP-описание и SOAP-сервисы
 *          AVTransport / RenderingControl / ConnectionManager на
 *          существующем HTTP-сервере (порт 80, пути /dlna/...).
 *
 *          Воспроизведение идёт через тот же декодерный конвейер, что и
 *          веб-радио (omnia_radio_play): поток с URI контроллера
 *          (FLAC/MP3/AAC/Opus/Vorbis/WAV) играет в тракт ESP32_I2S,
 *          предыдущий источник останавливается стандартным soft-switch.
 *          DIDL-Lite заголовок трека подставляется как имя станции —
 *          так title/artist попадают в «Сейчас играет» веб-UI.
 *
 *          Все рабочие буферы (тело SOAP, ответы, метаданные треков)
 *          живут в EXT_RAM_BSS_ATTR — контракт памяти CI.
 */

#ifndef OMNIA_DLNA_H
#define OMNIA_DLNA_H

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Зарегистрировать DLNA-маршруты на запущенном httpd и стартовать
 * SSDP-задачу (дискавери + NOTIFY + мониторинг следующего трека).
 * Вызывать из omnia_web_start() после httpd_start(). Ошибка старта
 * SSDP/регистрации не критична для веб-UI — логируется, не фатальна. */
esp_err_t omnia_dlna_start(httpd_handle_t server);

/* DLNA сейчас владеет воспроизведением (был Play, ещё не было Stop и
 * радио не переехало на другую станцию). Для поля net_mode в /api/state. */
bool omnia_dlna_active(void);

/* Запрошенный URL активного радио — тот самый трек, что выставил DLNA
 * (SetAVTransportURI + Play). Сравнение под замком состояния. */
bool omnia_dlna_is_current(const char *requested_url);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DLNA_H */
