/* Dual-slot SPIFFS persistence for radio favorites. */
#include "omnia_radio_favorites_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_spiffs.h"

#ifndef OMNIA_RADIO_STORAGE_PATH
#define OMNIA_RADIO_STORAGE_PATH "/spiffs"
#endif
#define RADIO_FAVORITES_SLOT0 OMNIA_RADIO_STORAGE_PATH "/radio-favorites-0.bin"
#define RADIO_FAVORITES_SLOT1 OMNIA_RADIO_STORAGE_PATH "/radio-favorites-1.bin"
#define RADIO_FAVORITES_HEADER_SIZE 20U
#define RADIO_FAVORITES_VERSION 2U

static const char *TAG = "radio_fav_store";
static const uint8_t s_magic[8] = {'O', 'M', 'N', 'I', 'A', 'F', 'V', '1'};
EXT_RAM_BSS_ATTR static omnia_radio_favorites_t s_favorites;
#define RADIO_PARTITION_PROBE_BYTES 1024U
static bool s_storage_ready;
static bool s_loaded;
static uint32_t s_generation;
static unsigned s_active_slot = 1U;

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8U));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8U) |
           ((uint32_t)p[2] << 16U) | ((uint32_t)p[3] << 24U);
}

static void put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8U);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8U);
    p[2] = (uint8_t)(value >> 16U);
    p[3] = (uint8_t)(value >> 24U);
}

static uint32_t hash_byte(uint32_t hash, uint8_t value)
{
    return (hash ^ value) * 16777619U;
}

static uint32_t favorites_checksum(const omnia_radio_favorites_t *favorites, uint16_t version)
{
    uint32_t hash = 2166136261U;
    hash = hash_byte(hash, (uint8_t)favorites->count);
    hash = hash_byte(hash, (uint8_t)(favorites->count >> 8U));
    for (size_t i = 0U; i < favorites->count; ++i) {
        const omnia_radio_favorite_t *item = &favorites->items[i];
        if (version >= 2U) hash = hash_byte(hash, item->starred ? 1U : 0U);
        const size_t name_len = strlen(item->name);
        const size_t url_len = strlen(item->url);
        hash = hash_byte(hash, (uint8_t)name_len);
        hash = hash_byte(hash, (uint8_t)(name_len >> 8U));
        hash = hash_byte(hash, (uint8_t)url_len);
        hash = hash_byte(hash, (uint8_t)(url_len >> 8U));
        for (size_t j = 0U; j < name_len; ++j)
            hash = hash_byte(hash, (uint8_t)item->name[j]);
        for (size_t j = 0U; j < url_len; ++j)
            hash = hash_byte(hash, (uint8_t)item->url[j]);
    }
    return hash;
}

static bool read_exact(FILE *file, void *dst, size_t len)
{
    return file && dst && fread(dst, 1U, len, file) == len;
}

