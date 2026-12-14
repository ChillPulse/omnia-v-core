/* Хост-контракт стабильного ID станции (аудит §7.2): FNV-1a 64 от исходного
 * URL. Векторы продублированы в tests/test_radio_ui.cjs (JS-зеркало) — если
 * векторы разошлись, подсветка активной строки в UI не найдёт строку. */
#include "omnia_station_id.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint64_t hash_hex(const char *url)
{
    char id[OMNIA_STATION_ID_CAP];
    omnia_station_id_from_url(url, id);
    assert(strlen(id) == OMNIA_STATION_ID_CHARS);
    return omnia_station_id_hash(url);
}

int main(void)
{
    /* Публичные контрольные векторы FNV-1a 64-bit. */
    assert(hash_hex("") == 0xcbf29ce484222325ULL);
    assert(hash_hex("a") == 0xaf63dc4c8601ec8cULL);
    assert(hash_hex("foobar") == 0x85944171f73967e8ULL);
    /* Вектор, общий с UI: реальный URL станции. */
    assert(hash_hex("https://stream.radioparadise.com/mp3-320") ==
           0x5d82d4c641055dceULL);

    /* Формат: ровно 16 hex в нижнем регистре + NUL, стабилен между вызовами. */
    char a[OMNIA_STATION_ID_CAP], b[OMNIA_STATION_ID_CAP];
    omnia_station_id_from_url("https://ice.example/stream.mp3", a);
    omnia_station_id_from_url("https://ice.example/stream.mp3", b);
    assert(strcmp(a, b) == 0);
    assert(strlen(a) == 16);
    for (int i = 0; i < 16; ++i) {
        const char c = a[i];
        assert((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }

    /* Редирект меняет рабочий URL — ID считается от исходного и не меняется:
     * именно этим подсвечивается строка после redirect (§7.2). */
    const char *requested = "https://radio.example/live";
    const char *redirected = "https://cdn12.example/proxied/live?token=abc";
    char id1[OMNIA_STATION_ID_CAP], id2[OMNIA_STATION_ID_CAP];
    omnia_station_id_from_url(requested, id1);
    omnia_station_id_from_url(requested, id2);
    assert(strcmp(id1, id2) == 0);
    assert(omnia_station_id_hash(requested) != omnia_station_id_hash(redirected));

    /* NULL-безопасность: не падает, отдаёт offset basis. */
    char nil_id[OMNIA_STATION_ID_CAP];
    omnia_station_id_from_url(NULL, nil_id);
    assert(omnia_station_id_hash(NULL) == 0xcbf29ce484222325ULL);

    puts("[OK] station_id: FNV-1a 64 векторы, формат 16 hex, стабильность к редиректу");
    return 0;
}
