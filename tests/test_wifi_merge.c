/* Слияние результатов Wi-Fi скана: репитер и роутер с одним SSID. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "omnia_wifi_merge.h"

static omnia_wifi_scan_raw_t mk(const char *ssid, int8_t rssi, uint8_t ch, uint8_t auth)
{
    omnia_wifi_scan_raw_t r;
    memset(&r, 0, sizeof(r));
    strncpy(r.ssid, ssid, sizeof(r.ssid) - 1);
    r.rssi = rssi;
    r.channel = ch;
    r.authmode = auth;
    return r;
}

static const omnia_wifi_scan_ap_t *find(const omnia_wifi_scan_ap_t *a, uint8_t n, const char *ssid)
{
    for (uint8_t i = 0; i < n; ++i) {
        if (strcmp(a[i].ssid, ssid) == 0) return &a[i];
    }
    return NULL;
}

int main(void)
{
    omnia_wifi_scan_ap_t out[OMNIA_WIFI_SSID_LEN];
    uint8_t n;

    /* 1. РЕАЛЬНЫЙ КЕЙС: роутер (канал 8, -62) + репитер (канал 1, -71).
     * Должна остаться ОДНА строка с сильнейшим уровнем и его каналом. */
    const omnia_wifi_scan_raw_t with_repeater[] = {
        mk("KNOPKA 2,4GHZ", -62, 8, 3),   /* роутер */
        mk("KNOPKA 2,4GHZ", -71, 1, 3),   /* репитер, слабее */
        mk("TP-LINK_4F2A",  -74, 11, 3),
    };
    n = omnia_wifi_scan_merge(with_repeater, 3, out, 20);
    assert(n == 2);
    const omnia_wifi_scan_ap_t *k = find(out, n, "KNOPKA 2,4GHZ");
    assert(k != NULL);
    assert(k->rssi == -62);
    assert(k->channel == 8);
    printf("[OK] роутер+репитер: одна строка, RSSI %d, канал %u\n", k->rssi, k->channel);

    /* 2. Сильнее оказался репитер — берём ЕГО канал и защиту. */
    const omnia_wifi_scan_raw_t rep_strong[] = {
        mk("Home", -80, 6, 3),
        mk("Home", -45, 11, 3),
    };
    n = omnia_wifi_scan_merge(rep_strong, 2, out, 20);
    assert(n == 1);
    assert(out[0].rssi == -45);
    assert(out[0].channel == 11);
    printf("[OK] сильнейший BSSID задаёт канал: %u\n", out[0].channel);

    omnia_wifi_scan_raw_t ap_choices[2] = { mk("Home", -80, 6, 3), mk("Home", -45, 11, 3) };
    const uint8_t weak_bssid[6] = {0, 1, 2, 3, 4, 5};
    const uint8_t strong_bssid[6] = {6, 7, 8, 9, 10, 11};
    memcpy(ap_choices[0].bssid, weak_bssid, sizeof(weak_bssid));
    memcpy(ap_choices[1].bssid, strong_bssid, sizeof(strong_bssid));
    n = omnia_wifi_scan_merge(ap_choices, 2, out, 20);
    assert(n == 1 && memcmp(out[0].bssid, strong_bssid, sizeof(strong_bssid)) == 0);
    puts("[OK] при дедупликации сохранён BSSID сильнейшей точки");

    /* 3. Порядок: сильные сети первыми. */
    const omnia_wifi_scan_raw_t mixed[] = {
        mk("Weak",   -88, 1, 3),
        mk("Strong", -40, 6, 3),
        mk("Mid",    -65, 11, 3),
    };
    n = omnia_wifi_scan_merge(mixed, 3, out, 20);
    assert(n == 3);
    assert(strcmp(out[0].ssid, "Strong") == 0);
    assert(strcmp(out[1].ssid, "Mid") == 0);
    assert(strcmp(out[2].ssid, "Weak") == 0);
    printf("[OK] сортировка по уровню: %s > %s > %s\n", out[0].ssid, out[1].ssid, out[2].ssid);

    /* 4. Скрытые сети (пустой SSID) отбрасываются. */
    const omnia_wifi_scan_raw_t hidden[] = {
        mk("", -30, 6, 3),
        mk("Visible", -70, 6, 3),
    };
    n = omnia_wifi_scan_merge(hidden, 2, out, 20);
    assert(n == 1);
    assert(strcmp(out[0].ssid, "Visible") == 0);
    printf("[OK] скрытая сеть отброшена\n");

    /* 5. Открытая сеть помечается secure=false. */
    const omnia_wifi_scan_raw_t open_net[] = {
        mk("Guest", -90, 1, 0),   /* authmode 0 = OPEN */
    };
    n = omnia_wifi_scan_merge(open_net, 1, out, 20);
    assert(n == 1);
    assert(out[0].secure == 0);
    printf("[OK] открытая сеть: secure=0\n");

    /* 6. Переполнение max не рвёт массив. */
    const omnia_wifi_scan_raw_t many[] = {
        mk("A", -50, 1, 3), mk("B", -51, 1, 3), mk("C", -52, 1, 3), mk("D", -53, 1, 3),
    };
    n = omnia_wifi_scan_merge(many, 4, out, 2);
    assert(n == 2);
    printf("[OK] max=2: вернулось %u\n", n);

    /* 7. Защита от мусора. */
    assert(omnia_wifi_scan_merge(NULL, 5, out, 20) == 0);
    assert(omnia_wifi_scan_merge(many, 4, NULL, 20) == 0);
    assert(omnia_wifi_scan_merge(many, 0, out, 20) == 0);
    printf("[OK] NULL/пустой вход -> 0\n");

    /* 8. Длинный SSID ровно 32 байта копируется целиком. */
    const char *long_ssid = "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345";  /* 32 */
    assert(strlen(long_ssid) == 32);
    const omnia_wifi_scan_raw_t lng[] = { mk(long_ssid, -60, 6, 3) };
    n = omnia_wifi_scan_merge(lng, 1, out, 20);
    assert(n == 1);
    assert(strcmp(out[0].ssid, long_ssid) == 0);
    printf("[OK] SSID 32 байта сохранён целиком\n");

    printf("=== ВСЕ ТЕСТЫ СЛИЯНИЯ СКАНА ПРОЙДЕНЫ ===\n");
    return 0;
}
