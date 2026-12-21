/* Exercise the real binary codec and dual-slot loader with only IDF mocked. */
#define OMNIA_RADIO_STORAGE_PATH "/tmp/omnia-radio-store-test"
#include "../src/esp32/web/omnia_radio_favorites_store.c"
#include <assert.h>
#include <sys/stat.h>

static omnia_radio_favorites_t list, loaded;

/* Старый слот с URL длиннее компактной записи (500 Б > FAV_URL_CAP 384):
 * контрольная сумма считается по СЫРЫМ байтам файла (streaming), поэтому
 * целостность проходит, а в RAM сохранается усечение до 383 Б — плейлист
 * не теряется целиком. */
static void legacy_long_url_fixture(void)
{
    char url[501];
    memcpy(url, "https://long.example/stream?q=", 30);
    memset(url + 30, 'a', 500 - 30);
    url[500] = '\0';
    const char *name = "Long One";
    const size_t n = strlen(name), u = strlen(url);

    uint8_t lengths[4];
    put_le16(lengths, (uint16_t)n);
    put_le16(lengths + 2, (uint16_t)u);
    uint32_t hash = 2166136261U;
    hash = hash_byte(hash, 1U); /* count = 1 (LE u16) */
    hash = hash_byte(hash, 0U);
    hash = hash_byte(hash, 1U); /* star = 1 (v2) */
    for (size_t i = 0; i < 4; ++i) hash = hash_byte(hash, lengths[i]);
    for (size_t i = 0; i < n; ++i) hash = hash_byte(hash, (uint8_t)name[i]);
    for (size_t i = 0; i < u; ++i) hash = hash_byte(hash, (uint8_t)url[i]);

    uint8_t header[RADIO_FAVORITES_HEADER_SIZE] = {0};
    memcpy(header, s_magic, sizeof(s_magic));
    put_le16(header + 8, RADIO_FAVORITES_VERSION);
    put_le16(header + 10, 1);
    put_le32(header + 12, 77);
    put_le32(header + 16, hash);
    FILE *file = fopen(RADIO_FAVORITES_SLOT0, "wb");
    assert(file && fwrite(header, 1, sizeof(header), file) == sizeof(header));
    const uint8_t star = 1;
    assert(fwrite(&star, 1, 1, file) == 1);
    assert(fwrite(lengths, 1, 4, file) == 4);
    assert(fwrite(name, 1, n, file) == n);
    assert(fwrite(url, 1, u, file) == u);
    assert(fclose(file) == 0);
}

