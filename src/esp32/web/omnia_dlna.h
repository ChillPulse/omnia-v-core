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

/* DLNA сейчас владеет воспроизведением или остаётся выбранным режимом
 * (был Play и ещё не было Stop/переключения на радио). Для /api/state. */
bool omnia_dlna_active(void);

/* Запрошенный URL активного радио — тот самый трек, что выставил DLNA
 * (SetAVTransportURI + Play). Сравнение под замком состояния. */
bool omnia_dlna_is_current(const char *requested_url);

/* Естественный EOF текущего трека DLNA (вызывается из omnia_radio при
 * корректном окончании конечного файла без Auto-Heal): помечает трек
 * завершённым и будит монитор DLNA для промоушена SetNextAVTransportURI
 * или перехода в чистый DLNA_STOPPED. */
void omnia_dlna_notify_track_eof(void);

/* DLNA прямо сейчас воспроизводит или на паузе. */
bool omnia_dlna_is_playing(void);

/* Явное переключение в режим интернет-радио или выбор режима DLNA (Web UI):
 * - enter_mode() мягко останавливает текущее веб-радио (если не играет DLNA) и фиксирует режим DLNA;
 * - yield_to_radio() отпускает DLNA (с мягким стопом, если играл) и возвращает радио. */
void omnia_dlna_enter_mode(void);
void omnia_dlna_yield_to_radio(void);

/* События сетевого интерфейса STA (вызываются из omnia_wifi.c):
 * - после IP_EVENT_STA_GOT_IP переприсоединяем SSDP-группу 239.255.255.250
 *   на активном WIFI_STA_DEF, выставляем IP_MULTICAST_IF и шлём NOTIFY alive;
 * - при IP_EVENT_STA_LOST_IP корректно снимаем STA-членство в SSDP-группе. */
void omnia_dlna_on_sta_got_ip(void);
void omnia_dlna_on_sta_lost_ip(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DLNA_H */
