/* Dual-slot SPIFFS persistence for radio favorites. */
#include "omnia_radio_favorites_store.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "omnia_station_id.h" /* FNV-1a 64: ключ LUFS-sidecar по URL станции */
#include "omnia_lufs.h"       /* OMNIA_LUFS_TRIM_*: рамки trim-записей */

#ifndef OMNIA_RADIO_STORAGE_PATH
#define OMNIA_RADIO_STORAGE_PATH "/spiffs"
#endif
#define RADIO_FAVORITES_SLOT0 OMNIA_RADIO_STORAGE_PATH "/radio-favorites-0.bin"
#define RADIO_FAVORITES_SLOT1 OMNIA_RADIO_STORAGE_PATH "/radio-favorites-1.bin"
#define RADIO_FAVORITES_HEADER_SIZE 20U
#define RADIO_FAVORITES_VERSION 2U
/* LUFS-sidecar: та же двухслотовая схема, но компактные записи
 * [station_id: u64][trim: i8] только для ОТКАЛИБРОВАННЫХ станций (в т.ч.
 * точный 0.0 дБ); маркер INT8_MAX («не откалибрована») не пишется —
 * ≤9 КиБ на 1024 станции, поэтому запись переживает стриминг. */
#define RADIO_LUFS_SLOT0 OMNIA_RADIO_STORAGE_PATH "/radio-lufs-0.bin"
#define RADIO_LUFS_SLOT1 OMNIA_RADIO_STORAGE_PATH "/radio-lufs-1.bin"
#define RADIO_LUFS_HEADER_SIZE 20U
#define RADIO_LUFS_VERSION 1U
#define RADIO_LUFS_ENTRY_SIZE 9U

static const char *TAG = "radio_fav_store";
static const uint8_t s_magic[8] = {'O', 'M', 'N', 'I', 'A', 'F', 'V', '1'};
static const uint8_t s_lufs_magic[8] = {'O', 'M', 'N', 'I', 'A', 'L', 'U', '1'};
EXT_RAM_BSS_ATTR static omnia_radio_favorites_t s_favorites;
#define RADIO_PARTITION_PROBE_BYTES 1024U
static bool s_storage_ready;
static bool s_loaded;
static uint32_t s_generation;
static unsigned s_active_slot = 1U;
/* Рекурсивный мьютекс единой RAM-копии: httpd-задача правит структуру
 * (upsert/remove/move/replace/импорт), декодер ходит по списку и пишет
 * trim-байт (store_set_trim). Рекурсивный — обработчики веба берут лок на
 * весь разбор/правку, а store_save/store_set_trim вкладываются внутрь. */
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buffer;
/* Дебаунс полного перезаписа списка во Flash (5000 мс): RAM-правка
 * (move/star/remove/импорт) публикуется мгновенно, а слот пишет РОВНО
 * один раз фоновая задача (tskIDLE_PRIORITY + 2, Core 0) — серия
 * перестановок ↑/↓ не гоняет ~3.5-секундный rewrite на каждое нажатие. */
#define RADIO_FAVORITES_FLUSH_DELAY_US (5000 * 1000)
static volatile bool s_dirty;
static esp_timer_handle_t s_save_timer;
static TaskHandle_t s_flush_task;
static void favorites_flush_task(void *arg);
static void favorites_save_timer_cb(void *arg);
static void favorites_shutdown_handler(void);
static esp_err_t store_save_to(const omnia_radio_favorites_t *favorites,
                               bool publish_ram);
/* Состояние LUFS-sidecar — тоже в Octal PSRAM: нулевой рост внутреннего SRAM. */
EXT_RAM_BSS_ATTR static uint32_t s_lufs_generation;
EXT_RAM_BSS_ATTR static unsigned s_lufs_active_slot = 1U;

static bool generation_is_newer(uint32_t lhs, uint32_t rhs);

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

