#ifndef OMNIA_RADIO_H
#define OMNIA_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "omnia_esp32.h"
#include "omnia_radio_parser.h"

typedef enum {
    OMNIA_RADIO_STOPPED = 0,
    OMNIA_RADIO_CONNECTING,
    OMNIA_RADIO_BUFFERING,
    OMNIA_RADIO_PLAYING,
    OMNIA_RADIO_PAUSED,
    OMNIA_RADIO_ERROR
} omnia_radio_state_t;

typedef struct {
    omnia_radio_state_t state;
    char station[OMNIA_RADIO_STATION_CAP];
    char title[OMNIA_RADIO_TITLE_CAP];
    char error[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
    char codec[8];
    char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP];
    uint16_t bitrate_kbps;
    uint32_t sample_rate_hz;
} omnia_radio_status_t;

esp_err_t omnia_radio_init(omnia_static_pools_t *pools);
esp_err_t omnia_radio_play(const char *url, const char *station);
esp_err_t omnia_radio_set_paused(bool paused);
void omnia_radio_stop(void);
void omnia_radio_get_status(omnia_radio_status_t *out);
esp_err_t omnia_radio_save_custom(const char *url, const char *station);
void omnia_radio_get_custom(char *url, size_t url_cap, char *station, size_t station_cap);

#endif
