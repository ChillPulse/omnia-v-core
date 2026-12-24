/**
 * @file    omnia_mdns.c
 * @brief   Минимальный mDNS-отвечатель: omnia.local -> IP устройства.
 *
 *          Почему свой, а не esp_mdns: в ESP-IDF v5.3 компонент `mdns` не
 *          входит в поставку (он управляемый, espressif/mdns из реестра).
 *          Подключение требует idf_component.yml, а PlatformIO — ещё и сетевого
 *          доступа к реестру. Ради одного имени это плохой размен: обе сборки
 *          только что стабилизированы.
 *
 *          Что делаем (RFC 6762, минимум):
 *            - слушаем UDP 5353 (с SO_REUSEADDR, чтобы делить порт с системой);
 *            - отвечаем на A-запросы по имени «omnia.local»;
 *            - отвечаем и на PTR/SRV/TXT запросы _http._tcp.local — иначе
 *              сканеры сети не показывают устройство как веб-сервис.
 *
 *          Чего НЕ делаем осознанно: кэш ответов, probe/announce при смене IP,
 *          IPv6 (AAAA). Для домашней сети этого достаточно, а сложности —
 *          на потом.
 */

#include "omnia_mdns.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <unistd.h>   /* close() */

#include "omnia_mdns_parse.h"

static const char *TAG = "omnia_mdns";

#define MDNS_TTL_S          120U
#define MDNS_TASK_STACK     4096U
#define MDNS_TASK_PRIO      3U

static TaskHandle_t s_task;
static volatile bool s_run;
static char s_host[OMNIA_MDNS_MAX_NAME + 1];   /* полное имя: omnia.local */

/* --- Сборка ответа на PTR/SRV/TXT (_http._tcp.local) -----------------------
 * Эти записи нужны сканерам сети (Bonsoir, avahi-browse), чтобы видеть
 * устройство как веб-сервис. Без них omnia.local всё равно резолвится, но в
 * списке «веб-устройства в сети» его не будет. */




/* --- Задача-отвечатель ---------------------------------------------------- */

static void mdns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket: %d", errno);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(OMNIA_MDNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind 5353: %d (mDNS выключен)", errno);
        close(sock);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "mDNS слушает 5353: http://%s/", s_host);

    static EXT_RAM_BSS_ATTR uint8_t rx[512];
    static EXT_RAM_BSS_ATTR uint8_t tx[OMNIA_MDNS_RESP_MAX + 256];
    while (s_run) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        const int n = (int)recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        omnia_mdns_query_t q;
        size_t noff = 0, toff = 0, coff = 0;
        if (!omnia_mdns_parse_query(rx, (size_t)n, &q, &noff, &toff, &coff)) {
            continue;
        }

        /* Два семейства ответов:
         *  - A/ANY по техническому имени omnia.local (http://omnia.local);
         *  - PTR/SRV/TXT «OMNIA V-CORE._http._tcp.local» (порт 80) — так
         *    сканеры сети (Bonsoir/avahi) показывают устройство видимым
         *    именем OMNIA V-CORE, а не omnia. Технический хост не меняется. */
        const bool is_host_a = omnia_mdns_name_is(q.name, s_host) &&
                               (q.qtype == 1U || q.qtype == 255U);
        const bool is_service = omnia_mdns_name_is(q.name, OMNIA_MDNS_HTTP_SERVICE) &&
                                (q.qtype == 12U || q.qtype == 16U ||
                                 q.qtype == 33U || q.qtype == 255U);
        if (!is_host_a && !is_service) {
            continue;
        }

        /* Адрес берём с интерфейса, достижимого для спрашивающего:
         * в APSTA у STA и AP адреса разные. Приоритет — STA (домашняя сеть). */
        esp_netif_ip_info_t info = {0};
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0U) {
            netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
            if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK) {
                continue;
            }
        }
        if (info.ip.addr == 0U) {
            continue;
        }
        uint8_t ip[4];
        memcpy(ip, &info.ip.addr, 4U);   /* addr уже в сетевом порядке */
        const size_t out_len = is_service
            ? omnia_mdns_build_service_response(tx, sizeof(tx), rx, noff,
                                                toff - noff, s_host, 80U,
                                                MDNS_TTL_S)
            : omnia_mdns_build_response(tx, sizeof(tx), rx, noff, toff - noff,
                                        (const uint8_t (*)[4])ip, 1, MDNS_TTL_S);
        if (out_len == 0U) {
            continue;
        }
        /* Ответ — multicast на 224.0.0.251:5353, как требует RFC 6762. */
        struct sockaddr_in to = from;
        to.sin_port        = htons(OMNIA_MDNS_PORT);
        to.sin_addr.s_addr = htonl(0xE00000FBU);   /* 224.0.0.251 */
        (void)sendto(sock, tx, out_len, 0, (struct sockaddr *)&to, sizeof(to));
        ESP_LOGD(TAG, "ответ на «%s» qtype=%u: %u байт",
                 q.name, (unsigned)q.qtype, (unsigned)out_len);
    }

    close(sock);
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t omnia_mdns_start(const char *host)
{
    if (s_task) {
        return ESP_OK;   /* уже работает */
    }
    if (!host || host[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    strncpy(s_host, host, sizeof(s_host) - 1U);
    s_host[sizeof(s_host) - 1U] = '\0';
    /* s_host хранит ПОЛНОЕ имя («omnia.local»): по нему сравниваются
     * вопросы A-запросов, и оно же — SRV-target «OMNIA V-CORE._http._tcp». */
    {
        const size_t host_len = strlen(s_host);
        const bool has_local = host_len >= 6U &&
            strcmp(s_host + host_len - 6U, ".local") == 0;
        if (!has_local && host_len + 6U < sizeof(s_host)) {
            memcpy(s_host + host_len, ".local", 7U);   /* включая NUL */
        }
    }
    s_run = true;

    static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t s_mdns_stack[MDNS_TASK_STACK];
    static StaticTask_t s_mdns_tcb;
    s_task = xTaskCreateStatic(mdns_task, "omnia_mdns",
                               sizeof(s_mdns_stack) / sizeof(StackType_t),
                               NULL, MDNS_TASK_PRIO, s_mdns_stack, &s_mdns_tcb);
    if (!s_task) {
        s_run = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void omnia_mdns_stop(void)
{
    s_run = false;
    /* Задача завершится сама по таймауту recvfrom (SO_RCVTIMEO не ставим —
     * вместо этого цикл проверяет s_run после каждого пакета; для остановки
     * при выключении Wi-Fi этого достаточно). */
}
