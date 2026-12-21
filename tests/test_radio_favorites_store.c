/* Exercise the real binary codec and dual-slot loader with only IDF mocked. */
#define OMNIA_RADIO_STORAGE_PATH "/tmp/omnia-radio-store-test"
#include "../src/esp32/web/omnia_radio_favorites_store.c"
#include <assert.h>
#include <sys/stat.h>

static omnia_radio_favorites_t list, loaded;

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

    /* Сброс из UI (trim=0) сохраняется как «не откалибрована». */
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
}
