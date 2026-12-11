/**
 * @file    omnia_wifi_merge.c
 * @brief   Дедупликация и сортировка результатов Wi-Fi скана (чистая логика).
 */

#include "omnia_wifi_merge.h"

#include <string.h>

uint8_t omnia_wifi_scan_merge(const omnia_wifi_scan_raw_t *raw, uint16_t raw_count,
                              omnia_wifi_scan_ap_t *out, uint8_t max)
{
    if (!raw || !out || max == 0U) {
        return 0U;
    }

    uint8_t n = 0U;
    for (uint16_t i = 0; i < raw_count && n < max; ++i) {
        if (raw[i].ssid[0] == '\0') {
            continue;   /* скрытая сеть: выбирать её в списке бессмысленно */
        }
        /* Копируем имя безопасно: вход может прийти из драйвера без NUL. */
        char ssid[OMNIA_WIFI_SSID_LEN + 1];
        strncpy(ssid, raw[i].ssid, OMNIA_WIFI_SSID_LEN);
        ssid[OMNIA_WIFI_SSID_LEN] = '\0';

        bool merged = false;
        for (uint8_t k = 0U; k < n; ++k) {
            if (strcmp(out[k].ssid, ssid) == 0) {
                merged = true;
                /* Оставляем сильнейший RSSI вместе с его каналом и защитой:
                 * пользователь подключится именно к этому BSSID. */
                if (raw[i].rssi > out[k].rssi) {
                    out[k].rssi     = raw[i].rssi;
                    out[k].channel  = raw[i].channel;
                    out[k].authmode = raw[i].authmode;
                    out[k].secure   = (raw[i].authmode != 0U) ? 1U : 0U;
                    memcpy(out[k].bssid, raw[i].bssid, sizeof(out[k].bssid));
                }
                break;
            }
        }
        if (merged) {
            continue;
        }

        omnia_wifi_scan_ap_t *a = &out[n];
        memset(a, 0, sizeof(*a));
        memcpy(a->ssid, ssid, sizeof(ssid));
        a->rssi     = raw[i].rssi;
        a->channel  = raw[i].channel;
        a->authmode = raw[i].authmode;
        a->secure   = (raw[i].authmode != 0U) ? 1U : 0U;
        memcpy(a->bssid, raw[i].bssid, sizeof(a->bssid));
        n++;
    }

    /* Сортировка вставками по убыванию уровня. */
    for (uint8_t i = 1U; i < n; ++i) {
        const omnia_wifi_scan_ap_t key = out[i];
        int j = (int)i - 1;
        while (j >= 0 && out[j].rssi < key.rssi) {
            out[j + 1] = out[j];
            --j;
        }
        out[j + 1] = key;
    }
    return n;
}
