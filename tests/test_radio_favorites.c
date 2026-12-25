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

static void test_capacity_limit_and_clear(void)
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
    printf("[OK] Radio favorites capacity %u and empty replace/clear\n",
           (unsigned)OMNIA_RADIO_FAVORITES_MAX);
}

static void test_playlist_m3u_batch_import(void)
{
    /* Весь M3U-плейлист одним телом: сотни станций, имена из #EXTINF,
     * дедупликация по URL, фолбэк имени из хоста. */
    static char m3u[128U * 1024U];
    size_t used = (size_t)snprintf(m3u, sizeof(m3u), "#EXTM3U\n");
    const unsigned total = 400U;
    for (unsigned i = 0U; i < total; ++i) {
        const int n = snprintf(m3u + used, sizeof(m3u) - used,
                               "#EXTINF:-1,Station %u\nhttps://s%u.example/live.mp3\n",
                               i, i);
        assert(n > 0 && (size_t)n < sizeof(m3u) - used);
        used += (size_t)n;
    }
    /* Дубликат URL и строка-мусор не рушат импорт и не занимают слоты
     * (повторный URL обновляет имя станции — та же семантика, что у upsert). */
    used += (size_t)snprintf(m3u + used, sizeof(m3u) - used,
                             "#EXTINF:-1,Duplicate\nhttps://s0.example/live.mp3\n"
                             "not a url at all\n");
    bool too_many = false;
    assert(omnia_radio_favorites_parse_playlist(m3u, used, &imported, &too_many));
    assert(!too_many);
    assert(imported.count == total);
    assert(strcmp(imported.items[0].name, "Duplicate") == 0);
    assert(strcmp(imported.items[0].url, "https://s0.example/live.mp3") == 0);
    assert(strcmp(imported.items[total - 1U].name, "Station 399") == 0);

    /* M3U без #EXTINF: имя берётся из хоста. */
    const char bare[] = "#EXTM3U\r\nhttp://ice.example:8000/stream\n";
    assert(omnia_radio_favorites_parse_playlist(bare, sizeof(bare) - 1U,
                                                &imported, &too_many));
    assert(imported.count == 1U);
    assert(strcmp(imported.items[0].name, "ice.example") == 0);
    puts("[OK] Playlist M3U batch import: hundreds of stations in one body");
}

static void test_playlist_json_batch_import(void)
{
    /* JSON-экспорт каталога: алиасы title/url_resolved, мусорные поля,
     * записи без URL пропускаются, строки без имени получают фолбэк. */
    const char body[] =
        "{\"version\":2,\"stations\":["
        "{\"title\":\"A\",\"url_resolved\":\"https://a.example/x\",\"url\":\"ftp://ignore\",\"extra\":[1,2]},"
        "{\"name\":\"B\",\"url\":\"http://b.example\"},"
        "{\"station\":\"C\"},"
        "{\"url\":\"https://c.example/live\"}]}";
    bool too_many = false;
    assert(omnia_radio_favorites_parse_playlist(body, sizeof(body) - 1U,
                                                &imported, &too_many));
    assert(!too_many);
    assert(imported.count == 3U);
    assert(strcmp(imported.items[0].name, "A") == 0);
    assert(strcmp(imported.items[0].url, "https://a.example/x") == 0);
    assert(strcmp(imported.items[1].name, "B") == 0);
    assert(strcmp(imported.items[2].name, "Интернет-радио") == 0);

    /* Пустой/нераспознанный ввод — отказ; переполнение ёмкости — too_many. */
    assert(!omnia_radio_favorites_parse_playlist("[]", 2U, &imported, &too_many));
    assert(!too_many);
    assert(!omnia_radio_favorites_parse_playlist("", 0U, &imported, &too_many));

    static char many[128U * 1024U];
    size_t used = (size_t)snprintf(many, sizeof(many), "[");
    for (unsigned i = 0U; i < OMNIA_RADIO_FAVORITES_MAX + 3U; ++i) {
        const int n = snprintf(many + used, sizeof(many) - used,
                               "%s{\"name\":\"S%u\",\"url\":\"https://m%u.example\"}",
                               i == 0U ? "" : ",", i, i);
        assert(n > 0 && (size_t)n < sizeof(many) - used);
        used += (size_t)n;
    }
    assert(used + 1U < sizeof(many));
    many[used++] = ']';
    too_many = false;
    assert(!omnia_radio_favorites_parse_playlist(many, used, &imported, &too_many));
    assert(too_many);
    puts("[OK] Playlist JSON batch import: aliases, fallbacks, capacity guard");
}

