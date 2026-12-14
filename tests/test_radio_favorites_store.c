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
    puts("[OK] v1 migration, v2 star persistence/checksum, dual-slot corruption fallback");
}