static uint32_t hash_update(uint32_t hash, const uint8_t *data, size_t len)
{
    for (size_t i = 0U; i < len; ++i) hash = hash_byte(hash, data[i]);
    return hash;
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

/* ---------------- LUFS-sidecar (station_id + trim, двух слота) ------------- */

static uint64_t get_le64(const uint8_t *p)
{
    uint64_t value = 0U;
    for (int i = 7; i >= 0; --i) value = (value << 8U) | p[i];
    return value;
}

static void put_le64(uint8_t *p, uint64_t value)
{
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(value >> (i * 8));
}

/* Штамп поколения слота: header-only, для выбора победителя двух слотов. */
static bool lufs_peek(const char *path, uint32_t *generation)
{
    if (!path || !generation) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint8_t header[RADIO_LUFS_HEADER_SIZE];
    const bool ok = read_exact(file, header, sizeof(header)) &&
                    memcmp(header, s_lufs_magic, sizeof(s_lufs_magic)) == 0 &&
                    get_le16(&header[8]) == RADIO_LUFS_VERSION;
    if (ok) *generation = get_le32(&header[12]);
    (void)fclose(file);
    return ok;
}

/* Применение записей sidecar к RAM-списку: только станции, которые ещё
 * есть в плейлисте (чужие/удалённые id просто отбрасываются). Контрольная
 * сумма копится по тем же байтам, что и при записи. */
static bool lufs_apply_file(const char *path)
{
    if (!path) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool valid = false;
    uint8_t header[RADIO_LUFS_HEADER_SIZE];
    if (!read_exact(file, header, sizeof(header)) ||
        memcmp(header, s_lufs_magic, sizeof(s_lufs_magic)) != 0 ||
        get_le16(&header[8]) != RADIO_LUFS_VERSION) goto done;
    const uint16_t count = get_le16(&header[10]);
    const uint32_t expected = get_le32(&header[16]);
    if (count > OMNIA_RADIO_FAVORITES_MAX) goto done;
    uint32_t hash = 2166136261U;
    hash = hash_byte(hash, (uint8_t)count);
    hash = hash_byte(hash, (uint8_t)(count >> 8U));
    for (uint16_t i = 0U; i < count; ++i) {
        uint8_t entry[RADIO_LUFS_ENTRY_SIZE];
        if (!read_exact(file, entry, sizeof(entry))) goto done;
        for (size_t k = 0U; k < RADIO_LUFS_ENTRY_SIZE; ++k)
            hash = hash_byte(hash, entry[k]);
        const int8_t trim = (int8_t)entry[8];
        if (trim < OMNIA_LUFS_TRIM_MIN_HALF || trim > OMNIA_LUFS_TRIM_MAX_HALF)
            goto done;
        const uint64_t id = get_le64(entry);
        for (size_t j = 0U; j < s_favorites.count; ++j) {
            if (omnia_station_id_hash(s_favorites.items[j].url) == id) {
                s_favorites.items[j].lufs_trim_half_db = trim;
                break;
            }
        }
    }
    if (fgetc(file) != EOF || ferror(file) || hash != expected) goto done;
    valid = true;
done:
    (void)fclose(file);
    return valid;
}

/* Запись sidecar из RAM-копии: только откалиброванные trim текущего списка
 * (все, кроме маркера INT8_MAX — 0.0 дБ пишется и переживает перезагрузку).
 * Порядок записей = порядок списка (и для checksum, и для файла). */
static esp_err_t lufs_save(void)
{
    uint16_t count = 0U;
    for (size_t i = 0U; i < s_favorites.count; ++i)
        if (s_favorites.items[i].lufs_trim_half_db != INT8_MAX) ++count;

    uint32_t hash = 2166136261U;
    hash = hash_byte(hash, (uint8_t)count);
    hash = hash_byte(hash, (uint8_t)(count >> 8U));
    for (size_t i = 0U; i < s_favorites.count; ++i) {
        const int8_t trim = s_favorites.items[i].lufs_trim_half_db;
        if (trim == INT8_MAX) continue; /* ещё не откалибрована */
        uint8_t entry[RADIO_LUFS_ENTRY_SIZE];
        put_le64(entry, omnia_station_id_hash(s_favorites.items[i].url));
        entry[8] = (uint8_t)trim;
        for (size_t k = 0U; k < RADIO_LUFS_ENTRY_SIZE; ++k)
            hash = hash_byte(hash, entry[k]);
    }

    const unsigned target_slot = (s_lufs_active_slot == 0U) ? 1U : 0U;
    const char *path = target_slot == 0U ? RADIO_LUFS_SLOT0 : RADIO_LUFS_SLOT1;
    const uint32_t next_generation = s_lufs_generation + 1U;
    uint8_t header[RADIO_LUFS_HEADER_SIZE] = {0};
    memcpy(header, s_lufs_magic, sizeof(s_lufs_magic));
    put_le16(&header[8], RADIO_LUFS_VERSION);
    put_le16(&header[10], count);
    put_le32(&header[12], next_generation);
    put_le32(&header[16], hash);

    FILE *file = fopen(path, "wb");
    if (!file) {
        ESP_LOGE(TAG, "cannot open LUFS slot %u", target_slot);
        return ESP_FAIL;
    }
    bool ok = fwrite(header, 1U, sizeof(header), file) == sizeof(header);
    uint8_t entries[64U * RADIO_LUFS_ENTRY_SIZE];
    uint16_t written = 0U;
    while (ok && written < count) {
        uint16_t filled = 0U;
        uint16_t seen = 0U;
        const uint16_t take = (uint16_t)(count - written) > 64U
            ? 64U : (uint16_t)(count - written);
        for (size_t i = 0U; i < s_favorites.count && filled < take; ++i) {
            const int8_t trim = s_favorites.items[i].lufs_trim_half_db;
            if (trim == INT8_MAX) continue; /* маркер в sidecar не пишется */
            if (seen >= written) {
                put_le64(&entries[(size_t)filled * RADIO_LUFS_ENTRY_SIZE],
                         omnia_station_id_hash(s_favorites.items[i].url));
                entries[(size_t)filled * RADIO_LUFS_ENTRY_SIZE + 8U] = (uint8_t)trim;
                ++filled;
            }
            ++seen;
        }
        ok = filled > 0U &&
             fwrite(entries, RADIO_LUFS_ENTRY_SIZE, filled, file) == filled;
        written = (uint16_t)(written + filled);
    }
    if (fflush(file) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (!ok) {
        (void)remove(path);
        ESP_LOGE(TAG, "failed to write LUFS slot %u", target_slot);
        return ESP_FAIL;
    }
    s_lufs_generation = next_generation;
    s_lufs_active_slot = target_slot;
    return ESP_OK;
}

/* Победитель двух слотов применяется к RAM-списку (после загрузки списка). */
static void lufs_load(void)
{
    uint32_t generation0 = 0U;
    uint32_t generation1 = 0U;
    const bool valid0 = lufs_peek(RADIO_LUFS_SLOT0, &generation0);
    const bool valid1 = lufs_peek(RADIO_LUFS_SLOT1, &generation1);
    const char *winner = NULL;
    if (valid0 && valid1) {
        if (generation_is_newer(generation1, generation0)) {
            winner = RADIO_LUFS_SLOT1;
            s_lufs_generation = generation1;
            s_lufs_active_slot = 1U;
        } else {
            winner = RADIO_LUFS_SLOT0;
            s_lufs_generation = generation0;
            s_lufs_active_slot = 0U;
        }
    } else if (valid0) {
        winner = RADIO_LUFS_SLOT0;
        s_lufs_generation = generation0;
        s_lufs_active_slot = 0U;
    } else if (valid1) {
        winner = RADIO_LUFS_SLOT1;
        s_lufs_generation = generation1;
        s_lufs_active_slot = 1U;
    }
    if (winner && !lufs_apply_file(winner))
        ESP_LOGW(TAG, "LUFS sidecar failed to apply; trims stay as loaded");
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

    /* Контрольная сумма считается по СЫРЫМ байтам файла по мере чтения
     * (тот же FNV-1a, что favorites_checksum, но без построения строки):
     * так слоты, записанные при большой записи URL (до 1024 Б), проходят
     * проверку целостности, хотя в RAM сохранается компактное усечение
     * до FAV_URL_CAP. Порядок байт совпадает с форматом: star, lengths,
     * name, url. */
    uint32_t hash = 2166136261U;
    hash = hash_byte(hash, (uint8_t)count);
    hash = hash_byte(hash, (uint8_t)(count >> 8U));

    for (uint16_t i = 0U; i < count; ++i) {
        uint8_t star = version == 1U ? 1U : 0U;
        if (version >= 2U && (!read_exact(file, &star, 1U) || star > 1U)) goto done;
        if (version >= 2U) hash = hash_byte(hash, star);
        uint8_t lengths[4];
        if (!read_exact(file, lengths, sizeof(lengths))) goto done;
        hash = hash_update(hash, lengths, sizeof(lengths));
        const uint16_t name_len = get_le16(lengths);
        const uint16_t url_len = get_le16(&lengths[2]);
        /* Потолок имени — компактная запись; потолок URL — формат-потолок
         * старого большого элемента (OMNIA_RADIO_URL_CAP): длиннее в файлах
         * не бывает, в RAM усекается ниже. */
        if (name_len == 0U || name_len >= OMNIA_RADIO_FAV_NAME_CAP ||
            url_len == 0U || url_len >= OMNIA_RADIO_URL_CAP) goto done;

        char name[OMNIA_RADIO_FAV_NAME_CAP];
        char url[OMNIA_RADIO_URL_CAP];
        if (!read_exact(file, name, name_len) || !read_exact(file, url, url_len) ||
            memchr(name, '\0', name_len) != NULL || memchr(url, '\0', url_len) != NULL) {
            goto done;
        }
        hash = hash_update(hash, (const uint8_t *)name, name_len);
        hash = hash_update(hash, (const uint8_t *)url, url_len);
        name[name_len] = '\0';
        url[url_len] = '\0';
        if (url_len >= OMNIA_RADIO_FAV_URL_CAP) {
            /* Старый сверхдлинный URL: усечение хвоста сохраняет плейлист
             * целиком (сам URL без хвоста не проигрывается, но станция и
             * её ★/trim не теряются). */
            url[OMNIA_RADIO_FAV_URL_CAP - 1U] = '\0';
        }
        if (!omnia_radio_favorites_upsert(out, name, url) ||
            out->count != (size_t)i + 1U) goto done;
        out->items[i].starred = star != 0U; /* Preserve the old favorites on migration. */
    }

    if (fgetc(file) != EOF || ferror(file) || hash != expected_checksum)
        goto done;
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
    if (!s_lock) s_lock = xSemaphoreCreateRecursiveMutexStatic(&s_lock_buffer);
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
     * статических копий списка: единственная копия 1024 × 482 Б ≈ 482 КиБ
     * в Octal PSRAM. */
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
    /* LUFS-trim переживает перезагрузку в sidecar-файле (после списка:
     * применяется только к станциям, которые в нём есть). */
    lufs_load();
    s_loaded = true;
    ESP_LOGI(TAG, "loaded %u radio favorites (slot %u, generation %lu)",
             (unsigned)s_favorites.count, s_active_slot,
             (unsigned long)s_generation);
    /* Фоновый сброс dirty: задача fav_flash (tskIDLE_PRIORITY + 2, Core 0)
     * + одноразовый таймер дебаунса 5000 мс + shutdown-хендлер перезагрузки. */
    if (!s_flush_task) {
        if (xTaskCreatePinnedToCore(favorites_flush_task, "fav_flash", 4096,
                                    NULL, tskIDLE_PRIORITY + 2,
                                    &s_flush_task, 0) != pdPASS) {
            s_flush_task = NULL;
            ESP_LOGW(TAG, "favorites flush task not created; saves stay synchronous");
        }
    }
    if (!s_save_timer) {
        const esp_timer_create_args_t targs = {
            .callback = favorites_save_timer_cb,
            .name = "fav_save",
        };
        if (esp_timer_create(&targs, &s_save_timer) != ESP_OK) {
            s_save_timer = NULL;
            ESP_LOGW(TAG, "favorites debounce timer not created; saves stay synchronous");
        }
    }
    (void)esp_register_shutdown_handler(favorites_shutdown_handler);
    return ESP_OK;
}

const omnia_radio_favorites_t *omnia_radio_favorites_store_get(void)
{
    return (s_storage_ready && s_loaded) ? &s_favorites : NULL;
}

void omnia_radio_favorites_store_lock(void)
{
    if (s_lock) (void)xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void omnia_radio_favorites_store_unlock(void)
{
    if (s_lock) (void)xSemaphoreGiveRecursive(s_lock);
}

/* Откат RAM-копии из активного слота после сбоя разбора replace/импорта:
 * список в RAM писался по мере разбора и мог оказаться частичным, а активный
 * слот Flash всегда содержит последнюю успешную запись. */
esp_err_t omnia_radio_favorites_store_reload(void)
{
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;
    omnia_radio_favorites_store_lock();
    const char *active = s_active_slot == 0U ? RADIO_FAVORITES_SLOT0
                                             : RADIO_FAVORITES_SLOT1;
    const char *other = s_active_slot == 0U ? RADIO_FAVORITES_SLOT1
                                            : RADIO_FAVORITES_SLOT0;
    uint32_t generation = s_generation;
    bool ok = load_slot(active, &s_favorites, &generation);
    unsigned slot = s_active_slot;
    if (!ok) {
        ok = load_slot(other, &s_favorites, &generation);
        slot = s_active_slot == 0U ? 1U : 0U;
    }
    if (ok) {
        s_generation = generation;
        s_active_slot = slot;
        lufs_load(); /* trim-поля в RAM затёр load_slot — наложить заново */
        ESP_LOGW(TAG, "favorites reloaded from slot %u after failed parse "
                      "(generation %lu)", slot, (unsigned long)s_generation);
    } else {
        memset(&s_favorites, 0, sizeof(s_favorites));
        ESP_LOGE(TAG, "favorites reload failed; RAM copy is empty");
    }
    omnia_radio_favorites_store_unlock();
    return ok ? ESP_OK : ESP_FAIL;
}

/* Запись списка в слот Flash + публикация поколения/слота/sidecar.
 * publish_ram=false — фоновая запись по СНИМКУ: RAM-копия (s_favorites)
 * уже содержит самое свежее состояние, перетирать её снимком нельзя. */
static esp_err_t store_save_to(const omnia_radio_favorites_t *favorites,
                               bool publish_ram)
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

    /* Публикация под мьютексом: копия в RAM (только синхронный вызов —
     * у фонового снимка RAM уже свежее), поколение/слот и наложение
     * sidecar (lufs_load читает файлы SPIFFS — конкурирует с lufs_save
     * декодера) должны атомарно увидеть читатели. Сама flash-запись выше
     * идёт без лока: структуру она не меняет, а блокировка на секунды
     * (сотни КиБ) остановила бы декодер. */
    omnia_radio_favorites_store_lock();
    if (publish_ram && favorites != &s_favorites) s_favorites = *favorites;
    s_generation = next_generation;
    s_active_slot = target_slot;
    /* Список мог прийти с маркерами INT8_MAX (replace-импорт) — заново
     * накладываем sidecar: калибровка станций не теряется при реордерах. */
    lufs_load();
    omnia_radio_favorites_store_unlock();
    ESP_LOGI(TAG, "saved %u radio favorites (generation %lu)",
             (unsigned)s_favorites.count, (unsigned long)s_generation);
    return ESP_OK;
}

esp_err_t omnia_radio_favorites_store_save(const omnia_radio_favorites_t *favorites)
{
    return store_save_to(favorites, true);
}

/* ---- Дебаунс Flash-записи: dirty-флаг + одноразовый таймер 5000 мс ---- */

/* Фоновая запись: снимок списка под локом (мс), сам rewrite — вне лока,
 * чтобы httpd-задача не ждала ~3.5 с на каждую правку. Единственный
 * писатель файлов списка — эта задача (веб больше не зовёт store_save). */
static void favorites_flush_now(void)
{
    if (!s_storage_ready || !s_loaded || !s_dirty) return;
    s_dirty = false;
    omnia_radio_favorites_store_lock();
    omnia_radio_favorites_t *snap =
        heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap) *snap = s_favorites;
    omnia_radio_favorites_store_unlock();
    if (!snap) {
        /* PSRAM недоступна — пишем напрямую под локом (правки подождут). */
        omnia_radio_favorites_store_lock();
        (void)store_save_to(&s_favorites, false);
        omnia_radio_favorites_store_unlock();
        return;
    }
    const esp_err_t err = store_save_to(snap, false);
    heap_caps_free(snap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "deferred favorites save failed: %s", esp_err_to_name(err));
    }
}