static void test_playlist_star_levels(void)
{
    memset(&favorites, 0, sizeof(favorites));
    assert(omnia_radio_favorites_upsert(&favorites, "One", "https://one.example"));
    assert(!favorites.items[0].starred);
    assert(!omnia_radio_favorites_set_star(&favorites, "https://absent.example", true));
    assert(favorites.count == 1);
    assert(omnia_radio_favorites_set_star(&favorites, "https://one.example", true));
    assert(omnia_radio_favorites_upsert(&favorites, "Renamed", "https://one.example"));
    assert(favorites.items[0].starred); /* + must not clear a star. */
    assert(omnia_radio_favorites_rename(&favorites, "https://one.example", "Again"));
    assert(favorites.items[0].starred);
    const char request[] = "{\"action\":\"star\",\"url\":\"https://one.example\",\"starred\":false}";
    omnia_radio_favorite_request_t parsed;
    assert(omnia_radio_favorites_parse_request(request, strlen(request), &parsed, &imported));
    assert(!parsed.starred);
    const char invalid[] = "{\"action\":\"star\",\"url\":\"https://one.example\"}";
    assert(!omnia_radio_favorites_parse_request(invalid, strlen(invalid), &parsed, &imported));
    const char bad_type[] = "{\"action\":\"star\",\"url\":\"https://one.example\",\"starred\":1}";
    assert(!omnia_radio_favorites_parse_request(bad_type, strlen(bad_type), &parsed, &imported));
    const char duplicate[] = "{\"action\":\"star\",\"url\":\"https://one.example\",\"starred\":true,\"starred\":false}";
    assert(!omnia_radio_favorites_parse_request(duplicate, strlen(duplicate), &parsed, &imported));
    const char exported[] = "{\"items\":[{\"name\":\"One\",\"url\":\"https://one.example\",\"starred\":true},"
                            "{\"name\":\"Two\",\"url\":\"https://two.example\",\"starred\":false}]}";
    bool too_many = false;
    assert(omnia_radio_favorites_parse_playlist(exported, strlen(exported), &imported, &too_many));
    assert(imported.count == 2 && imported.items[0].starred && !imported.items[1].starred);
    assert(omnia_radio_favorites_remove(&imported, "https://one.example"));
    assert(!imported.items[0].starred);
    assert(omnia_radio_favorites_upsert(&imported, "Three", "https://three.example"));
    assert(!imported.items[1].starred); /* Reused slot never inherits a star. */
    puts("[OK] Playlist membership vs persisted stars, strict booleans, JSON round trip");
}