static void legacy_fixture(void)
{
    uint8_t header[RADIO_FAVORITES_HEADER_SIZE] = {0};
    memcpy(header, s_magic, sizeof(s_magic));
    put_le16(header + 8, 1);
    put_le16(header + 10, (uint16_t)list.count);
    put_le32(header + 12, 41);
    put_le32(header + 16, favorites_checksum(&list, 1));
    FILE *file = fopen(RADIO_FAVORITES_SLOT0, "wb");
    assert(file && fwrite(header, 1, sizeof(header), file) == sizeof(header));
    for (size_t i = 0; i < list.count; ++i) {
        uint8_t lengths[4];
        size_t n = strlen(list.items[i].name), u = strlen(list.items[i].url);
        put_le16(lengths, (uint16_t)n); put_le16(lengths + 2, (uint16_t)u);
        assert(fwrite(lengths, 1, 4, file) == 4);
        assert(fwrite(list.items[i].name, 1, n, file) == n);
        assert(fwrite(list.items[i].url, 1, u, file) == u);
    }
    assert(fclose(file) == 0);
}
int main(void)
{
    (void)mkdir(OMNIA_RADIO_STORAGE_PATH, 0700);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    assert(omnia_radio_favorites_upsert(&list, "Legacy One", "https://one.example"));
    assert(omnia_radio_favorites_upsert(&list, "Legacy Two", "https://two.example"));
    legacy_fixture();
    assert(omnia_radio_favorites_store_init() == ESP_OK);
    const omnia_radio_favorites_t *current = omnia_radio_favorites_store_get();
    assert(current->count == 2 && current->items[0].starred && current->items[1].starred);
    assert(s_generation == 41 && s_active_slot == 0);
    list = *current;
    assert(omnia_radio_favorites_set_star(&list, "https://two.example", false));
    assert(omnia_radio_favorites_store_save(&list) == ESP_OK);
    uint32_t generation = 0;
    assert(load_slot(RADIO_FAVORITES_SLOT1, &loaded, &generation));
    assert(generation == 42 && loaded.items[0].starred && !loaded.items[1].starred);
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK && s_active_slot == 1);
    /* A torn write or flipped star bit must not destroy the previous slot. */
    FILE *file = fopen(RADIO_FAVORITES_SLOT1, "r+b");
    assert(file && fseek(file, RADIO_FAVORITES_HEADER_SIZE, SEEK_SET) == 0);
    assert(fputc(0, file) != EOF && fclose(file) == 0);
    assert(!load_slot(RADIO_FAVORITES_SLOT1, &loaded, &generation));
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK && s_active_slot == 0);
    assert(s_favorites.count == 2 && s_favorites.items[1].starred);
    file = fopen(RADIO_FAVORITES_SLOT1, "wb");
    assert(file && fputc('O', file) != EOF && fclose(file) == 0);
    assert(!load_slot(RADIO_FAVORITES_SLOT1, &loaded, &generation));
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1);
    puts("[OK] v1 migration, v2 star persistence/checksum, dual-slot corruption fallback");

    /* ---- LUFS sidecar: компактный trim-файл (список остаётся v2) ---- */
    memset(&list, 0, sizeof(list));
    assert(omnia_radio_favorites_upsert(&list, "One", "https://one.example/x"));
    assert(omnia_radio_favorites_upsert(&list, "Two", "https://two.example/y"));
    /* §Часть2: новая станция неоткалибрована — маркер INT8_MAX, а не 0
     * (0 теперь легальная калибровка 0.0 дБ). */
    assert(list.items[0].lufs_trim_half_db == INT8_MAX);
    assert(list.items[1].lufs_trim_half_db == INT8_MAX);
    assert(omnia_radio_favorites_store_save(&list) == ESP_OK);
    /* Trim пишется sidecar-файлом, а не перезаписью всего плейлиста. */
    assert(omnia_radio_favorites_store_set_trim("https://one.example/x", -7) == ESP_OK);
    assert(omnia_radio_favorites_store_set_trim("https://two.example/y", 12) == ESP_OK);
    assert(omnia_radio_favorites_store_set_trim("https://missing.example", 5) ==
           ESP_ERR_NOT_FOUND);
    current = omnia_radio_favorites_store_get();
    assert(current->items[0].lufs_trim_half_db == -7);
    assert(current->items[1].lufs_trim_half_db == 12);

    /* Формат sidecar: оба слота существуют (чередование), ≤18 КиБ; в самом
     * новом по generation — magic OMNIALU1, версия 1 и ровно 2 записи. */
    struct stat side_st;
    assert(stat(RADIO_LUFS_SLOT0, &side_st) == 0 && side_st.st_size <= 18 * 1024);
    assert(stat(RADIO_LUFS_SLOT1, &side_st) == 0 && side_st.st_size <= 18 * 1024);
    uint8_t h0[20], h1[20];
    file = fopen(RADIO_LUFS_SLOT0, "rb");
    assert(file && fread(h0, 1, sizeof(h0), file) == sizeof(h0) && fclose(file) == 0);
    file = fopen(RADIO_LUFS_SLOT1, "rb");
    assert(file && fread(h1, 1, sizeof(h1), file) == sizeof(h1) && fclose(file) == 0);
    assert(memcmp(h0, "OMNIALU1", 8) == 0 && h0[8] == 1U);
    assert(memcmp(h1, "OMNIALU1", 8) == 0 && h1[8] == 1U);
    const uint32_t gen0 = (uint32_t)h0[12] | ((uint32_t)h0[13] << 8) |
                          ((uint32_t)h0[14] << 16) | ((uint32_t)h0[15] << 24);
    const uint32_t gen1 = (uint32_t)h1[12] | ((uint32_t)h1[13] << 8) |
                          ((uint32_t)h1[14] << 16) | ((uint32_t)h1[15] << 24);
    const uint8_t *newest = (gen1 > gen0) ? h1 : h0;
    assert((newest[10] | ((unsigned)newest[11] << 8)) == 2U);

    /* Перезагрузка: trim переживает её по station_id (hash). */
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK);
    current = omnia_radio_favorites_store_get();
    assert(current->count == 2U);
    assert(current->items[0].lufs_trim_half_db == -7);
    assert(current->items[1].lufs_trim_half_db == 12);

    /* После store_save (publish) trim НЕ слетают: sidecar пере-накладывается. */
    list = *current;
    assert(omnia_radio_favorites_set_star(&list, "https://two.example/y", true));
    assert(omnia_radio_favorites_store_save(&list) == ESP_OK);
    current = omnia_radio_favorites_store_get();
    assert(current->items[0].lufs_trim_half_db == -7);
    assert(current->items[1].lufs_trim_half_db == 12);

    /* §Часть2: сброс из UI шлёт маркер INT8_MAX («не откалибрована») —
     * станция принимает маркер, в sidecar не пишется и переживает
     * перезагрузку как маркер (дефолт upsert). */
    assert(omnia_radio_favorites_store_set_trim("https://one.example/x",
                                                INT8_MAX) == ESP_OK);
    current = omnia_radio_favorites_store_get();
    assert(current->items[0].lufs_trim_half_db == INT8_MAX);
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK);
    current = omnia_radio_favorites_store_get();
    assert(current->items[0].lufs_trim_half_db == INT8_MAX);
    assert(current->items[1].lufs_trim_half_db == 12);

    /* Точный 0.0 дБ — легальная калибровка: пишется в sidecar (в отличие
     * от маркера) и переживает перезагрузку. */
    assert(omnia_radio_favorites_store_set_trim("https://one.example/x", 0) == ESP_OK);
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK);
    current = omnia_radio_favorites_store_get();
    assert(current->items[0].lufs_trim_half_db == 0);
    assert(current->items[1].lufs_trim_half_db == 12);

    /* Слоты чередуются (активный переключается при каждой записи). */
    assert(s_lufs_active_slot == 0U || s_lufs_active_slot == 1U);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    puts("[OK] LUFS sidecar: 9 B/запись, перезагрузка по hash, overlay после save");

    /* ---- Старый длинный URL + откат RAM-копии через store_reload ---- */
    legacy_long_url_fixture();
    s_loaded = false;
    assert(omnia_radio_favorites_store_init() == ESP_OK);
    assert(s_generation == 77 && s_active_slot == 0);
    const omnia_radio_favorites_t *cur = omnia_radio_favorites_store_get();
    assert(cur && cur->count == 1 && cur->items[0].starred);
    assert(strlen(cur->items[0].url) == OMNIA_RADIO_FAV_URL_CAP - 1U);
    assert(strncmp(cur->items[0].url, "https://long.example/stream?q=", 30) == 0);
    for (size_t i = 30; i < OMNIA_RADIO_FAV_URL_CAP - 1U; ++i)
        assert(cur->items[0].url[i] == 'a'); /* хвост усечён без мусора */
    /* Имитация частично разобранного replace: счётчик обнулён, активный
     * слот Flash не тронут — reload восстанавливает список. */
    omnia_radio_favorites_t *live = (omnia_radio_favorites_t *)cur;
    live->count = 0;
    assert(omnia_radio_favorites_store_reload() == ESP_OK);
    assert(live->count == 1 && live->items[0].starred);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    puts("[OK] legacy long-URL slot: streaming checksum, усечение 383 Б, reload");
}
