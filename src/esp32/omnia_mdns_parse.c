/**
 * @file    omnia_mdns_parse.c
 * @brief   Чистая логика mDNS: разбор вопроса и сборка ответа (RFC 6762).
 */

#include "omnia_mdns_parse.h"

#include <string.h>

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

bool omnia_mdns_parse_query(const uint8_t *buf, size_t len, omnia_mdns_query_t *out,
                            size_t *qname_off, size_t *qtype_off, size_t *qclass_off)
{
    if (!buf || !out || len < 12U) {
        return false;
    }

    const uint16_t flags   = rd16(buf + 2);
    const uint16_t qdcount = rd16(buf + 4);
    out->is_request = ((flags & 0x8000U) == 0U);
    if (!out->is_request || qdcount != 1U) {
        return false;   /* отвечаем только на одиночный вопрос */
    }

    size_t o = 12U;
    size_t n = 0U;
    out->name[0] = '\0';

    /* Имя — последовательность меток: длина (1 байт) + содержимое, конец — 0. */
    while (o < len) {
        const uint8_t lab = buf[o];
        if (lab == 0U) {
            ++o;
            break;
        }
        if ((lab & 0xC0U) != 0U) {
            return false;   /* сжатие по указателю в вопросе недопустимо */
        }
        if (o + 1U + lab > len) {
            return false;
        }
        if (n != 0U) {
            if (n + 1U >= sizeof(out->name)) {
                return false;
            }
            out->name[n++] = '.';
        }
        if (n + lab >= sizeof(out->name)) {
            return false;
        }
        for (uint8_t i = 0U; i < lab; ++i) {
            char c = (char)buf[o + 1U + i];
            /* RFC 6762: сравнение имён регистронезависимо для ASCII. */
            if (c >= 'A' && c <= 'Z') {
                c = (char)(c - 'A' + 'a');
            }
            out->name[n++] = c;
        }
        o += 1U + lab;
    }
    out->name[n] = '\0';

    if (n == 0U || o + 4U > len) {
        return false;
    }

    if (qname_off) {
        *qname_off  = 12U;
    }
    if (qtype_off) {
        *qtype_off  = o;
    }
    if (qclass_off) {
        *qclass_off = o + 2U;
    }
    out->qtype = rd16(buf + o);
    return true;
}

size_t omnia_mdns_build_response(uint8_t *out, size_t cap,
                                 const uint8_t *query, size_t query_off, size_t query_name_len,
                                 const uint8_t ips[][4], size_t ip_count,
                                 uint32_t ttl_s)
{
    if (!out || !query || ip_count > OMNIA_MDNS_MAX_ADDR) {
        return 0;
    }
    /* 12 (заголовок) + имя + 4 (тип/класс) + по 16 байт на запись A */
    const size_t need = 12U + query_name_len + 4U + ip_count * 16U;
    if (need > cap) {
        return 0;
    }

    memset(out, 0, need);

    const uint16_t id = rd16(query);   /* mDNS: id обычно 0, но эхо допустимо */
    wr16(out + 0, id);
    /* QR=1, AA=1 (мы авторитетны для своего имени) */
    wr16(out + 2, 0x8400U);
    wr16(out + 4, 0U);                  /* QDCOUNT: в ответе вопрос не дублируем */
    wr16(out + 6, (uint16_t)ip_count);  /* ANCOUNT */
    wr16(out + 8, 0U);
    wr16(out + 10, 0U);

    size_t o = 12U;
    memcpy(out + o, query + query_off, query_name_len);
    o += query_name_len;

    for (size_t i = 0; i < ip_count; ++i) {
        /* Указатель на имя вопроса в начале ответа: 0xC000 | 12 */
        wr16(out + o, 0xC000U | (uint16_t)query_off);
        o += 2U;
        wr16(out + o, 1U);              /* TYPE = A */
        o += 2U;
        /* CLASS = IN + cache-flush (0x8000): адрес наш, кэш обновить. */
        wr16(out + o, 0x8001U);
        o += 2U;
        /* TTL: 120 с — компромисс между свежестью и трафиком. */
        wr16(out + o, (uint16_t)(ttl_s >> 16));
        o += 2U;
        wr16(out + o, (uint16_t)(ttl_s & 0xFFFFU));
        o += 2U;
        wr16(out + o, 4U);              /* RDLENGTH */
        o += 2U;
        memcpy(out + o, ips[i], 4U);
        o += 4U;
    }
    return o;
}

bool omnia_mdns_name_is(const char *name, const char *want)
{
    if (!name || !want) {
        return false;
    }
    size_t i = 0U;
    for (; name[i] != '\0' && want[i] != '\0'; ++i) {
        char a = name[i];
        char b = want[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return name[i] == '\0' && want[i] == '\0';
}
