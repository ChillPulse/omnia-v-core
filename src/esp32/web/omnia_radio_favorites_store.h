/* SPIFFS persistence for the bounded radio favorites list. */
#ifndef OMNIA_RADIO_FAVORITES_STORE_H
#define OMNIA_RADIO_FAVORITES_STORE_H

#include "esp_err.h"
#include "omnia_radio_favorites.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mount the `storage` SPIFFS partition and load the newest valid slot. */
esp_err_t omnia_radio_favorites_store_init(void);
/* The cached list is immutable to callers; change it with store_save(). */
const omnia_radio_favorites_t *omnia_radio_favorites_store_get(void);
/* Validate and atomically persist a new list before publishing it in RAM. */
esp_err_t omnia_radio_favorites_store_save(const omnia_radio_favorites_t *favorites);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_FAVORITES_STORE_H */
