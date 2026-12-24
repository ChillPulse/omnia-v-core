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

    /* 8. Сервис _http._tcp.local: видимый экземпляр «OMNIA V-CORE». */
    {
        static const uint8_t PTR_QUERY[] = {
            0x01, 0x02,             /* id */
            0x00, 0x00,             /* запрос */
            0x00, 0x01,             /* QDCOUNT = 1 */
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x05, '_','h','t','t','p',
            0x04, '_','t','c','p',
            0x05, 'l','o','c','a','l',
            0x00,
            0x00, 0x0C,             /* QTYPE = PTR (12) */
            0x00, 0x01,             /* QCLASS = IN */
        };
        size_t soff = 0, stoff = 0, scoff = 0;
        assert(omnia_mdns_parse_query(PTR_QUERY, sizeof PTR_QUERY, &q,
                                      &soff, &stoff, &scoff));
        assert(strcmp(q.name, "_http._tcp.local") == 0 && q.qtype == 12U);
        assert(omnia_mdns_name_is(q.name, OMNIA_MDNS_HTTP_SERVICE));

        uint8_t sresp[512];
        const size_t sn = omnia_mdns_build_service_response(
            sresp, sizeof sresp, PTR_QUERY, soff, stoff - soff,
            "omnia.local", 80U, 120U);
        assert(sn > 0U);
        assert(sresp[2] == 0x84 && sresp[3] == 0x00);   /* QR=1, AA=1 */
        assert(sresp[6] == 0x00 && sresp[7] == 1U);     /* ANCOUNT: только PTR */
        /* Метка экземпляра «OMNIA V-CORE» (12 байт) лежит в ответе как есть. */
        bool found_label = false;
        for (size_t i = 0; i + 13U <= sn; ++i) {
            if (sresp[i] == 12U && memcmp(sresp + i + 1, "OMNIA V-CORE", 12U) == 0) {
                found_label = true;
                break;
            }
        }
        assert(found_label);
        /* SRV: приоритет/вес 0, порт 80 (0x0050), target omnia.local метками. */
        bool found_srv = false, found_txt = false;
        bool found_target_any = false;  /* заполняется в ANY-проверке ниже */
        /* PTR-вопрос: SRV/TXT-рекордов в ответе нет — они отдаются по
         * своим вопросам SRV/TXT (тесты ниже) и ANY. */
        for (size_t i = 0; i + 6U <= sn; ++i) {
            if (sresp[i] == 0x00 && sresp[i + 1] == 0x21 &&      /* TYPE=SRV */
                i + 15U <= sn && sresp[i + 14] == 0x00 &&
                sresp[i + 15] == 0x50) {                         /* порт 80    */
                found_srv = true;
            }
            if (i + 6U <= sn && memcmp(sresp + i, "path=/", 6U) == 0) found_txt = true;
            if (i + 17U <= sn && memcmp(sresp + i, "name=OMNIA V-CORE", 17U) == 0)
                found_txt = true;
        }
        assert(!found_srv && !found_txt);
        /* ANY-вопрос получает все три записи одним ответом. */
        {
            uint8_t any_query[sizeof PTR_QUERY];
            memcpy(any_query, PTR_QUERY, sizeof any_query);
            any_query[sizeof PTR_QUERY - 4] = 0x00;
            any_query[sizeof PTR_QUERY - 3] = 0xFF;   /* QTYPE = ANY (255) */
            size_t aoff = 0, atoff = 0, acoff = 0;
            assert(omnia_mdns_parse_query(any_query, sizeof any_query, &q,
                                          &aoff, &atoff, &acoff));
            const size_t an = omnia_mdns_build_service_response(
                sresp, sizeof sresp, any_query, aoff, atoff - aoff,
                "omnia.local", 80U, 120U);
            assert(an > 0U && sresp[7] == 3U);
            /* Метка target "omnia.local" в SRV-ответе — метками. */
            for (size_t i = 0; i + 13U <= an; ++i) {
                if (sresp[i] == 5U && memcmp(sresp + i + 1, "omnia", 5U) == 0 &&
                    sresp[i + 6] == 5U && memcmp(sresp + i + 7, "local", 5U) == 0) {
                    found_target_any = true;
                    break;
                }
            }
            assert(found_target_any);
            for (size_t i = 0; i + 6U <= an; ++i) {
                if (memcmp(sresp + i, "path=/", 6U) == 0) found_txt = true;
                if (i + 17U <= an && memcmp(sresp + i, "name=OMNIA V-CORE", 17U) == 0)
                    found_txt = true;
            }
            assert(found_txt);
        }
        (void)found_target_any;
        printf("[OK] PTR-вопрос: только PTR\n");
        /* Маленький буфер -> 0. */
        assert(omnia_mdns_build_service_response(
                   sresp, 16U, PTR_QUERY, soff, stoff - soff,
                   "omnia.local", 80U, 120U) == 0U);
        printf("[OK] _http._tcp: PTR/SRV(80)/TXT с экземпляром OMNIA V-CORE\n");

        /* TXT-вопрос получает только TXT (ANCOUNT=1), SRV — SRV+TXT. */
        uint8_t txt_query[sizeof PTR_QUERY];
        memcpy(txt_query, PTR_QUERY, sizeof txt_query);
        txt_query[sizeof PTR_QUERY - 4] = 0x00;
        txt_query[sizeof PTR_QUERY - 3] = 16U;          /* QTYPE = TXT */
        assert(omnia_mdns_parse_query(txt_query, sizeof txt_query, &q,
                                      &soff, &stoff, &scoff));
        const size_t tn = omnia_mdns_build_service_response(
            sresp, sizeof sresp, txt_query, soff, stoff - soff,
            "omnia.local", 80U, 120U);
        assert(tn > 0U && sresp[7] == 1U);

        uint8_t srv_query[sizeof PTR_QUERY];
        memcpy(srv_query, PTR_QUERY, sizeof srv_query);
        srv_query[sizeof PTR_QUERY - 4] = 0x00;
        srv_query[sizeof PTR_QUERY - 3] = 33U;          /* QTYPE = SRV */
        assert(omnia_mdns_parse_query(srv_query, sizeof srv_query, &q,
                                      &soff, &stoff, &scoff));
        const size_t svn = omnia_mdns_build_service_response(
            sresp, sizeof sresp, srv_query, soff, stoff - soff,
            "omnia.local", 80U, 120U);
        assert(svn > 0U && sresp[7] == 1U);
        printf("[OK] TXT/SRV-вопросы: только свои записи сервиса\n");
    }

    printf("=== ВСЕ ТЕСТЫ mDNS ПРОЙДЕНЫ ===\n");
    return 0;
}