static bool load_slot(const char *path, omnia_radio_favorites_t *out,
                      uint32_t *generation)
{
    if (!path || !out || !generation) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;

    bool valid = false;
    uint8_t header[RADIO_FAVORITES_HEADER_SIZE];
    memset(out, 0, sizeof(*out));
    if (!read_exact(file, header, sizeof(header)) ||
        memcmp(header, s_magic, sizeof(s_magic)) != 0 ||
        (get_le16(&header[8]) != 1U &&
         get_le16(&header[8]) != RADIO_FAVORITES_VERSION)) goto done;

    const uint16_t version = get_le16(&header[8]);
    const uint16_t count = get_le16(&header[10]);
    const uint32_t file_generation = get_le32(&header[12]);
    const uint32_t expected_checksum = get_le32(&header[16]);
    if (count > OMNIA_RADIO_FAVORITES_MAX) goto done;

    for (uint16_t i = 0U; i < count; ++i) {
        uint8_t star = version == 1U ? 1U : 0U;
        if (version >= 2U && (!read_exact(file, &star, 1U) || star > 1U)) goto done;
        uint8_t lengths[4];
        if (!read_exact(file, lengths, sizeof(lengths))) goto done;
        const uint16_t name_len = get_le16(lengths);
        const uint16_t url_len = get_le16(&lengths[2]);
        if (name_len == 0U || name_len >= OMNIA_RADIO_STATION_CAP ||
            url_len == 0U || url_len >= OMNIA_RADIO_URL_CAP) goto done;

        char name[OMNIA_RADIO_STATION_CAP];
        char url[OMNIA_RADIO_URL_CAP];
        if (!read_exact(file, name, name_len) || !read_exact(file, url, url_len) ||
            memchr(name, '\0', name_len) != NULL || memchr(url, '\0', url_len) != NULL) {
            goto done;
        }
        name[name_len] = '\0';
        url[url_len] = '\0';
        if (!omnia_radio_favorites_upsert(out, name, url) ||
            out->count != (size_t)i + 1U) goto done;
        out->items[i].starred = star != 0U; /* Preserve the old favorites on migration. */
    }

    if (fgetc(file) != EOF || ferror(file) ||
        favorites_checksum(out, version) != expected_checksum) goto done;
    *generation = file_generation;
    valid = true;

done:
    (void)fclose(file);
    return valid;
}

static bool generation_is_newer(uint32_t lhs, uint32_t rhs)
{
    return (int32_t)(lhs - rhs) > 0;
}

static bool storage_partition_is_erased(void)
{
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "storage");
    if (!partition) return false;

    uint8_t *s_partition_probe = heap_caps_malloc(
        RADIO_PARTITION_PROBE_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_partition_probe) return false;

    bool erased = true;
    for (size_t offset = 0U; offset < partition->size;) {
        size_t chunk = partition->size - offset;
        if (chunk > RADIO_PARTITION_PROBE_BYTES) chunk = RADIO_PARTITION_PROBE_BYTES;
        if (esp_partition_read(partition, offset, s_partition_probe, chunk) != ESP_OK) {
            erased = false;
            break;
        }
        for (size_t i = 0U; i < chunk; ++i) {
            if (s_partition_probe[i] != 0xffU) {
                erased = false;
                break;
            }
        }
        if (!erased) break;
        offset += chunk;
    }
    heap_caps_free(s_partition_probe);
    return erased;
}

esp_err_t omnia_radio_favorites_store_init(void)
{
    if (s_storage_ready && s_loaded) return ESP_OK;
    if (!s_storage_ready) {
        esp_vfs_spiffs_conf_t config = {
            .base_path = "/spiffs",
            .partition_label = "storage",
            .max_files = 2,
            /* Never erase an existing partition just because it cannot mount. */
            .format_if_mount_failed = false,
        };
        esp_err_t err = esp_vfs_spiffs_register(&config);
        if (err != ESP_OK) {
            if (!storage_partition_is_erased()) {
                ESP_LOGE(TAG, "SPIFFS mount failed; preserving non-erased storage: %s",
                         esp_err_to_name(err));
                return err;
            }
            ESP_LOGW(TAG, "blank storage partition; formatting SPIFFS for first use");
            config.format_if_mount_failed = true;
            err = esp_vfs_spiffs_register(&config);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "SPIFFS mount after first-use format failed: %s",
                         esp_err_to_name(err));
                return err;
            }
        }
        s_storage_ready = true;
    }

    uint32_t generation0 = 0U;
    uint32_t generation1 = 0U;
    /* Один рабочий буфер и «перечитывание» победителя: сначала читаем slot0,
     * потом slot1 поверх него (поколение slot0 уже сохранено). Если по
     * поколению новее slot0 — перечитываем его ещё раз. Никаких вторых
     * статических копий списка на 550 КиБ PSRAM. */
    bool valid0 = load_slot(RADIO_FAVORITES_SLOT0, &s_favorites, &generation0);
    const bool valid1 = load_slot(RADIO_FAVORITES_SLOT1, &s_favorites, &generation1);
    if (valid1 && (!valid0 || generation_is_newer(generation1, generation0))) {
        s_generation = generation1;
        s_active_slot = 1U;
    } else if (valid0) {
        if (!load_slot(RADIO_FAVORITES_SLOT0, &s_favorites, &generation0)) {
            ESP_LOGE(TAG, "favorites slot 0 failed to reload; starting empty");
            memset(&s_favorites, 0, sizeof(s_favorites));
            generation0 = 0U;
        }
        s_generation = generation0;
        s_active_slot = 0U;
    } else {
        memset(&s_favorites, 0, sizeof(s_favorites));
        s_generation = 0U;
        /* First save writes slot zero; the other slot remains untouched. */
        s_active_slot = 1U;
        ESP_LOGI(TAG, "no valid favorites file; starting with an empty list");
    }
    s_loaded = true;
    ESP_LOGI(TAG, "loaded %u radio favorites (slot %u, generation %lu)",
             (unsigned)s_favorites.count, s_active_slot,
             (unsigned long)s_generation);
    return ESP_OK;
}