static void test_playlist_csv_batch_import(void)
{
    /* Этап 2.1: CSV ё-радио / Youradio_Omnia_ESP32S3 — «Название;URL» либо
     * «Название;URL;Жанр», разделитель ; или , (авто), кавычки RFC 4180. */
    bool too_many = false;
    const char spec[] =
        "\xef\xbb\xbf"                              /* UTF-8 BOM */
        "\xd0\x9d\xd0\xb0\xd0\xb7\xd0\xb2\xd0\xb0\xd0\xbd\xd0\xb8\xd0\xb5;URL;\xd0\x96\xd0\xb0\xd0\xbd\xd1\x80" /* заголовок — не станция */
        "\n"
        "JB Radio-2;https://jbstream.example/live\r\n"
        "Mother Earth Radio;http://motherearth.example/flac;Ambient\n"
        "Naim;https://naim.example/stream\n"
        "JB Radio-2;https://jbstream.example/live\n";   /* дедуп по URL */
    assert(omnia_radio_favorites_parse_playlist(spec, sizeof(spec) - 1U,
                                                &imported, &too_many));
    assert(!too_many);
    assert(imported.count == 3U);
    assert(strcmp(imported.items[0].name, "JB Radio-2") == 0);
    assert(strcmp(imported.items[0].url, "https://jbstream.example/live") == 0);
    assert(strcmp(imported.items[1].name, "Mother Earth Radio") == 0);
    assert(strcmp(imported.items[1].url, "http://motherearth.example/flac") == 0);
    assert(strcmp(imported.items[2].name, "Naim") == 0);

    /* Автоопределение запятой + кавычки: ; внутри имени, "" → ". */
    const char commas[] =
        "\"Radio, \"\"Quotes\"\"\",http://q.example/x\n"
        "Second,https://s.example/y\n";
    assert(omnia_radio_favorites_parse_playlist(commas, sizeof(commas) - 1U,
                                                &imported, &too_many));
    assert(imported.count == 2U);
    assert(strcmp(imported.items[0].name, "Radio, \"Quotes\"") == 0);
    assert(strcmp(imported.items[0].url, "http://q.example/x") == 0);
    assert(strcmp(imported.items[1].name, "Second") == 0);

    /* Пустое название → фолбэк по хосту (как в M3U). */
    const char empty_name[] = ";http://ice.example:8000/stream\n";
    assert(omnia_radio_favorites_parse_playlist(empty_name,
                                                sizeof(empty_name) - 1U,
                                                &imported, &too_many));
    assert(imported.count == 1U);
    assert(strcmp(imported.items[0].name, "ice.example") == 0);

    /* Bare-URL (M3U без заголовка) в CSV НЕ превращается: нужен http как
     * НЕ первое поле строки — одиночная строка остаётся M3U-ссылкой. */
    const char bare[] = "http://single.example/live\n";
    assert(omnia_radio_favorites_parse_playlist(bare, sizeof(bare) - 1U,
                                                &imported, &too_many));
    assert(imported.count == 1U);
    assert(strcmp(imported.items[0].url, "http://single.example/live\n") == 0 ||
           strcmp(imported.items[0].url, "http://single.example/live") == 0);

    /* Строка-URL с запятой внутри: http — первое поле, значит это не CSV
     * («Название;URL») — строка уходит в M3U целиком, URL не порезан. */
    const char url_comma[] = "http://x.example/p?a=1,b\n";
    assert(omnia_radio_favorites_parse_playlist(url_comma,
                                                sizeof(url_comma) - 1U,
                                                &imported, &too_many));
    assert(imported.count == 1U);
    assert(strcmp(imported.items[0].url, "http://x.example/p?a=1,b") == 0);

    /* Хотфикс: настоящие .csv из ё-радио (Youradio_Omnia_ESP32S3) разделены
     * ТАБУЛЯЦИЕЙ, формат строки «Название\tURL\t0» — 3-я колонка (флаг
     * громкости/офсета 0/10/20) отбрасывается, названия и URL целы. */
    const char tab_csv[] =
        "JB Radio-2\thttps://jbstream.example/live\t0\r\n"
        "Mother Earth Radio\thttp://motherearth.example/flac\t10\r\n"
        "Naim\t\t20\r\n"                          /* пустой URL — строка мимо */
        "http://tab-bare.example/x\tignored\t0\n"; /* URL в 1-й колонке — не CSV-строка */
    assert(omnia_radio_favorites_parse_playlist(tab_csv, sizeof(tab_csv) - 1U,
                                                &imported, &too_many));
    assert(!too_many);
    assert(imported.count == 2U);
    assert(strcmp(imported.items[0].name, "JB Radio-2") == 0);
    assert(strcmp(imported.items[0].url, "https://jbstream.example/live") == 0);
    assert(strcmp(imported.items[1].name, "Mother Earth Radio") == 0);
    assert(strcmp(imported.items[1].url, "http://motherearth.example/flac") == 0);
    puts("[OK] Playlist CSV batch import: ё-радио format, ;/,\\t auto detect, quotes, header skip, tabular Название\\tURL\\t0");
}