static void favorites_flush_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        favorites_flush_now();
    }
}

static void favorites_save_timer_cb(void *arg)
{
    (void)arg;
    /* Только нотификация: запись (секунды) идёт в fav_flash, а не в
     * esp_timer-задаче с её высоким приоритетом. */
    if (s_flush_task) xTaskNotifyGive(s_flush_task);
}

void omnia_radio_favorites_store_mark_dirty(void)
{
    if (!s_storage_ready || !s_loaded) return;
    s_dirty = true;
    if (!s_save_timer || !s_flush_task) {
        /* Таймер/задача не подняты — немедленно, как раньше. */
        favorites_flush_now();
        return;
    }
    (void)esp_timer_stop(s_save_timer);            /* перезапуск окна */
    (void)esp_timer_start_once(s_save_timer, RADIO_FAVORITES_FLUSH_DELAY_US);
}

void omnia_radio_favorites_store_flush_if_dirty(void)
{
    if (!s_dirty) return;
    if (s_save_timer) (void)esp_timer_stop(s_save_timer);
    favorites_flush_now();
}

/* Перезагрузка/выключение: shutdown-хендлер esp_restart() принудительно
 * сбрасывает dirty до потери питания (см. store_init). */
static void favorites_shutdown_handler(void)
{
    omnia_radio_favorites_store_flush_if_dirty();
}