const omnia_radio_favorites_t *omnia_radio_favorites_store_get(void)
{
    return (s_storage_ready && s_loaded) ? &s_favorites : NULL;
}

esp_err_t omnia_radio_favorites_store_save(const omnia_radio_favorites_t *favorites)
{
    if (!s_storage_ready || !s_loaded || !favorites) return ESP_ERR_INVALID_STATE;
    /* Валидация без копии: список приходит уже нормализованным (upsert/replace),
     * а сама запись — один последовательный проход по одному файлу-слоту. */
    if (!omnia_radio_favorites_validate(favorites))
        return ESP_ERR_INVALID_ARG;

    const unsigned target_slot = (s_active_slot == 0U) ? 1U : 0U;
    const char *path = target_slot == 0U ? RADIO_FAVORITES_SLOT0 : RADIO_FAVORITES_SLOT1;
    const uint32_t next_generation = s_generation + 1U;
    uint8_t header[RADIO_FAVORITES_HEADER_SIZE] = {0};
    memcpy(header, s_magic, sizeof(s_magic));
    put_le16(&header[8], RADIO_FAVORITES_VERSION);
    put_le16(&header[10], (uint16_t)favorites->count);
    put_le32(&header[12], next_generation);
    put_le32(&header[16], favorites_checksum(favorites, RADIO_FAVORITES_VERSION));

    FILE *file = fopen(path, "wb");
    if (!file) {
        ESP_LOGE(TAG, "cannot open favorites slot %u", target_slot);
        return ESP_FAIL;
    }
    bool ok = fwrite(header, 1U, sizeof(header), file) == sizeof(header);
    for (size_t i = 0U; ok && i < favorites->count; ++i) {
        const omnia_radio_favorite_t *item = &favorites->items[i];
        const size_t name_len = strlen(item->name);
        const size_t url_len = strlen(item->url);
        uint8_t lengths[4];
        put_le16(lengths, (uint16_t)name_len);
        put_le16(&lengths[2], (uint16_t)url_len);
        const uint8_t star = item->starred ? 1U : 0U;
        ok = fwrite(&star, 1U, 1U, file) == 1U &&
             fwrite(lengths, 1U, sizeof(lengths), file) == sizeof(lengths) &&
             fwrite(item->name, 1U, name_len, file) == name_len &&
             fwrite(item->url, 1U, url_len, file) == url_len;
    }
    if (fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (!ok) {
        (void)remove(path);
        ESP_LOGE(TAG, "failed to write favorites slot %u", target_slot);
        return ESP_FAIL;
    }

    s_favorites = *favorites;
    s_generation = next_generation;
    s_active_slot = target_slot;
    ESP_LOGI(TAG, "saved %u radio favorites (generation %lu)",
             (unsigned)s_favorites.count, (unsigned long)s_generation);
    return ESP_OK;
}
