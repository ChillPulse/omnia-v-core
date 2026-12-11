/**
 * @file    omnia_wifi_merge.h
 * @brief   Слияние результатов скана: дедупликация SSID повторителей.
 *
 *          Чистая логика без IDF — чтобы поведение можно было проверить на
 *          хосте (tests/test_wifi_merge.c), а не только на железе.
 */

#ifndef OMNIA_WIFI_MERGE_H
#define OMNIA_WIFI_MERGE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_WIFI_SSID_LEN 32

typedef struct {
    char    ssid[OMNIA_WIFI_SSID_LEN + 1];
    int8_t  rssi;
    uint8_t channel;
    uint8_t authmode;
    uint8_t bssid[6];
} omnia_wifi_scan_raw_t;

typedef struct {
    char    ssid[OMNIA_WIFI_SSID_LEN + 1];
    int8_t  rssi;
    uint8_t channel;
    uint8_t authmode;
    uint8_t secure;
    uint8_t bssid[6];
} omnia_wifi_scan_ap_t;

/**
 * Слить результаты скана в список для UI.
 *
 * - отбрасывает пустые SSID (скрытые сети);
 * - объединяет одинаковые SSID (роутер + репитер): остаётся ЗАПИСЬ С
 *   СИЛЬНЕЙШИМ RSSI, вместе с её каналом и защитой;
 * - сортирует по RSSI (сильные первыми).
 *
 * @return число записей в out (не больше max).
 */
uint8_t omnia_wifi_scan_merge(const omnia_wifi_scan_raw_t *raw, uint16_t raw_count,
                              omnia_wifi_scan_ap_t *out, uint8_t max);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_WIFI_MERGE_H */
