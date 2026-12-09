/**
 * @file    omnia_mdns.h
 * @brief   mDNS-имя устройства: http://omnia.local/
 *
 *          Свой минимальный отвечатель (UDP 5353) вместо esp_mdns: в ESP-IDF
 *          v5.3 компонент mdns управляемый (реестр), а нам нужен только A-ответ
 *          и запись _http._tcp. Подробности — в omnia_mdns.c.
 */

#ifndef OMNIA_MDNS_H
#define OMNIA_MDNS_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Запустить отвечатель. host — короткое имя без «.local» (например «omnia»). */
esp_err_t omnia_mdns_start(const char *host);

/* Остановить (идемпотентно). */
void omnia_mdns_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_MDNS_H */
