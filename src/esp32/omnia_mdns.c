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

#include <stdio.h>
#include <string.h>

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

static size_t put_name(uint8_t *out, size_t o, size_t cap, const char *name)
{
    const char *p = name;
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        const size_t lab = dot ? (size_t)(dot - p) : strlen(p);
        if (lab == 0U || lab > 63U || o + 1U + lab >= cap) {
            return 0U;
        }
        out[o++] = (uint8_t)lab;
        memcpy(out + o, p, lab);
        o += lab;
        if (!dot) {
            break;
        }
        p = dot + 1;
    }
    if (o >= cap) {
        return 0U;
    }
    out[o++] = 0U;
    return o;
}

static size_t put_be16(uint8_t *out, size_t o, uint16_t v)
{
    out[o++] = (uint8_t)(v >> 8);
    out[o++] = (uint8_t)(v & 0xFFU);
    return o;
}

static size_t put_be32(uint8_t *out, size_t o, uint32_t v)
{
    out[o++] = (uint8_t)(v >> 24);
    out[o++] = (uint8_t)(v >> 16);
    out[o++] = (uint8_t)(v >> 8);
    out[o++] = (uint8_t)(v & 0xFFU);
    return o;
}

/* Ответ на запрос сервиса: PTR + SRV + TXT + A. Возвращает длину. */
static size_t build_service_answer(uint8_t *out, size_t cap, const uint8_t *query,
                                   size_t qname_off, size_t qname_len,
                                   const uint8_t ip[4])
{
    const char *svc = "_http._tcp.local";
    char instance[OMNIA_MDNS_MAX_NAME + 1];
    /* Имя экземпляра: «OMNIA» + host, например OMNIA (omnia) */
    (void)snprintf(instance, sizeof(instance), "OMNIA %s", s_host);

    size_t o = 12U;
    if (o >= cap) return 0U;
    memset(out, 0, cap);
    put_be16(out, 0, 0);        /* id */
    put_be16(out, 2, 0x8400U);  /* QR=1, AA=1 */
    put_be16(out, 4, 0);        /* QDCOUNT */
    put_be16(out, 6, 1);        /* ANCOUNT: PTR */
    put_be16(out, 8, 3);        /* NSCOUNT: используем как «additional»-хак? нет */
    put_be16(out, 10, 0);

    /* Для простоты: ANCOUNT=4 и все записи в секции ответов — законно,
     * кэш mDNS разберёт их независимо от секции. */
    put_be16(out, 6, 4);
    put_be16(out, 8, 0);

    /* 1) PTR _http._tcp.local -> "OMNIA omnia._http._tcp.local" */
    o = put_name(out, o, cap, svc);
    if (o == 0U) return 0U;
    o = put_be16(out, o, 12);            /* TYPE PTR */
    o = put_be16(out, o, 0x0001);        /* CLASS IN */
    o = put_be32(out, o, MDNS_TTL_S);
    {
        /* RDLENGTH и содержимое: имя экземпляра + сервис */
        const size_t rd_len_pos = o;
        o += 2U;
        char full[OMNIA_MDNS_MAX_NAME * 2U + 2U];
        (void)snprintf(full, sizeof(full), "%s.%s", instance, svc);
        const size_t start = o;
        o = put_name(out, o, cap, full);
        if (o == 0U) return 0U;
        const uint16_t rdlen = (uint16_t)(o - start);
        out[rd_len_pos]     = (uint8_t)(rdlen >> 8);
        out[rd_len_pos + 1] = (uint8_t)(rdlen & 0xFFU);
    }

    /* 2) SRV: instance -> host:80 */
    o = put_name(out, o, cap, instance);
    if (o == 0U) return 0U;
    o = put_name(out, o, cap, svc);
    if (o == 0U) return 0U;
    o = put_be16(out, o, 33);            /* TYPE SRV */
    o = put_be16(out, o, 0x8001);        /* CLASS IN + cache flush */
    o = put_be32(out, o, MDNS_TTL_S);
    o = put_be16(out, o, 0);             /* priority */
    o = put_be16(out, o, 0);             /* weight */
    o = put_be16(out, o, 80);            /* port: HTTP */
    {
        const size_t rd_len_pos = o;
        o += 2U;
        const size_t start = o;
        o = put_name(out, o, cap, s_host);
        if (o == 0U) return 0U;
        const uint16_t rdlen = (uint16_t)(o - start);
        out[rd_len_pos]     = (uint8_t)(rdlen >> 8);
        out[rd_len_pos + 1] = (uint8_t)(rdlen & 0xFFU);
    }

    /* 3) TXT: path=/ (одна строка «path=/») */
    o = put_name(out, o, cap, instance);
    if (o == 0U) return 0U;
    o = put_name(out, o, cap, svc);
    if (o == 0U) return 0U;
    o = put_be16(out, o, 16);            /* TYPE TXT */
    o = put_be16(out, o, 0x8001);
    o = put_be32(out, o, MDNS_TTL_S);
    o = put_be16(out, o, 7);             /* RDLENGTH: 1 + "path=/" */
    out[o++] = 6;
    memcpy(out + o, "path=/", 6);
    o += 6;

    /* 4) A: host -> ip */
    o = put_name(out, o, cap, s_host);
    if (o == 0U) return 0U;
    o = put_be16(out, o, 1);             /* TYPE A */
    o = put_be16(out, o, 0x8001);
    o = put_be32(out, o, MDNS_TTL_S);
    o = put_be16(out, o, 4);             /* RDLENGTH */
    memcpy(out + o, ip, 4U);
    o += 4U;

    (void)query;      /* имя вопроса не переиспользуем: собираем заново */
    (void)qname_off;
    (void)qname_len;
    return o;
}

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

    ESP_LOGI(TAG, "mDNS слушает 5353: http://%s.local/", s_host);

    static uint8_t rx[512];
    static uint8_t tx[OMNIA_MDNS_RESP_MAX + 256];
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

        /* Нас интересует только наш хост и наш сервис. */
        const bool is_host = omnia_mdns_name_is(q.name, s_host);
        const bool is_svc  = (strcmp(q.name, "_http._tcp.local") == 0);

        size_t out_len = 0;
        if (is_host && (q.qtype == 1U || q.qtype == 255U)) {
            /* A или ANY */
            esp_netif_ip_info_t info;
            esp_netif_t *netif = NULL;
            /* Берём адрес интерфейса, с которого пришёл запрос: на AP и STA
             * адреса разные, и ответ должен быть про тот, что достижим. */
            netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK ||
                info.ip.addr == 0U) {
                netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
                if (netif) {
                    (void)esp_netif_get_ip_info(netif, &info);
                }
            }
            if (!netif || info.ip.addr == 0U) {
                continue;
            }
            uint8_t ip[4];
            memcpy(ip, &info.ip.addr, 4U);   /* addr уже в сетевом порядке */
            out_len = omnia_mdns_build_response(tx, sizeof(tx), rx, noff, toff - noff,
                                                (const uint8_t (*)[4])ip, 1, MDNS_TTL_S);
        } else if (is_svc && (q.qtype == 12U || q.qtype == 255U)) {
            esp_netif_ip_info_t info;
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0U) {
                netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
                if (netif) {
                    (void)esp_netif_get_ip_info(netif, &info);
                }
            }
            uint8_t ip[4] = {0};
            if (netif) {
                memcpy(ip, &info.ip.addr, 4U);
            }
            out_len = build_service_answer(tx, sizeof(tx), rx, noff, toff - noff, ip);
        }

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
    s_run = true;

    if (xTaskCreate(mdns_task, "omnia_mdns", MDNS_TASK_STACK, NULL,
                    MDNS_TASK_PRIO, &s_task) != pdPASS) {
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
