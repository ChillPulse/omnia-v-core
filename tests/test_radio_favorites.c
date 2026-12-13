#include "omnia_radio_favorites.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static omnia_radio_favorites_t favorites;
static omnia_radio_favorites_t imported;
static char request_body[OMNIA_RADIO_FAVORITES_JSON_MAX + 1U];

static void test_json_escaping_and_mutations(void)
{
    omnia_radio_favorite_request_t request;
    const char body[] =
        "{\"action\":\"add\",\"name\":\"Radio \\\"Caf\\u00e9 \\ud83c\\udf0a\","
        "\"url\":\"https://radio.example/live\"}";
    assert(omnia_radio_favorites_parse_request(body, sizeof(body) - 1U,
                                               &request, &imported));
    assert(strcmp(request.action, "add") == 0);
    assert(strcmp(request.name, "Radio \"Caf\xc3\xa9 \xf0\x9f\x8c\x8a") == 0);
    assert(omnia_radio_favorites_upsert(&favorites, request.name, request.url));
    assert(favorites.count == 1U);

    /* Raw UTF-8 remains UTF-8; duplicate URLs update the station name in place. */
    const char raw_utf8[] =
        "{\"action\":\"add\",\"name\":\"FIP \xd0\xa0\xd0\xb0\xd0\xb4\xd0\xb8\xd0\xbe\","
        "\"url\":\"https://radio.example/live\"}";
    assert(omnia_radio_favorites_parse_request(raw_utf8, sizeof(raw_utf8) - 1U,
                                               &request, &imported));
    assert(omnia_radio_favorites_upsert(&favorites, request.name, request.url));
    assert(favorites.count == 1U);
    assert(strcmp(favorites.items[0].name,
                  "FIP \xd0\xa0\xd0\xb0\xd0\xb4\xd0\xb8\xd0\xbe") == 0);

    assert(omnia_radio_favorites_rename(&favorites, request.url, "Radio France"));
    assert(strcmp(favorites.items[0].name, "Radio France") == 0);
    assert(!omnia_radio_favorites_rename(&favorites, "https://missing.example", "Missing"));
    assert(omnia_radio_favorites_remove(&favorites, request.url));
    assert(favorites.count == 0U);
    assert(!omnia_radio_favorites_remove(&favorites, request.url));
    puts("[OK] Radio favorites JSON escapes, UTF-8, upsert, rename and remove");
}

static void test_import_validation_and_replace(void)
{
    omnia_radio_favorite_request_t request;
    const char replacement[] =
        "{\"action\":\"replace\",\"items\":["
        "{\"name\":\"SomaFM \\\"Groove\\\"\",\"url\":\"https://ice.example/groove\","
        "\"metadata\":{\"codec\":\"MP3\"}},"
        "{\"station\":\"FIP\",\"url\":\"http://fip.example/live\"}]}";
    memset(&imported, 0, sizeof(imported));
    assert(omnia_radio_favorites_parse_request(replacement, sizeof(replacement) - 1U,
                                               &request, &imported));
    assert(request.has_items);
    assert(imported.count == 2U);
    assert(strcmp(imported.items[0].name, "SomaFM \"Groove\"") == 0);
    assert(strcmp(imported.items[1].name, "FIP") == 0);

    assert(omnia_radio_favorites_replace(&favorites, &imported));
    assert(favorites.count == 2U);
    const char invalid_url[] =
        "{\"action\":\"replace\",\"items\":[{\"name\":\"x\",\"url\":\"ftp://bad\"}]}";
    assert(!omnia_radio_favorites_parse_request(invalid_url, sizeof(invalid_url) - 1U,
                                                 &request, &imported));
    const char duplicate_key[] =
        "{\"action\":\"add\",\"name\":\"x\",\"url\":\"https://x\",\"name\":\"y\"}";
    assert(!omnia_radio_favorites_parse_request(duplicate_key, sizeof(duplicate_key) - 1U,
                                                 &request, &imported));
    const char invalid_escape[] =
        "{\"action\":\"add\",\"name\":\"bad\\q\",\"url\":\"https://x\"}";
    assert(!omnia_radio_favorites_parse_request(invalid_escape, sizeof(invalid_escape) - 1U,
                                                 &request, &imported));
    const char invalid_clear[] = "{\"action\":\"clear\",\"url\":\"https://x\"}";
    assert(!omnia_radio_favorites_parse_request(invalid_clear, sizeof(invalid_clear) - 1U,
                                                 &request, &imported));

    const char malformed_utf8[] = {
        '{','"','a','c','t','i','o','n','"',':','"','a','d','d','"',',',
        '"','n','a','m','e','"',':','"',(char)0xc0,(char)0xaf,'"',',',
        '"','u','r','l','"',':','"','h','t','t','p','s',':','/','/','x','"','}'
    };
    assert(!omnia_radio_favorites_parse_request(malformed_utf8, sizeof(malformed_utf8),
                                                 &request, &imported));
    puts("[OK] Radio favorites replace is bounded and rejects invalid JSON/URLs");
}

static void test_fifty_entry_limit_and_clear(void)
{
    omnia_radio_favorite_request_t request;
    size_t used = (size_t)snprintf(request_body, sizeof(request_body),
                                   "{\"action\":\"replace\",\"items\":[");
    assert(used < sizeof(request_body));
    for (unsigned i = 0U; i < OMNIA_RADIO_FAVORITES_MAX + 1U; ++i) {
        const int n = snprintf(request_body + used, sizeof(request_body) - used,
                               "%s{\"name\":\"Station %u\",\"url\":\"https://r%u.example/live\"}",
                               i == 0U ? "" : ",", i, i);
        assert(n > 0 && (size_t)n < sizeof(request_body) - used);
        used += (size_t)n;
    }
    assert(used + 2U < sizeof(request_body));
    request_body[used++] = ']';
    request_body[used++] = '}';
    request_body[used] = '\0';
    assert(!omnia_radio_favorites_parse_request(request_body, used,
                                                 &request, &imported));
    assert(imported.count == OMNIA_RADIO_FAVORITES_MAX);

    const char replace_empty[] = "{\"action\":\"replace\",\"items\":[]}";
    assert(omnia_radio_favorites_parse_request(replace_empty, sizeof(replace_empty) - 1U,
                                                &request, &imported));
    assert(imported.count == 0U);
    const char clear[] = "{\"action\":\"clear\"}";
    assert(omnia_radio_favorites_parse_request(clear, sizeof(clear) - 1U,
                                                &request, &imported));
    assert(!request.has_items);
    puts("[OK] Radio favorites cap at 50 and support empty replace/clear");
}

int main(void)
{
    test_json_escaping_and_mutations();
    test_import_validation_and_replace();
    test_fifty_entry_limit_and_clear();
    return 0;
}
