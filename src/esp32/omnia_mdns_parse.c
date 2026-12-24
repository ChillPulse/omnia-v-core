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

/* --- Ответы сервиса _http._tcp (экземпляр «OMNIA V-CORE») -----------------
 * Имя вопроса в ответе — как есть (со смещения 12), экземпляр собирается
 * из метки «OMNIA V-CORE» + указателя на имя вопроса. PTR — общий (без
 * cache-flush), SRV/TXT — уникальные записи экземпляра (0x8001). */

typedef struct {
    uint8_t *out;
    size_t cap;
    size_t len;
    bool ok;
} mdns_writer_t;

static void mdns_put(mdns_writer_t *w, const void *data, size_t len)
{
    if (!w->ok) return;
    if (w->len + len > w->cap) {
        w->ok = false;
        return;
    }
    memcpy(w->out + w->len, data, len);
    w->len += len;
}

static void mdns_put16(mdns_writer_t *w, uint16_t value)
{
    uint8_t b[2];
    wr16(b, value);
    mdns_put(w, b, sizeof(b));
}

static void mdns_put32(mdns_writer_t *w, uint32_t value)
{
    uint8_t b[4];
    wr16(b, (uint16_t)(value >> 16));
    wr16(b + 2, (uint16_t)(value & 0xFFFFU));
    mdns_put(w, b, sizeof(b));
}

/* Метка + указатель на имя вопроса (оно лежит в ответе со смещения 12). */
static void mdns_put_instance(mdns_writer_t *w)
{
    const char *label = OMNIA_MDNS_INSTANCE_LABEL;
    const size_t n = strlen(label);
    const uint8_t len = (uint8_t)n;
    mdns_put(w, &len, 1U);
    mdns_put(w, label, n);
    mdns_put16(w, 0xC000U | 12U);
}

/* Полное имя из строки "omnia.local" -> метки omnia/local/0. */
static void mdns_put_full_name(mdns_writer_t *w, const char *name)
{
    const char *p = name;
    while (p && *p) {
        const char *dot = strchr(p, '.');
        const size_t n = dot ? (size_t)(dot - p) : strlen(p);
        if (n == 0U || n > 63U) {
            w->ok = false;
            return;
        }
        const uint8_t len = (uint8_t)n;
        mdns_put(w, &len, 1U);
        mdns_put(w, p, n);
        p = dot ? dot + 1 : p + n;
    }
    const uint8_t zero = 0U;
    mdns_put(w, &zero, 1U);
}

static void mdns_put_header(mdns_writer_t *w, const uint8_t *query,
                            uint16_t ancount)
{
    mdns_put16(w, rd16(query));        /* id — эхо вопроса */
    mdns_put16(w, 0x8400U);            /* QR=1, AA=1 */
    mdns_put16(w, 0U);                 /* QDCOUNT */
    mdns_put16(w, ancount);            /* ANCOUNT */
    mdns_put16(w, 0U);
    mdns_put16(w, 0U);
}

size_t omnia_mdns_build_service_response(uint8_t *out, size_t cap,
                                         const uint8_t *query, size_t query_off,
                                         size_t query_name_len,
                                         const char *target_name,
                                         uint16_t port, uint32_t ttl_s)
{
    if (!out || !query || !target_name) return 0;
    const uint16_t qtype = rd16(query + query_off + query_name_len);
    const bool want_ptr = (qtype == 12U || qtype == 255U);
    const bool want_srv = (qtype == 33U || qtype == 255U);
    const bool want_txt = (qtype == 16U || qtype == 255U);
    if (!want_ptr && !want_srv && !want_txt) return 0;

    mdns_writer_t w = { .out = out, .cap = cap, .len = 0U, .ok = true };
    const uint16_t ancount = (uint16_t)((want_ptr ? 1U : 0U) +
                                        (want_srv ? 1U : 0U) +
                                        (want_txt ? 1U : 0U));
    mdns_put_header(&w, query, ancount);

    if (want_ptr) {
        mdns_put(&w, query + query_off, query_name_len);   /* _http._tcp.local */
        mdns_put16(&w, 12U);                               /* PTR */
        mdns_put16(&w, 0x0001U);                           /* IN, без flush */
        mdns_put32(&w, ttl_s);
        mdns_put16(&w, (uint16_t)(1U + strlen(OMNIA_MDNS_INSTANCE_LABEL) + 2U));
        mdns_put_instance(&w);
    }
    if (want_srv) {
        mdns_put_instance(&w);
        mdns_put16(&w, 33U);                               /* SRV */
        mdns_put16(&w, 0x8001U);                           /* IN + cache-flush */
        mdns_put32(&w, ttl_s);
        /* RDLENGTH посчитаем после target: пишем в буфер с запасом заголовка. */
        const size_t rdlen_at = w.len;
        mdns_put16(&w, 0U);                                /* заглушка */
        const size_t rd_start = w.len;
        mdns_put16(&w, 0U);                                /* priority */
        mdns_put16(&w, 0U);                                /* weight */
        mdns_put16(&w, port);
        mdns_put_full_name(&w, target_name);
        if (w.ok) {
            const uint16_t rdlen = (uint16_t)(w.len - rd_start);
            wr16(out + rdlen_at, rdlen);
        }
    }
    if (want_txt) {
        static const char path_str[] = "path=/";
        static const char name_str[] = "name=OMNIA V-CORE";
        mdns_put_instance(&w);
        mdns_put16(&w, 16U);                               /* TXT */
        mdns_put16(&w, 0x8001U);
        mdns_put32(&w, ttl_s);
        const size_t rdlen_at = w.len;
        mdns_put16(&w, 0U);                                /* заглушка */
        const size_t rd_start = w.len;
        const uint8_t plen = (uint8_t)(sizeof(path_str) - 1U);
        const uint8_t nlen = (uint8_t)(sizeof(name_str) - 1U);
        mdns_put(&w, &plen, 1U);
        mdns_put(&w, path_str, sizeof(path_str) - 1U);
        mdns_put(&w, &nlen, 1U);
        mdns_put(&w, name_str, sizeof(name_str) - 1U);
        if (w.ok) {
            const uint16_t rdlen = (uint16_t)(w.len - rd_start);
            wr16(out + rdlen_at, rdlen);
        }
    }
    return w.ok ? w.len : 0U;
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
