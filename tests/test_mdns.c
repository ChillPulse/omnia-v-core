/* mDNS: разбор вопроса и сборка ответа — на реальных байтах пакета. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "omnia_mdns_parse.h"

/* Запрос, который шлёт macOS: "omnia.local" A? */
static const uint8_t QUERY[] = {
    0x00, 0x00,             /* id */
    0x00, 0x00,             /* flags: запрос */
    0x00, 0x01,             /* QDCOUNT = 1 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x05, 'o','m','n','i','a',
    0x05, 'l','o','c','a','l',
    0x00,                   /* конец имени */
    0x00, 0x01,             /* QTYPE = A */
    0x00, 0x01,             /* QCLASS = IN */
};

int main(void)
{
    omnia_mdns_query_t q;
    size_t noff = 0, toff = 0, coff = 0;

    /* 1. Разбор запроса */
    assert(omnia_mdns_parse_query(QUERY, sizeof QUERY, &q, &noff, &toff, &coff));
    assert(q.is_request);
    assert(q.qtype == 1);
    assert(strcmp(q.name, "omnia.local") == 0);
    assert(noff == 12);
    printf("[OK] запрос разобран: name='%s' qtype=%u\n", q.name, q.qtype);

    /* 2. Регистр не важен (RFC 6762) */
    assert(omnia_mdns_name_is(q.name, "OMNIA.local"));
    assert(omnia_mdns_name_is(q.name, "omnia.local"));
    assert(!omnia_mdns_name_is(q.name, "omnia.localx"));
    assert(!omnia_mdns_name_is(q.name, "omnia"));
    printf("[OK] сравнение имён регистронезависимо\n");

    uint8_t resp[OMNIA_MDNS_RESP_MAX];
    const uint8_t ip[1][4] = {{192, 168, 1, 77}};
    const size_t qname_len = toff - noff;   /* длина имени в пакете */
    const size_t n = omnia_mdns_build_response(resp, sizeof resp, QUERY, noff, qname_len,
                                               ip, 1, 120);
    assert(n > 0);

    /* 3. Заголовок ответа */
    assert(resp[2] == 0x84 && resp[3] == 0x00);       /* QR=1, AA=1 */
    assert(resp[6] == 0x00 && resp[7] == 0x01);       /* ANCOUNT = 1 */
    printf("[OK] ответ: %zu байт, ANCOUNT=1\n", n);

    /* 4. В ответе реально лежит наш IP */
    size_t pos = 0;
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (resp[i] == 192 && resp[i+1] == 168 && resp[i+2] == 1 && resp[i+3] == 77) {
            pos = i;
            break;
        }
    }
    assert(pos != 0);
    printf("[OK] адрес в ответе найден по смещению %zu\n", pos);

    /* 5. Мусор отвергается */
    assert(!omnia_mdns_parse_query(QUERY, 5, &q, NULL, NULL, NULL));       /* короткий */
    uint8_t multi[sizeof QUERY];
    memcpy(multi, QUERY, sizeof QUERY);
    multi[5] = 2;                                                          /* QDCOUNT=2 */
    assert(!omnia_mdns_parse_query(multi, sizeof multi, &q, NULL, NULL, NULL));
    uint8_t resp_flag[sizeof QUERY];
    memcpy(resp_flag, QUERY, sizeof QUERY);
    resp_flag[2] = 0x84;                                                   /* это ответ */
    assert(!omnia_mdns_parse_query(resp_flag, sizeof resp_flag, &q, NULL, NULL, NULL));
    uint8_t truncated[sizeof QUERY];
    memcpy(truncated, QUERY, sizeof QUERY);
    truncated[12] = 40;                                                    /* метка длиннее пакета */
    assert(!omnia_mdns_parse_query(truncated, sizeof truncated, &q, NULL, NULL, NULL));
    printf("[OK] короткий/мультивопрос/ответ/битая метка отвергнуты\n");

    /* 6. Буфер ответа меньше нужного */
    assert(omnia_mdns_build_response(resp, 10, QUERY, noff, qname_len, ip, 1, 120) == 0);
    printf("[OK] маленький буфер -> 0\n");

    /* 7. Два адреса */
    const uint8_t two[2][4] = {{192,168,1,77}, {192,168,4,1}};
    const size_t n2 = omnia_mdns_build_response(resp, sizeof resp, QUERY, noff, qname_len,
                                                two, 2, 120);
    assert(n2 == n + 16);
    assert(resp[7] == 0x02);                                   /* ANCOUNT = 2 */
    printf("[OK] два адреса: ANCOUNT=2, %zu байт\n", n2);

    printf("=== ВСЕ ТЕСТЫ mDNS ПРОЙДЕНЫ ===\n");
    return 0;
}