static void test_playlist_merge_import(void)
{
    /* Б6 «Добавить к текущему»: parse_playlist_merge НЕ сбрасывает список,
     * существующие URL пропускаются (имя и ★ не меняются), новые
     * дописываются в конец без дублей. */
    memset(&favorites, 0, sizeof(favorites));
    assert(omnia_radio_favorites_upsert(&favorites, "Моя A", "https://a.example/x"));
    assert(omnia_radio_favorites_set_star(&favorites, "https://a.example/x", true));
    assert(omnia_radio_favorites_upsert(&favorites, "B", "https://b.example/x"));

    const char body[] =
        "[{\"name\":\"A из файла\",\"url\":\"https://a.example/x\",\"starred\":false},"
        "{\"name\":\"C\",\"url\":\"https://c.example/x\",\"starred\":true},"
        "{\"name\":\"C дубль\",\"url\":\"https://c.example/x\"}]";
    bool too_many = false;
    assert(omnia_radio_favorites_parse_playlist_merge(body, sizeof(body) - 1U,
                                                       &favorites, &too_many));
    assert(!too_many);
    assert(favorites.count == 3U);
    assert(strcmp(favorites.items[0].name, "Моя A") == 0);
    assert(favorites.items[0].starred == true);
    assert(strcmp(favorites.items[1].name, "B") == 0);
    assert(strcmp(favorites.items[2].name, "C") == 0);
    assert(favorites.items[2].starred == true);

    /* Импорт только из дубликатов успешен и ничего не добавляет. */
    const char dups[] = "[{\"name\":\"A\",\"url\":\"https://a.example/x\"}]";
    assert(omnia_radio_favorites_parse_playlist_merge(dups, sizeof(dups) - 1U,
                                                       &favorites, &too_many));
    assert(favorites.count == 3U && !too_many);

    /* Переполнение ёмкости в merge-режиме: новый URL при полном списке. */
    memset(&favorites, 0, sizeof(favorites));
    char many[OMNIA_RADIO_FAVORITES_MAX * 64U];
    size_t used = 0U;
    for (unsigned i = 0U; i < OMNIA_RADIO_FAVORITES_MAX; ++i) {
        const int n = snprintf(many + used, sizeof(many) - used,
                               "{\"name\":\"S%u\",\"url\":\"https://s%u.example/x\"}%s",
                               i, i, (i + 1U < OMNIA_RADIO_FAVORITES_MAX) ? "," : "");
        assert(n > 0 && (size_t)n < sizeof(many) - used);
        used += (size_t)n;
    }
    char full_body[OMNIA_RADIO_FAVORITES_MAX * 64U + 64U];
    const int wrapped = snprintf(full_body, sizeof(full_body), "[%s]", many);
    assert(wrapped > 0 && (size_t)wrapped < sizeof(full_body));
    assert(omnia_radio_favorites_parse_playlist(full_body, (size_t)wrapped,
                                                 &favorites, &too_many));
    assert(favorites.count == OMNIA_RADIO_FAVORITES_MAX);
    const char extra[] = "[{\"name\":\"New\",\"url\":\"https://new.example/x\"}]";
    assert(!omnia_radio_favorites_parse_playlist_merge(extra, sizeof(extra) - 1U,
                                                        &favorites, &too_many));
    assert(too_many && favorites.count == OMNIA_RADIO_FAVORITES_MAX);
    puts("[OK] Playlist merge import: append без дублей, имя/★ сохранены, лимит 1024");
}

