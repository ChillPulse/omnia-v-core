/**
 * @file    omnia_mdns_parse.h
 * @brief   Разбор mDNS-запроса — чистая логика, без сокетов и IDF.
 *
 *          Зачем свой mDNS, а не esp_mdns: в ESP-IDF v5.3 компонент `mdns` не
 *          входит в поставку, он управляемый (espressif/mdns из реестра).
 *          Подключение требует idf_component.yml, а для PlatformIO — ещё и
 *          сетевой доступ к реестру. Мы только что стабилизировали обе сборки,
 *          и тащить сетевую зависимость ради одного имени `omnia.local` —
 *          плохой размен. Нужен минимум: отвечать на A-запросы по имени.
 *
 *          Всё, что можно проверить без железа (сборка/разбор пакета),
 *          вынесено сюда и покрыто host-тестами.
 */

#ifndef OMNIA_MDNS_PARSE_H
#define OMNIA_MDNS_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_MDNS_PORT          5353U
#define OMNIA_MDNS_MAX_NAME      64U
/* Ответ: заголовок 12 + имя (метки) + по 16 байт на адрес (TTL + 4 байта IP). */
#define OMNIA_MDNS_MAX_ADDR      4U
#define OMNIA_MDNS_RESP_MAX      (12U + OMNIA_MDNS_MAX_NAME + 2U + \
                                  OMNIA_MDNS_MAX_ADDR * 16U)

typedef struct {
    bool     is_request;        /* QR = 0 */
    uint16_t qtype;             /* A = 1, PTR = 12, ANY = 255 */
    char     name[OMNIA_MDNS_MAX_NAME + 1];  /* в нижнем регистре, без точки */
} omnia_mdns_query_t;

/**
 * Разобрать пакет. Возвращает false, если:
 *  - пакет короче заголовка;
 *  - QDCOUNT != 1 (мультивопросные пакеты нам не нужны);
 *  - имя вылезает за границы буфера или длиннее OMNIA_MDNS_MAX_NAME;
 *  - используется сжатие по указателю (в вопросах его не бывает).
 *
 * `qname_off` — смещение начала имени в пакете (нужно для сборки ответа),
 * `qtype_off`/`qclass_off` — смещения полей вопроса.
 */
bool omnia_mdns_parse_query(const uint8_t *buf, size_t len, omnia_mdns_query_t *out,
                            size_t *qname_off, size_t *qtype_off, size_t *qclass_off);

/**
 * Собрать ответ-запрос (response) с записями A.
 * @param query_off  смещение имени вопроса в ЗАПРОСЕ (копируется как есть)
 * @param ips        до OMNIA_MDNS_MAX_ADDR адресов по 4 байта
 * @return длина ответа или 0, если не помещается в cap.
 */
size_t omnia_mdns_build_response(uint8_t *out, size_t cap,
                                 const uint8_t *query, size_t query_off, size_t query_name_len,
                                 const uint8_t ips[][4], size_t ip_count,
                                 uint32_t ttl_s);

/* Сравнение имени с «omnia» (без учёта регистра, без хвостовой точки). */
bool omnia_mdns_name_is(const char *name, const char *want);

/* Видимое имя сервиса _http._tcp: экземпляр «OMNIA V-CORE»
 * (метка DNS с пробелом — обычное дело для mDNS-инстансов). Технический
 * хост при этом остаётся omnia.local (SRV target). */
#define OMNIA_MDNS_HTTP_SERVICE   "_http._tcp.local"
#define OMNIA_MDNS_INSTANCE_LABEL "OMNIA V-CORE"

/**
 * Собрать ответ на PTR/SRV/TXT/ANY по «_http._tcp.local»:
 * PTR -> экземпляр «OMNIA V-CORE», SRV -> порт 80 и target_name
 * (например "omnia.local"), TXT -> path=/ + name=OMNIA V-CORE.
 * Тип вопроса читается из самого запроса (query_off+query_name_len).
 * @return длина ответа или 0, если не помещается в cap / тип не наш.
 */
size_t omnia_mdns_build_service_response(uint8_t *out, size_t cap,
                                         const uint8_t *query, size_t query_off,
                                         size_t query_name_len,
                                         const char *target_name,
                                         uint16_t port, uint32_t ttl_s);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_MDNS_PARSE_H */