esp_err_t omnia_radio_favorites_store_set_trim(const char *url, int8_t half_db)
{
    if (!s_storage_ready || !s_loaded || !url || !url[0]) return ESP_ERR_INVALID_STATE;
    /* INT8_MAX (127) — маркер «сбросить калибровку»: в RAM станция становится
     * неоткалиброванной, из sidecar её запись удаляется (см. lufs_save). */
    if (half_db != INT8_MAX &&
        (half_db < OMNIA_LUFS_TRIM_MIN_HALF || half_db > OMNIA_LUFS_TRIM_MAX_HALF))
        return ESP_ERR_INVALID_ARG;
    /* Под мьютексом: итерация по списку и trim-байт не должны наткнуться
     * на структурную правку (memmove/remove) из httpd-задачи, а запись
     * sidecar — на lufs_save/lufs_load параллельного сохранения списка. */
    omnia_radio_favorites_store_lock();
    esp_err_t result = ESP_ERR_NOT_FOUND;
    for (size_t i = 0U; i < s_favorites.count; ++i) {
        if (strcmp(s_favorites.items[i].url, url) != 0) continue;
        if (s_favorites.items[i].lufs_trim_half_db == half_db) {
            result = ESP_OK;
        } else {
            s_favorites.items[i].lufs_trim_half_db = half_db;
            /* Компактная запись (≤9 КиБ): переживает стриминг, в отличие от
             * полного перезаписа списка на 1024 станции. */
            result = lufs_save();
        }
        break;
    }
    omnia_radio_favorites_store_unlock();
    return result;
}
