/* Bounded, host-testable Internet radio favorites model and JSON request parser. */
#ifndef OMNIA_RADIO_FAVORITES_H
#define OMNIA_RADIO_FAVORITES_H

#include <stdbool.h>
#include <stddef.h>
#include "omnia_radio_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OMNIA_RADIO_FAVORITES_MAX          50U
#define OMNIA_RADIO_FAVORITES_JSON_MAX (160U * 1024U)
#define OMNIA_RADIO_FAVORITE_ACTION_CAP      16U

typedef struct {
    char name[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
} omnia_radio_favorite_t;

typedef struct {
    size_t count;
    omnia_radio_favorite_t items[OMNIA_RADIO_FAVORITES_MAX];
} omnia_radio_favorites_t;

typedef struct {
    char action[OMNIA_RADIO_FAVORITE_ACTION_CAP];
    char name[OMNIA_RADIO_STATION_CAP];
    char url[OMNIA_RADIO_URL_CAP];
    bool has_items;
} omnia_radio_favorite_request_t;

/* Add/update by URL. Returns false for invalid data or a full list. */
bool omnia_radio_favorites_upsert(omnia_radio_favorites_t *favorites,
                                  const char *name, const char *url);
/* Remove or rename by URL. A missing URL returns false. */
bool omnia_radio_favorites_remove(omnia_radio_favorites_t *favorites,
                                  const char *url);
bool omnia_radio_favorites_rename(omnia_radio_favorites_t *favorites,
                                  const char *url, const char *name);
/* Copy a complete list after validating every entry and the 50-station limit. */
bool omnia_radio_favorites_replace(omnia_radio_favorites_t *dst,
                                   const omnia_radio_favorites_t *src);

/* Parse a bounded POST body. Actions: add, remove, rename, clear, replace.
 * replace expects {"items":[{"name":"…","url":"https://…"},…]} and writes
 * the replacement list to `items`; the caller persists it only after success.
 * JSON escapes (including UTF-16 surrogate pairs) are decoded without heap use. */
bool omnia_radio_favorites_parse_request(const char *json, size_t len,
                                         omnia_radio_favorite_request_t *request,
                                         omnia_radio_favorites_t *items);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_FAVORITES_H */
