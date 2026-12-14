/* Стабильный ID радиостанции для подсветки активной строки (аудит §7.2).
 *
 * Транспортный URL меняется редиректами/плейлистами, поэтому идентичность
 * станции — это детерминированная хеш-сумма ИСХОДНОГО запрошенного URL,
 * а не рабочий адрес потока. Клиент (omnia_ui.html) считает тот же хеш
 * над URL своей строки списка, и карточка остаётся подсвеченной после
 * redirect/переподключения.
 *
 * Алгоритм: FNV-1a 64-bit (offset basis 0xcbf29ce484222325, prime
 * 0x100000001b3) по байтам URL в UTF-8. Контракт закреплён хост-тестом
 * tests/test_station_id.c и векторами в tests/test_radio_ui.cjs — менять
 * алгоритм можно только синхронно на обеих сторонах. */
#ifndef OMNIA_STATION_ID_H
#define OMNIA_STATION_ID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* station_id: 16 hex-символов + NUL. */
#define OMNIA_STATION_ID_CHARS 16U
#define OMNIA_STATION_ID_CAP   (OMNIA_STATION_ID_CHARS + 1U)

static inline uint64_t omnia_station_id_hash(const char *url)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    if (!url) return h;
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; ++p) {
        h ^= (uint64_t)*p;
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* Пишет ровно 16 hex-символов в нижнем регистре + завершающий NUL.
 * out обязан вмещать OMNIA_STATION_ID_CAP байт. */
static inline void omnia_station_id_format(uint64_t h, char *out)
{
    static const char hex[] = "0123456789abcdef";
    if (!out) return;
    for (int i = 0; i < (int)OMNIA_STATION_ID_CHARS; ++i) {
        out[i] = hex[(h >> ((15 - i) * 4)) & 0xFU];
    }
    out[OMNIA_STATION_ID_CHARS] = '\0';
}

/* Удобная обёртка: hash + format за один вызов (out: OMNIA_STATION_ID_CAP). */
static inline void omnia_station_id_from_url(const char *url, char *out)
{
    omnia_station_id_format(omnia_station_id_hash(url), out);
}

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_STATION_ID_H */
