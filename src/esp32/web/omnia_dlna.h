#ifndef OMNIA_DLNA_H
#define OMNIA_DLNA_H

/* DLNA DMR «OMNIA V-CORE» — ESP-часть (раздел 5.4a).
 *
 * Инварианты:
 *  - обработчики SOAP (omnia_dlna_http.c) НЕ вызывают omnia_radio_* и
 *    omnia_at32_* и НЕ ждут мьютексов: только постановка в очередь и чтение
 *    кэша статуса с нулевым таймаутом;
 *  - команды выполняет фоновая задача omnia_dlna (радио и громкость — только там);
 *  - задача существует только при dlna_en = 1 и удаляется при выключении. */

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "omnia_dlna_proto.h"

/* Инициализация: NVS-флаги, подписка на IP-события, запуск задачи при dlna_en = 1.
 * Вызывать после Wi-Fi и цикла событий по умолчанию (из omnia_web_start). */
esp_err_t omnia_dlna_init(void);

void omnia_dlna_get_flags(omnia_dlna_flags_t *out);
/* key: dlna_en / next_en / takeover_en / vol_en. Пишет NVS (dlna_cfg), применяет
 * на лету: dlna_en = 1 запускает задачу и SSDP, 0 — останавливает и закрывает 1900. */
esp_err_t omnia_dlna_set_flag(const char *key, bool on);

/* Выбран ли в UI источник «DLNA» (RAM, сбрасывается при загрузке). */
bool omnia_dlna_source_active(void);
esp_err_t omnia_dlna_set_source_active(bool on);

/* Личность устройства: uuid и IP STA для LOCATION/description. */
void omnia_dlna_get_identity(char *uuid, size_t uuid_cap, char *ip, size_t ip_cap);

/* Хук из радио-задачи после естественного EOF конечного трека. Не блокирует. */
void omnia_dlna_notify_natural_eof(void);

/* Неблокирующие постановки для SOAP. false = очередь занята (ответ 503). */
bool omnia_dlna_post_uri(const char *uri, const char *title, bool next);
/* То же с отдельным исполнителем из DIDL-Lite (artist может быть NULL). */
bool omnia_dlna_post_uri_meta(const char *uri, const char *title,
                              const char *artist, bool next);
bool omnia_dlna_post_op(omnia_dlna_op_t op);
bool omnia_dlna_post_volume(int volume);
bool omnia_dlna_post_mute(bool mute);
/* Оптимистичная кэш-громкость для немедленных GetVolume/GetMute с телефона:
 * значение видно в снимке сразу (окно удержания ~800 мс, пока задача DLNA
 * подтверждает команду AT32); не подтвердилось — откат к подтверждённому. */
bool omnia_dlna_optimistic_volume(int volume);
bool omnia_dlna_optimistic_mute(bool mute);
/* Атомарная копия кэша статуса. false = мьютекс занят; out не меняется,
 * вызывающий может ответить своей предыдущей копией (без 503 для опросов). */
bool omnia_dlna_status_copy(omnia_dlna_status_t *out);

#endif /* OMNIA_DLNA_H */
