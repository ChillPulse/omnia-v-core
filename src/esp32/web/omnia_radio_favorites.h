/* Bounded, host-testable Internet radio favorites model and JSON request parser. */
#ifndef OMNIA_RADIO_FAVORITES_H
#define OMNIA_RADIO_FAVORITES_H

#include <stdbool.h>
#include <stddef.h>
#include "omnia_radio_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ёмкость избранного: 1024 станции. Компактная запись элемента (caps ниже)
 * держит всю статику плейлиста ~0.5 МиБ вместо 4.4 МиБ при 2048 × 1122 Б —
 * Octal PSRAM остаётся под будущий USB/SD-плейлист (дерево папок, очередь
 * треков). Массив живёт строго в PSRAM (EXT_RAM_BSS_ATTR в store), во Flash —
 * компактный переменно-длинный файл + sidecar LUFS-trim; внутренняя SRAM и
 * NVS на рост не тратятся. Ограничение защитное: типовой плейлист целиком
 * помещается в один запрос и одну запись на Flash. */
#define OMNIA_RADIO_FAVORITES_MAX         1024U
/* Тело запроса импорта: весь плейлист (.json/.m3u/.csv) за один запрос.
 * 128 КиБ — M3U на 1024 станции (~100 КиБ) и JSON-плейлист со средними
 * именами/URL; сверх этого — явный 413 IMPORT_TOO_LARGE. */
#define OMNIA_RADIO_FAVORITES_JSON_MAX      131072U
#define OMNIA_RADIO_FAVORITE_ACTION_CAP      16U
/* Компактные капы ХРАНЕНИЯ элемента плейлиста. Рабочие буферы активного
 * HTTP-запроса/редиректа (OMNIA_RADIO_URL_CAP в omnia_radio_parser.h)
 * не трогаем — усечение только здесь, при записи в список. */
#define OMNIA_RADIO_FAV_NAME_CAP             96U
#define OMNIA_RADIO_FAV_URL_CAP             384U

typedef struct {
    char name[OMNIA_RADIO_FAV_NAME_CAP];
    char url[OMNIA_RADIO_FAV_URL_CAP];
    bool starred; /* Playlist membership and favorite mark are independent. */
    /* LUFS-поправка станции: половины дБ, [-24..+24] = [-12.0..+12.0] дБ.
     * 0 = не откалибрована / нейтрально. 1 байт на станцию (1 КиБ на 1024);
     * переживает перезагрузку в sidecar-файле store (station_id + trim). */
    int8_t lufs_trim_half_db;
} omnia_radio_favorite_t;

typedef struct {
    size_t count;
    omnia_radio_favorite_t items[OMNIA_RADIO_FAVORITES_MAX];
} omnia_radio_favorites_t;

typedef struct {
    char action[OMNIA_RADIO_FAVORITE_ACTION_CAP];
    char name[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
    /* move: станция, перед которой вставить url (пусто — в конец). */
    char before[OMNIA_RADIO_URL_CAP];
    /* lufs: поправка в половинах дБ (OMNIA_LUFS_TRIM_*). */
    int trim_half_db;
    bool starred;
    bool has_items;
} omnia_radio_favorite_request_t;

bool omnia_radio_favorites_set_star(omnia_radio_favorites_t *favorites,
                                    const char *url, bool starred);

/* Единый нормализованный ключ URL для защиты от дублей при добавлении:
 * http/https = один поток, хост в нижнем регистре, без завершающего '/';
 * query сохраняется. out[cap] получает NUL-строку, 0 — ок, -1 — отказ
 * (переполнение/не URL). */
int omnia_radio_favorites_url_key(const char *url, char *out, size_t cap);

/* Признак временной DLNA-ссылки для сохранения в радио-плейлист. Это чистая
 * проверка без ESP-IDF: локальный IPv4 с явным эфемерным портом (>=1024) или
 * явный DLNA-маркер в URL. Обычные веб-станции и IPv6 не затрагиваются.
 * Активный DLNA URI и source:"dlna" проверяются отдельно в web-слое. */
bool omnia_radio_favorites_url_is_temporary_dlna(const char *url);

/* Индекс записи с тем же нормализованным ключом, -1 — не найдено
 * (сравниваются ключи обеих сторон; чистая функция, лок у caller). */
int omnia_radio_favorites_find_url(const omnia_radio_favorites_t *favorites,
                                   const char *url);

/* Add/update by URL. Returns false for invalid data or a full list. */
bool omnia_radio_favorites_upsert(omnia_radio_favorites_t *favorites,
                                  const char *name, const char *url);
/* Remove or rename by URL. A missing URL returns false. */
bool omnia_radio_favorites_remove(omnia_radio_favorites_t *favorites,
                                  const char *url);
bool omnia_radio_favorites_rename(omnia_radio_favorites_t *favorites,
                                  const char *url, const char *name);
/* Drag-and-drop порядок: переместить url перед before (before[0] == '\0' —
 * в конец списка). Обе станции должны существовать; иначе false. */
bool omnia_radio_favorites_move(omnia_radio_favorites_t *favorites,
                                const char *url, const char *before);
/* Copy a complete list after validating every entry and the capacity limit. */
bool omnia_radio_favorites_replace(omnia_radio_favorites_t *dst,
                                   const omnia_radio_favorites_t *src);
/* Validate every entry and reject duplicate URLs; no copy, no normalization. */
bool omnia_radio_favorites_validate(const omnia_radio_favorites_t *favorites);

/* Parse a bounded POST body. Actions: add, remove, rename, clear, replace,
 * star, move (drag-and-drop порядок), lufs (LUFS-trim станции).
 * replace expects {"items":[{"name":"…","url":"https://…"},…]} and writes
 * the replacement list to `items`; the caller persists it only after success.
 * JSON escapes (including UTF-16 surrogate pairs) are decoded without heap use. */
bool omnia_radio_favorites_parse_request(const char *json, size_t len,
                                         omnia_radio_favorite_request_t *request,
                                         omnia_radio_favorites_t *items);

/* Пакетный импорт всего плейлиста одним телом запроса (batch import):
 * M3U/M3U8 (#EXTINF + URL-строки), JSON (массив станций или объект
 * {"items"|"favorites"|"stations":[…]}, ключи name/station/title и
 * url/url_resolved) либо CSV ё-радио / Youradio (Этап 2.1):
 * «Название;URL» / «Название;URL;Жанр», UTF-8, разделитель ; или ,
 * автоопределяется, кавычки экранируются по RFC 4180 ("" внутри "...").
 * Пишет полный список в `items` (дедупликация по URL);
 * вызыватель сохраняет его на Flash одной записью. Возвращает false для
 * нераспознанного/пустого тела; при переполнении ёмкости возвращает false
 * и, если передан `too_many`, выставляет его в true. */
bool omnia_radio_favorites_parse_playlist(const char *body, size_t len,
                                          omnia_radio_favorites_t *items,
                                          bool *too_many);

/* Режим импорта «Добавить к текущему» (Б6): items должен содержать КОПИЮ
 * сохранённого плейлиста — список не сбрасывается, уже существующие URL
 * пропускаются (имя и ★ не меняются), новые станции дописываются в конец
 * без дублей. Прочие правила разбора (M3U/JSON/CSV, too_many) те же. */
bool omnia_radio_favorites_parse_playlist_merge(const char *body, size_t len,
                                                omnia_radio_favorites_t *items,
                                                bool *too_many);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_FAVORITES_H */