static void test_move_and_lufs_request(void)
{
    /* Большие статические буферы: JSON_MAX(128К)+массивы на стеке не влезают. */
    static omnia_radio_favorites_t favorites;
    static omnia_radio_favorite_request_t request;
    static omnia_radio_favorites_t items;
    memset(&favorites, 0, sizeof(favorites));
    memset(&request, 0, sizeof(request));
    memset(&items, 0, sizeof(items));
    for (int i = 0; i < 5; ++i) {
        char url[96], name[48];
        snprintf(url, sizeof(url), "https://s%d.example/x", i);
        snprintf(name, sizeof(name), "Station %d", i);
        assert(omnia_radio_favorites_upsert(&favorites, name, url));
    }
    assert(favorites.count == 5U);

    /* Drag-and-drop: {action:move, url, before} — валидируется, станции есть. */
    const char move_json[] =
        "{\"action\":\"move\",\"url\":\"https://s4.example/x\","
        "\"before\":\"https://s1.example/x\"}";
    assert(omnia_radio_favorites_parse_request(move_json, sizeof(move_json) - 1U,
                                               &request, &items));
    assert(strcmp(request.action, "move") == 0);
    assert(strcmp(request.url, "https://s4.example/x") == 0);
    assert(strcmp(request.before, "https://s1.example/x") == 0);
    assert(omnia_radio_favorites_move(&favorites, request.url, request.before));
    assert(favorites.count == 5U);
    assert(strcmp(favorites.items[0].url, "https://s0.example/x") == 0);
    assert(strcmp(favorites.items[1].url, "https://s4.example/x") == 0);
    assert(strcmp(favorites.items[2].url, "https://s1.example/x") == 0);
    /* Неизвестная станция — отказ; пустой before — в конец списка. */
    assert(!omnia_radio_favorites_move(&favorites, "https://nope.example", ""));
    assert(omnia_radio_favorites_move(&favorites, "https://s4.example/x", ""));
    assert(strcmp(favorites.items[4].url, "https://s4.example/x") == 0);

    /* LUFS-trim: половины дБ, только в допустимом диапазоне ±24 (±12 дБ). */
    const char lufs_json[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":-7}";
    assert(omnia_radio_favorites_parse_request(lufs_json, sizeof(lufs_json) - 1U,
                                               &request, &items));
    assert(strcmp(request.action, "lufs") == 0);
    assert(request.trim_half_db == -7);
    const char bad_trim[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":40}";
    assert(!omnia_radio_favorites_parse_request(bad_trim, sizeof(bad_trim) - 1U,
                                                &request, &items));
    /* Полу-дБ шаг: 0.5 дБ = 1 половина, дробные значения отвергаются. */
    const char half_json[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":1}";
    assert(omnia_radio_favorites_parse_request(half_json, sizeof(half_json) - 1U,
                                               &request, &items));
    assert(request.trim_half_db == 1);
    /* Незнакомые ключи не отравляют прочие действия: star + trim → отказ. */
    const char star_json[] =
        "{\"action\":\"star\",\"url\":\"https://s1.example/x\","
        "\"starred\":true,\"trim\":3}";
    assert(!omnia_radio_favorites_parse_request(star_json, sizeof(star_json) - 1U,
                                                &request, &items));
    /* trim 0 = легальная калибровка 0.0 дБ — валидное значение. */
    const char zero_json[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":0}";
    assert(omnia_radio_favorites_parse_request(zero_json, sizeof(zero_json) - 1U,
                                               &request, &items));
    assert(request.trim_half_db == 0);
    /* §Часть2: маркер INT8_MAX (127) = сброс калибровки — валиден;
     * прочие значения вне ±24 (например 100) отвергаются. */
    const char marker_json[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":127}";
    assert(omnia_radio_favorites_parse_request(marker_json,
                                               sizeof(marker_json) - 1U,
                                               &request, &items));
    assert(request.trim_half_db == INT8_MAX);
    const char bad_json2[] =
        "{\"action\":\"lufs\",\"url\":\"https://s1.example/x\",\"trim\":100}";
    assert(!omnia_radio_favorites_parse_request(bad_json2,
                                                sizeof(bad_json2) - 1U,
                                                &request, &items));
    puts("[OK] Drag-and-drop move + LUFS-trim request validation");
}

/* Единый нормализованный ключ URL (п.5): http/https = один поток, хост в
 * нижнем регистре, завершающий '/' срезается, query сохраняется — и по нему
 * же dedup у merge/replace-импорта. */
static void test_url_key_dedup(void)
{
    char key[OMNIA_RADIO_FAV_URL_CAP];

    assert(omnia_radio_favorites_url_key("https://SomaFM.com/live.mp3/",
                                         key, sizeof(key)) == 0);
    assert(strcmp(key, "somafm.com/live.mp3") == 0);
    /* http/https и завершающий '/' — один и тот же ключ. */
    assert(omnia_radio_favorites_url_key("http://somafm.com/live.mp3",
                                         key, sizeof(key)) == 0);
    assert(strcmp(key, "somafm.com/live.mp3") == 0);
    /* Query — часть ключа (стримовые подстановки не склеиваются). */
    assert(omnia_radio_favorites_url_key("https://somafm.com/live.mp3?a=1",
                                         key, sizeof(key)) == 0);
    assert(strcmp(key, "somafm.com/live.mp3?a=1") == 0);
    /* Без схемы — хостом считается начало строки. */
    assert(omnia_radio_favorites_url_key("Host.Example/Path/",
                                         key, sizeof(key)) == 0);
    assert(strcmp(key, "host.example/Path") == 0);
    /* Переполнение ключа — отказ, а не обрезка (не склеиваем два URL). */
    char tiny[8];
    assert(omnia_radio_favorites_url_key("https://host.example/long-path",
                                         tiny, sizeof(tiny)) != 0);
    assert(tiny[0] == '\0');
    /* Не URL (нет хоста) — отказ. */
    assert(omnia_radio_favorites_url_key("https:///path", key, sizeof(key)) != 0);

    /* find_url: ключи сравниваются у ОБЕИХ сторон списка (легаси http/https). */
    memset(&favorites, 0, sizeof(favorites));
    assert(omnia_radio_favorites_upsert(&favorites, "Legacy",
                                        "http://legacy.example/live/"));
    assert(omnia_radio_favorites_find_url(&favorites,
                                          "https://LEGACY.example/live") >= 0);
    assert(omnia_radio_favorites_find_url(&favorites,
                                          "https://other.example/live") < 0);

    /* Merge-импорт: вариант http/https + '/' — дубль пропускается,
     * имя и ★ сохранённой станции не меняются. */
    const char body[] =
        "[{\"name\":\"Новое имя\",\"url\":\"https://legacy.example/live\"}]";
    bool too_many = false;
    assert(omnia_radio_favorites_parse_playlist_merge(body, sizeof(body) - 1U,
                                                       &favorites, &too_many));
    assert(favorites.count == 1U && !too_many);
    assert(strcmp(favorites.items[0].name, "Legacy") == 0);

    /* Replace-импорт: тот же поток под новым именем — имя обновляется
     * на месте, дубль не появляется. */
    const char repl[] =
        "[{\"name\":\"Новое имя\",\"url\":\"http://legacy.example/live/\"}]";
    assert(omnia_radio_favorites_parse_playlist(repl, sizeof(repl) - 1U,
                                                 &favorites, &too_many));
    assert(favorites.count == 1U && !too_many);
    assert(strcmp(favorites.items[0].name, "Новое имя") == 0);
    puts("[OK] URL key: http/https + регистр + '/' — один ключ, merge/replace без дублей");
}

static void test_temporary_dlna_url_policy(void)
{
    /* Локальные IPv4 с явным эфемерным портом — временные DLNA-ссылки. */
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50:8080/track.mp3"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "http://10.0.0.8:49152/stream"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "http://172.20.1.1:8200/track.flac"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "http://127.0.0.1:1024/track"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "http://169.254.10.20:5000/track"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "HTTP://192.168.1.50:8080/track"));

    /* Порог.port и обычные HTTP-порты не считаются эфемерными. */
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50:1023/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50:80/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50:65536/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.168.1.50:999999999999999999/track"));

    /* Публичные веб-станции и IPv6 не блокируются этой эвристикой. */
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "https://radio.example:8080/live"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://192.169.1.50:8080/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://172.15.1.1:8080/track"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "http://[::1]:8080/track"));

    /* Явный DLNA-маркер распознаётся независимо от хоста, но не внутри
     * обычного имени станции. */
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "https://radio.example/dlna/track"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "https://radio.example/live?source=dlna"));
    assert(omnia_radio_favorites_url_is_temporary_dlna(
        "https://radio.example/live?dlna=1"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(
        "https://radio.example/dlna-radio"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna("ftp://192.168.1.50:8080/x"));
    assert(!omnia_radio_favorites_url_is_temporary_dlna(NULL));
    puts("[OK] temporary DLNA URL policy: local IPv4 ephemeral ports + explicit markers");
}

int main(void)
{
    test_json_escaping_and_mutations();
    test_import_validation_and_replace();
    test_capacity_limit_and_clear();
    test_playlist_m3u_batch_import();
    test_playlist_json_batch_import();
    test_playlist_star_levels();
    test_playlist_csv_batch_import();
    test_playlist_merge_import();
    test_url_key_dedup();
    test_move_and_lufs_request();
    test_temporary_dlna_url_policy();
    return 0;
}
