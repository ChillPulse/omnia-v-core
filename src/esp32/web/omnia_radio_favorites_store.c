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
/* Индекс порядка показа: перестановка (move) не трогает основной слот
 * (~240 КиБ на 499 станций, секунды rewrite с отключённым кэшем — DEC FLAC
 * 8 → 54 мс, просадка пула I2S), а пишет один файл ~2 КиБ:
 *   magic(8) version(2) count(2) generation(4) list_generation(4) crc32(4)
 *   + u16 order[1024] (LE; хвост после count — 0xFFFF).
 * order[i] — номер станции в основном файле, показываемой на месте i.
 * list_generation — поколение основного слота, к которому относится индекс:
 * файл, оставшийся от прежнего списка с тем же count (обрыв питания между
 * двумя записями), иначе прошёл бы и CRC, и проверку перестановки. */
#define RADIO_ORDER_SLOT0 OMNIA_RADIO_STORAGE_PATH "/radio-order-0.bin"
#define RADIO_ORDER_SLOT1 OMNIA_RADIO_STORAGE_PATH "/radio-order-1.bin"
#define RADIO_ORDER_HEADER_SIZE 24U
#define RADIO_ORDER_VERSION 1U
#define RADIO_ORDER_FILE_SIZE \
    (RADIO_ORDER_HEADER_SIZE + OMNIA_RADIO_FAVORITES_MAX * sizeof(uint16_t))
/* Основной слот при компакции пишется ОДНИМ крупным непрерывным буфером
 * (32 КиБ в s_chunk, EXT_RAM_BSS_ATTR) без прежних пауз 512 Б + 65 мс:
 * полная запись слота теперь редкость (только компакция журнала, массовый
 * импорт или очистка), а одиночные правки дописываются в radio-delta.log.
 * Между порциями буфера — лишь yield (0 тиков), чтобы задача fav_flash не
 * голодала; индекс radio-order-N.bin (~2 КиБ) пишется одной порцией. */
#define RADIO_FAVORITES_CHUNK_BYTES 32768U
/* Дописываемый журнал одиночных правок radio-delta.log: одна запись =
 * заголовок 24 Б (magic, base_generation, op, CRC32) + полезная нагрузка
 * 488 Б (имя/URL станции) = 512 Б ровно. При загрузке записи с
 * base_generation == поколению основного слота накатываются по порядку,
 * битый хвост (CRC/обрыв питания) отбрасывается. Компакция — после 32. */
#define RADIO_DELTA_LOG OMNIA_RADIO_STORAGE_PATH "/radio-delta.log"
#define RADIO_DELTA_HEADER_SIZE 24U
#define RADIO_DELTA_PAYLOAD_SIZE 488U
#define RADIO_DELTA_RECORD_SIZE (RADIO_DELTA_HEADER_SIZE + RADIO_DELTA_PAYLOAD_SIZE)
#define RADIO_DELTA_OP_ADD    1U
#define RADIO_DELTA_OP_UPDATE 2U
#define RADIO_DELTA_OP_DELETE 3U
#define RADIO_DELTA_FLAG_STARRED      0x01U
#define RADIO_DELTA_FLAG_HAS_POSITION 0x02U
#define RADIO_DELTA_COMPACT_OPS 32U

static const char *TAG = "radio_fav_store";
static const uint8_t s_magic[8] = {'O', 'M', 'N', 'I', 'A', 'F', 'V', '1'};
static const uint8_t s_lufs_magic[8] = {'O', 'M', 'N', 'I', 'A', 'L', 'U', '1'};
static const uint8_t s_order_magic[8] = {'O', 'M', 'N', 'I', 'A', 'O', 'R', '1'};
static const uint8_t s_delta_magic[8] = {'O', 'M', 'N', 'I', 'A', 'D', 'L', '1'};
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
static volatile bool s_dirty;        /* нужна полная компакция в основной слот
                                        * (импорт/очистка/32 записи журнала/сбой
                                        * дописывания); одиночные правки dirty НЕ
                                        * ставят — они уже в radio-delta.log */
/* Только trim-байты сброшены (lufs_reset_all): основной слот НЕ переписывается
 * (trim в него не входит) — в фоне fav_flash пишется лишь radio-lufs-N.bin. */
static volatile bool s_lufs_dirty;
static volatile bool s_order_dirty;  /* изменился только порядок — индекс */
static esp_timer_handle_t s_save_timer;
static TaskHandle_t s_flush_task;
static void favorites_flush_task(void *arg);
static void favorites_save_timer_cb(void *arg);
static void favorites_shutdown_handler(void);
static esp_err_t store_save_to(const omnia_radio_favorites_t *favorites,
                               bool publish_ram);
static void delta_replay(void);      /* накат radio-delta.log при загрузке */
static esp_err_t delta_append(uint8_t op, uint8_t flags, const char *name,
                              const char *url, bool starred,
                              uint16_t display_index);
/* Состояние LUFS-sidecar — тоже в Octal PSRAM: нулевой рост внутреннего SRAM. */
EXT_RAM_BSS_ATTR static uint32_t s_lufs_generation;
EXT_RAM_BSS_ATTR static unsigned s_lufs_active_slot = 1U;
/* s_order[i] — номер станции RAM-списка (место показа i) в активном основном
 * слоте; s_order_count — число станций в этом слоте. Под s_lock. */
EXT_RAM_BSS_ATTR static uint16_t s_order[OMNIA_RADIO_FAVORITES_MAX];
EXT_RAM_BSS_ATTR static size_t s_order_count;
EXT_RAM_BSS_ATTR static uint32_t s_order_generation;
EXT_RAM_BSS_ATTR static unsigned s_order_active_slot; /* ставит order_load_raw() */
EXT_RAM_BSS_ATTR static omnia_radio_favorite_t s_order_swap; /* order_apply() */
/* Буферы записи: образ индекса и кусок основного слота. Под s_flush_lock. */
EXT_RAM_BSS_ATTR static uint8_t s_order_file[RADIO_ORDER_FILE_SIZE];
EXT_RAM_BSS_ATTR static uint8_t s_chunk[RADIO_FAVORITES_CHUNK_BYTES];
/* Рабочий буфер одной записи журнала (512 Б) — строго в Octal PSRAM:
 * сборка/накат записи идут и из httpd-задачи, и при загрузке. */
EXT_RAM_BSS_ATTR static uint8_t s_delta_record[RADIO_DELTA_RECORD_SIZE];
/* Сколько записей журнала уже дописано поверх активного основного слота
 * (base_generation == s_generation). Под s_lock; сброс — при компакции. */
EXT_RAM_BSS_ATTR static uint32_t s_journal_ops;
/* Единственный писатель файлов: фоновая задача либо принудительный сброс
 * (перезагрузка, «Забыть сеть»). Порядок захвата: s_flush_lock → s_lock. */
static SemaphoreHandle_t s_flush_lock;
static StaticSemaphore_t s_flush_lock_buffer;
static volatile bool s_list_writing; /* основной слот сейчас пишется
                                        * (компакция): одиночные правки в это
                                        * окно ставят s_dirty — следующая
                                        * компакция подхватит их из RAM */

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

/* Штамп поколения слота (LUFS и порядок: magic@0, версия@8, поколение@12):
 * header-only, для выбора победителя двух слотов. */
static bool slot_peek(const char *path, const uint8_t magic[8], uint16_t version,
                      uint32_t *generation)
{
    if (!path || !generation) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint8_t header[16];
    const bool ok = read_exact(file, header, sizeof(header)) &&
                    memcmp(header, magic, 8U) == 0 &&
                    get_le16(&header[8]) == version;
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
    const bool valid0 = slot_peek(RADIO_LUFS_SLOT0, s_lufs_magic,
                                  RADIO_LUFS_VERSION, &generation0);
    const bool valid1 = slot_peek(RADIO_LUFS_SLOT1, s_lufs_magic,
                                  RADIO_LUFS_VERSION, &generation1);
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

/* ------------------ Индекс порядка показа (radio-order-N) ------------------ */

/* CRC-32 (IEEE 802.3), побитово: 2 КиБ раз в перестановку — таблица не нужна. */
static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0U; i < len; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
    return crc;
}

/* s_order[0..count-1] содержит каждый номер 0..count-1 ровно один раз. */
static bool order_is_permutation(size_t count)
{
    uint32_t seen[OMNIA_RADIO_FAVORITES_MAX / 32U] = {0};
    if (count > OMNIA_RADIO_FAVORITES_MAX) return false;
    for (size_t i = 0U; i < count; ++i) {
        const uint16_t at = s_order[i];
        const uint32_t bit = 1UL << (at % 32U);
        if (at >= count || (seen[at / 32U] & bit) != 0U) return false;
        seen[at / 32U] |= bit;
    }
    return true;
}

/* Порядок показа == порядок записей основного слота на count станций. */
static void order_identity(size_t count)
{
    for (size_t i = 0U; i < OMNIA_RADIO_FAVORITES_MAX; ++i) s_order[i] = (uint16_t)i;
    s_order_count = count;
}

/* Перестановка s_favorites по s_order на месте (по циклам, без второй копии
 * списка в 482 КиБ): items[i] = прежний items[s_order[i]]. */
static void order_apply(void)
{
    uint32_t placed[OMNIA_RADIO_FAVORITES_MAX / 32U] = {0};
    for (size_t start = 0U; start < s_favorites.count; ++start) {
        if ((placed[start / 32U] & (1UL << (start % 32U))) != 0U) continue;
        s_order_swap = s_favorites.items[start];
        size_t at = start;
        for (;;) {
            const size_t from = s_order[at];
            placed[at / 32U] |= 1UL << (at % 32U);
            if (from == start) break;
            s_favorites.items[at] = s_favorites.items[from];
            at = from;
        }
        s_favorites.items[at] = s_order_swap;
    }
}

/* Читает слот порядка прямо в s_order. false — файла нет, он битый (CRC),
 * относится к другому списку (count/поколение) либо это не перестановка. */
static bool order_read_slot(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool valid = false;
    uint8_t header[RADIO_ORDER_HEADER_SIZE];
    if (!read_exact(file, header, sizeof(header)) ||
        memcmp(header, s_order_magic, sizeof(s_order_magic)) != 0 ||
        get_le16(&header[8]) != RADIO_ORDER_VERSION) goto done;
    uint32_t crc = crc32_update(0xFFFFFFFFU, header, 20U);
    for (size_t at = 0U; at < OMNIA_RADIO_FAVORITES_MAX;) {
        uint8_t block[128];
        if (!read_exact(file, block, sizeof(block))) goto done;
        crc = crc32_update(crc, block, sizeof(block));
        for (size_t k = 0U; k < sizeof(block); k += 2U)
            s_order[at++] = get_le16(&block[k]);
    }
    if (fgetc(file) != EOF || (crc ^ 0xFFFFFFFFU) != get_le32(&header[20])) goto done;
    valid = get_le16(&header[10]) == s_favorites.count &&
            get_le32(&header[16]) == s_generation &&
            order_is_permutation(s_favorites.count);
done:
    (void)fclose(file);
    return valid;
}

/* После загрузки основного слота: читает более новый годный индекс в s_order
 * (индексы — в основной файл, list_generation == поколению слота), битый
 * уступает второму слоту, а без годных — тождественный порядок файла.
 * Накладывает индекс вызывающий (order_apply): сначала порядок основного
 * слота, затем накат radio-delta.log уже в пространстве показа. */
static void order_load_raw(void)
{
    uint32_t generation[2] = {0U, 0U};
    const bool seen[2] = {
        slot_peek(RADIO_ORDER_SLOT0, s_order_magic, RADIO_ORDER_VERSION, &generation[0]),
        slot_peek(RADIO_ORDER_SLOT1, s_order_magic, RADIO_ORDER_VERSION, &generation[1]),
    };
    const unsigned newest =
        seen[1] && (!seen[0] || generation_is_newer(generation[1], generation[0]))
            ? 1U : 0U;
    s_order_generation = generation[newest];
    s_order_active_slot = seen[newest] ? newest : 1U;
    for (unsigned i = 0U; i < 2U; ++i) {
        const unsigned slot = i == 0U ? newest : 1U - newest;
        if (!seen[slot] ||
            !order_read_slot(slot == 0U ? RADIO_ORDER_SLOT0 : RADIO_ORDER_SLOT1)) continue;
        s_order_active_slot = slot;
        s_order_count = s_favorites.count;
        return;
    }
    order_identity(s_favorites.count);
    if (seen[0] || seen[1])
        ESP_LOGW(TAG, "no order index matches the list; using the file order");
}

/* Индекс порядка для активного основного слота на file_count станций: один
 * файл ~2 КиБ одной записью. Вызывается под s_flush_lock. Если состав списка
 * успел измениться, s_order уже не про этот файл — не пишем ничего: прежний
 * индекс остаётся в силе, а следом уйдёт полная запись со своим индексом. */
static esp_err_t order_save(size_t file_count)
{
    omnia_radio_favorites_store_lock();
    if (s_dirty || s_order_count != file_count || s_favorites.count != file_count ||
        !order_is_permutation(file_count)) {
        omnia_radio_favorites_store_unlock();
        return ESP_OK;
    }
    s_order_dirty = false;
    memset(s_order_file, 0xFF, sizeof(s_order_file));
    for (size_t i = 0U; i < file_count; ++i)
        put_le16(&s_order_file[RADIO_ORDER_HEADER_SIZE + i * 2U], s_order[i]);
    const uint32_t list_generation = s_generation;
    omnia_radio_favorites_store_unlock();

    const unsigned target_slot = (s_order_active_slot == 0U) ? 1U : 0U;
    const char *path = target_slot == 0U ? RADIO_ORDER_SLOT0 : RADIO_ORDER_SLOT1;
    const uint32_t next_generation = s_order_generation + 1U;
    memcpy(s_order_file, s_order_magic, sizeof(s_order_magic));
    put_le16(&s_order_file[8], RADIO_ORDER_VERSION);
    put_le16(&s_order_file[10], (uint16_t)file_count);
    put_le32(&s_order_file[12], next_generation);
    put_le32(&s_order_file[16], list_generation);
    uint32_t crc = crc32_update(0xFFFFFFFFU, s_order_file, 20U);
    crc = crc32_update(crc, &s_order_file[RADIO_ORDER_HEADER_SIZE],
                       sizeof(s_order_file) - RADIO_ORDER_HEADER_SIZE);
    put_le32(&s_order_file[20], crc ^ 0xFFFFFFFFU);

    const int64_t started_us = esp_timer_get_time();
    FILE *file = fopen(path, "wb");
    bool ok = file != NULL &&
              fwrite(s_order_file, 1U, sizeof(s_order_file), file) == sizeof(s_order_file);
    if (file && fflush(file) != 0) ok = false;
    if (file && fclose(file) != 0) ok = false;
    if (!ok) {
        (void)remove(path);
        s_order_dirty = true;   /* повторит следующая правка или сброс */
        ESP_LOGE(TAG, "failed to write order slot %u", target_slot);
        return ESP_FAIL;
    }
    s_order_generation = next_generation;
    s_order_active_slot = target_slot;
    ESP_LOGI(TAG, "saved order of %u stations: %u B in %lu us (slot %u)",
             (unsigned)file_count, (unsigned)sizeof(s_order_file),
             (unsigned long)(esp_timer_get_time() - started_us), target_slot);
    return ESP_OK;
}

/* ------------------ Журнал одиночных правок (radio-delta.log) ------------ */
/*
 * Одна запись (512 Б ровно): заголовок 24 Б —
 *   magic(8) base_generation(4) op(1) flags(1) reserved(2)
 *   payload_len(2) reserved(2) crc32(4)
 * + полезная нагрузка 488 Б: name_len(2) url_len(2) starred(1) reserved(1)
 * display_index(2) name[96] url[384].
 * CRC32 (IEEE, как у radio-order) считается по заголовку без поля CRC
 * (первые 20 Б) и полезной нагрузке. flags: бит0 — starred, бит1 —
 * display_index задан (move как UPDATE с позицией показа).
 * Записи дописываются в конец файла; при загрузке накатываются только
 * записи с base_generation == поколению активного основного слота
 * (чужие — пропуск), а битый/оборванный хвост останавливает накат:
 * уже применённые правки сохраняются, сломанная отбрасывается.
 * Рабочий буфер s_delta_record — строго EXT_RAM_BSS_ATTR. */

static uint32_t delta_record_crc(const uint8_t *record)
{
    uint32_t crc = crc32_update(0xFFFFFFFFU, record, 20U);
    crc = crc32_update(crc, record + RADIO_DELTA_HEADER_SIZE,
                       RADIO_DELTA_PAYLOAD_SIZE);
    return crc ^ 0xFFFFFFFFU;
}

/* Перед первой записью журнала поверх основного слота: незаписанный индекс
 * порядка (s_order_dirty от move при пустом журнале) должен лечь на Flash
 * поверх ТОГО ЖЕ основного файла, иначе при загрузке порядок применится
 * не к тому списку. Не удалось — полная компакция (s_dirty). */
static void delta_sync_order(void)
{
    if (s_journal_ops != 0U || !s_order_dirty) return;
    if (s_order_count == SIZE_MAX || s_order_count != s_favorites.count ||
        !order_is_permutation(s_order_count)) {
        s_dirty = true;
        return;
    }
    if (order_save(s_order_count) != ESP_OK) s_dirty = true;
}

static esp_err_t delta_append(uint8_t op, uint8_t flags, const char *name,
                              const char *url, bool starred,
                              uint16_t display_index)
{
    if (!url || !url[0]) return ESP_ERR_INVALID_ARG;
    const size_t name_len = name ? strlen(name) : 0U;
    const size_t url_len = strlen(url);
    if (name_len >= OMNIA_RADIO_FAV_NAME_CAP ||
        url_len == 0U || url_len >= OMNIA_RADIO_FAV_URL_CAP) {
        s_dirty = true;   /* не влезает в запись — поломаем через компакцию */
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *rec = s_delta_record;
    memset(rec, 0, RADIO_DELTA_RECORD_SIZE);
    memcpy(rec, s_delta_magic, sizeof(s_delta_magic));
    put_le32(rec + 8, s_generation);                    /* base_generation */
    rec[12] = op;
    rec[13] = (uint8_t)(flags | (starred ? RADIO_DELTA_FLAG_STARRED : 0U));
    put_le16(rec + 16, (uint16_t)RADIO_DELTA_PAYLOAD_SIZE);
    uint8_t *pay = rec + RADIO_DELTA_HEADER_SIZE;
    put_le16(pay, (uint16_t)name_len);
    put_le16(pay + 2, (uint16_t)url_len);
    pay[4] = starred ? 1U : 0U;
    put_le16(pay + 6, display_index);
    memcpy(pay + 8, name, name_len);
    memcpy(pay + 8 + OMNIA_RADIO_FAV_NAME_CAP, url, url_len);
    put_le32(rec + 20, delta_record_crc(rec));

    FILE *file = fopen(RADIO_DELTA_LOG, "ab");
    bool ok = file != NULL &&
              fwrite(rec, 1U, RADIO_DELTA_RECORD_SIZE, file) ==
                  RADIO_DELTA_RECORD_SIZE &&
              fflush(file) == 0;
    if (file && fclose(file) != 0) ok = false;
    if (!ok) {
        /* RAM-правка уже опубликована — долговечность обеспечит полная
         * компакция по s_dirty (она же сбросит битый хвост журнала). */
        s_dirty = true;
        ESP_LOGE(TAG, "radio-delta.log append failed; will compact");
        return ESP_FAIL;
    }
    ++s_journal_ops;
    if (s_list_writing || s_journal_ops >= RADIO_DELTA_COMPACT_OPS)
        s_dirty = true;   /* компакция: после 32 записей или если запись
                           * легла поверх уже пишущегося основного слота */
    return ESP_OK;
}

static int delta_find(const char *url)
{
    for (size_t i = 0U; i < s_favorites.count; ++i) {
        if (strcmp(s_favorites.items[i].url, url) == 0) return (int)i;
    }
    return -1;
}

/* Накат журнала на RAM-список ПОКАЗА (s_favorites уже после order_apply по
 * основному файлу) с параллельным ведением s_order (показ -> логический
 * список «основной файл + журнал»): add добавляет в конец показа и в конец
 * логического списка, delete вырезает из обоих, move-UPDATE двигает элемент
 * в показе (логические индексы не трогает). Чужая base_generation —
 * пропуск записи, битый CRC/невалидная операция — стоп (хвост отброшен). */
static void delta_replay(void)
{
    s_journal_ops = 0U;
    FILE *file = fopen(RADIO_DELTA_LOG, "rb");
    if (!file) return;
    uint32_t applied = 0U;
    size_t logical = s_favorites.count;   /* станций в «основной+журнал» */
    for (;;) {
        uint8_t *rec = s_delta_record;
        if (fread(rec, 1U, RADIO_DELTA_HEADER_SIZE, file) !=
            RADIO_DELTA_HEADER_SIZE) break;          /* конец/оборванный хвост */
        if (memcmp(rec, s_delta_magic, sizeof(s_delta_magic)) != 0) break;
        if (get_le16(rec + 16) != RADIO_DELTA_PAYLOAD_SIZE) break;
        if (fread(rec + RADIO_DELTA_HEADER_SIZE, 1U, RADIO_DELTA_PAYLOAD_SIZE,
                  file) != RADIO_DELTA_PAYLOAD_SIZE) break;   /* оборвана запись */
        if (delta_record_crc(rec) != get_le32(rec + 20)) break; /* битый хвост */
        if (get_le32(rec + 8) != s_generation) continue;   /* чужое поколение */
        const uint8_t op = rec[12];
        const uint8_t flags = rec[13];
        uint8_t *pay = rec + RADIO_DELTA_HEADER_SIZE;
        const uint16_t name_len = get_le16(pay);
        const uint16_t url_len = get_le16(pay + 2);
        const bool starred = (flags & RADIO_DELTA_FLAG_STARRED) != 0U;
        char name[OMNIA_RADIO_FAV_NAME_CAP];
        char url[OMNIA_RADIO_FAV_URL_CAP];
        if (url_len == 0U || url_len >= OMNIA_RADIO_FAV_URL_CAP ||
            name_len >= OMNIA_RADIO_FAV_NAME_CAP ||
            (op != RADIO_DELTA_OP_DELETE && name_len == 0U) ||
            memchr(pay + 8, '\0', name_len) != NULL ||
            memchr(pay + 8 + OMNIA_RADIO_FAV_NAME_CAP, '\0', url_len) != NULL) {
            break;   /* невалидная полезная нагрузка — хвост отброшен */
        }
        memcpy(name, pay + 8, name_len);
        name[name_len] = '\0';
        memcpy(url, pay + 8 + OMNIA_RADIO_FAV_NAME_CAP, url_len);
        url[url_len] = '\0';

        if (op == RADIO_DELTA_OP_ADD) {
            const int found = delta_find(url);
            if (!omnia_radio_favorites_upsert(&s_favorites, name, url)) break;
            const int at = found >= 0 ? found : (int)s_favorites.count - 1;
            s_favorites.items[at].starred = starred;
            if (found < 0) {
                if (s_order_count != logical) break;   /* рассинхрон индекса */
                s_order[s_order_count++] = (uint16_t)logical++;
            }
        } else if (op == RADIO_DELTA_OP_UPDATE) {
            const int at = delta_find(url);
            if (at < 0) break;
            memcpy(s_favorites.items[at].name, name, name_len + 1U);
            s_favorites.items[at].starred = starred;
            if ((flags & RADIO_DELTA_FLAG_HAS_POSITION) != 0U) {
                size_t pos = get_le16(pay + 6);
                if (pos >= s_favorites.count) pos = s_favorites.count - 1U;
                if (pos != (size_t)at) {
                    const omnia_radio_favorite_t moved = s_favorites.items[at];
                    const uint16_t entry = s_order[at];
                    if (pos > (size_t)at) {
                        memmove(&s_favorites.items[at], &s_favorites.items[at + 1],
                                (pos - (size_t)at) * sizeof(moved));
                        memmove(&s_order[at], &s_order[at + 1],
                                (pos - (size_t)at) * sizeof(entry));
                    } else {
                        memmove(&s_favorites.items[pos + 1U],
                                &s_favorites.items[pos],
                                ((size_t)at - pos) * sizeof(moved));
                        memmove(&s_order[pos + 1U], &s_order[pos],
                                ((size_t)at - pos) * sizeof(entry));
                    }
                    s_favorites.items[pos] = moved;
                    s_order[pos] = entry;
                }
            }
        } else if (op == RADIO_DELTA_OP_DELETE) {
            const int at = delta_find(url);
            if (at < 0) break;
            const uint16_t logical_at = s_order[at];
            if (!omnia_radio_favorites_remove(&s_favorites, url)) break;
            memmove(&s_order[at], &s_order[at + 1],
                    (s_order_count - (size_t)at - 1U) * sizeof(uint16_t));
            --s_order_count;
            for (size_t i = 0U; i < s_order_count; ++i) {
                if (s_order[i] > logical_at) --s_order[i];
            }
            --logical;
        } else {
            break;   /* неизвестный op — хвост отброшен */
        }
        ++applied;
    }
    (void)fclose(file);
    s_journal_ops = applied;
    if (applied > 0U) {
        ESP_LOGI(TAG, "radio-delta.log: replayed %lu records (base gen %lu)",
                 (unsigned long)applied, (unsigned long)s_generation);
    }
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
    if (!s_flush_lock)
        s_flush_lock = xSemaphoreCreateRecursiveMutexStatic(&s_flush_lock_buffer);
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
    order_load_raw();  /* индекс порядка поверх основного слота */
    order_apply();     /* порядок показа основного файла */
    delta_replay();    /* затем radio-delta.log поверх основного слота */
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
        order_load_raw();
        order_apply();
        delta_replay();
        /* Слот сейчас переписывает фоновая задача: s_order относится к прежнему
         * файлу, поэтому следующая перестановка пойдёт полной записью. */
        if (s_list_writing) s_order_count = SIZE_MAX;
        lufs_load(); /* trim-поля в RAM затёр load_slot — наложить заново */
        ESP_LOGW(TAG, "favorites reloaded from slot %u after failed parse "
                      "(generation %lu)", slot, (unsigned long)s_generation);
    } else {
        memset(&s_favorites, 0, sizeof(s_favorites));
        s_order_count = SIZE_MAX;
        s_journal_ops = 0U;
        ESP_LOGE(TAG, "favorites reload failed; RAM copy is empty");
    }
    omnia_radio_favorites_store_unlock();
    return ok ? ESP_OK : ESP_FAIL;
}

/* Потоковая запись основного слота при компакции через крупный непрерывный
 * буфер s_chunk (32 КиБ, RADIO_FAVORITES_CHUNK_BYTES): порции уходят без
 * пауз (между ними лишь yield 0 тиков), fflush() не даёт stdio их копить.
 * Прежнее растягивание 512 Б + 65 мс больше не нужно: полный слот пишется
 * редко, а одиночные правки идут записями radio-delta.log по 512 Б. */
typedef struct {
    FILE  *file;
    size_t fill;
    bool   ok;
} chunk_writer_t;

static void chunk_commit(chunk_writer_t *w)
{
    if (!w->ok || w->fill == 0U) return;
    w->ok = fwrite(s_chunk, 1U, w->fill, w->file) == w->fill &&
            fflush(w->file) == 0;
    w->fill = 0U;
    if (w->ok) vTaskDelay(pdMS_TO_TICKS(0));   /* yield между порциями */
}

static void chunk_put(chunk_writer_t *w, const void *data, size_t len)
{
    const uint8_t *src = data;
    while (w->ok && len > 0U) {
        const size_t room = sizeof(s_chunk) - w->fill;
        const size_t take = len < room ? len : room;
        memcpy(&s_chunk[w->fill], src, take);
        w->fill += take;
        src += take;
        len -= take;
        if (w->fill < sizeof(s_chunk)) continue;
        chunk_commit(w);
    }
}

static void flush_lock(void)
{
    if (s_flush_lock) (void)xSemaphoreTakeRecursive(s_flush_lock, portMAX_DELAY);
}

static void flush_unlock(void)
{
    if (s_flush_lock) (void)xSemaphoreGiveRecursive(s_flush_lock);
}

/* Запись списка в слот Flash (без публикации поколения). */
static esp_err_t list_write_slot(const omnia_radio_favorites_t *favorites,
                                 unsigned target_slot, uint32_t generation)
{
    const char *path = target_slot == 0U ? RADIO_FAVORITES_SLOT0 : RADIO_FAVORITES_SLOT1;
    uint8_t header[RADIO_FAVORITES_HEADER_SIZE] = {0};
    memcpy(header, s_magic, sizeof(s_magic));
    put_le16(&header[8], RADIO_FAVORITES_VERSION);
    put_le16(&header[10], (uint16_t)favorites->count);
    put_le32(&header[12], generation);
    put_le32(&header[16], favorites_checksum(favorites, RADIO_FAVORITES_VERSION));

    FILE *file = fopen(path, "wb");
    if (!file) {
        ESP_LOGE(TAG, "cannot open favorites slot %u", target_slot);
        return ESP_FAIL;
    }
    chunk_writer_t w = { .file = file, .fill = 0U, .ok = true };
    chunk_put(&w, header, sizeof(header));
    for (size_t i = 0U; w.ok && i < favorites->count; ++i) {
        const omnia_radio_favorite_t *item = &favorites->items[i];
        const size_t name_len = strlen(item->name);
        const size_t url_len = strlen(item->url);
        uint8_t prefix[5];
        prefix[0] = item->starred ? 1U : 0U;
        put_le16(&prefix[1], (uint16_t)name_len);
        put_le16(&prefix[3], (uint16_t)url_len);
        chunk_put(&w, prefix, sizeof(prefix));
        chunk_put(&w, item->name, name_len);
        chunk_put(&w, item->url, url_len);
    }
    chunk_commit(&w);
    if (fclose(file) != 0) w.ok = false;
    if (!w.ok) {
        (void)remove(path);
        ESP_LOGE(TAG, "failed to write favorites slot %u", target_slot);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Полная запись списка + публикация поколения/слота/sidecar и синхронизация
 * индекса порядка. publish_ram=false — фоновая запись по СНИМКУ: RAM-копия
 * (s_favorites) уже содержит самое свежее состояние, перетирать её снимком
 * нельзя; s_order при этом сброшен в исходный порядок в момент снимка. */
static esp_err_t store_save_to(const omnia_radio_favorites_t *favorites,
                               bool publish_ram)
{
    if (!s_storage_ready || !s_loaded || !favorites) return ESP_ERR_INVALID_STATE;
    /* Валидация без копии: список приходит уже нормализованным (upsert/replace),
     * а сама запись — один последовательный проход по одному файлу-слоту. */
    if (!omnia_radio_favorites_validate(favorites))
        return ESP_ERR_INVALID_ARG;

    flush_lock();
    s_list_writing = true;
    const size_t count = favorites->count;
    const unsigned target_slot = (s_active_slot == 0U) ? 1U : 0U;
    const uint32_t next_generation = s_generation + 1U;
    const int64_t started_us = esp_timer_get_time();
    const esp_err_t err = list_write_slot(favorites, target_slot, next_generation);

    /* Публикация под мьютексом: копия в RAM (только синхронный вызов —
     * у фонового снимка RAM уже свежее), поколение/слот и наложение
     * sidecar (lufs_load читает файлы SPIFFS — конкурирует с lufs_save
     * декодера) должны атомарно увидеть читатели. Сама flash-запись выше
     * идёт без лока: структуру она не меняет, а блокировка на секунды
     * (сотни КиБ) остановила бы декодер. */
    omnia_radio_favorites_store_lock();
    if (err == ESP_OK) {
        if (publish_ram) {
            if (favorites != &s_favorites) s_favorites = *favorites;
            order_identity(count);
        }
        s_generation = next_generation;
        s_active_slot = target_slot;
        /* Список мог прийти с маркерами INT8_MAX (replace-импорт) — заново
         * накладываем sidecar: калибровка станций не теряется при реордерах. */
        lufs_load();
        /* Компакция завершена: журнал поверх ПРЕЖНЕГО поколения сброшен
         * (до записи индекса порядка). Сбой ровно здесь безопасен: записи
         * со старым base_generation загрузка пропустит как чужие активному
         * поколению, а новый основной слот уже содержит всё целиком. */
        (void)remove(RADIO_DELTA_LOG);
        s_journal_ops = 0U;
    }
    s_list_writing = false;
    omnia_radio_favorites_store_unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved %u radio favorites (generation %lu) in %lu ms",
                 (unsigned)count, (unsigned long)next_generation,
                 (unsigned long)((esp_timer_get_time() - started_us) / 1000));
        /* Индекс прежнего поколения новый слот уже отверг бы сам; пишем
         * актуальный — вместе с перестановками, сделанными за время записи. */
        (void)order_save(count);
    }
    flush_unlock();
    return err;
}

esp_err_t omnia_radio_favorites_store_save(const omnia_radio_favorites_t *favorites)
{
    return store_save_to(favorites, true);
}

/* ---- Дебаунс Flash-записи: dirty-флаг + одноразовый таймер 5000 мс ---- */

/* Одна полная компакция: снимок списка под локом (мс) и запись основного
 * слота вне лока крупным непрерывным буфером; store_save_to при успехе
 * сбрасывает radio-delta.log и следом пишется индекс порядка. Вызывающий
 * держит s_flush_lock и НЕ держит s_lock. */
static esp_err_t favorites_compact_once(void)
{
    omnia_radio_favorites_store_lock();
    s_dirty = false;
    s_order_dirty = false;
    s_list_writing = true;
    /* С этого момента s_order отсчитывается от записываемого слота:
     * перестановки за время записи попадут в индекс, а не потеряются. */
    order_identity(s_favorites.count);
    omnia_radio_favorites_t *snap =
        heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t err;
    if (snap) {
        *snap = s_favorites;
        omnia_radio_favorites_store_unlock();
        err = store_save_to(snap, false);
        heap_caps_free(snap);
    } else {
        /* PSRAM недоступна — пишем напрямую под локом (правки подождут). */
        err = store_save_to(&s_favorites, false);
        omnia_radio_favorites_store_unlock();
    }
    if (err != ESP_OK) {
        /* Активным остался прежний слот: правка не потеряна — её повторит
         * следующий сброс, и обязательно полной записью (s_order к прежнему
         * слоту уже не относится); журнал при этом НЕ сброшен. */
        omnia_radio_favorites_store_lock();
        s_list_writing = false;
        s_dirty = true;
        omnia_radio_favorites_store_unlock();
        ESP_LOGE(TAG, "favorites compaction failed: %s", esp_err_to_name(err));
    }
    return err;
}

/* Фоновая запись. Одиночные правки уже долговечны в radio-delta.log —
 * делать нечего. Изменился только порядок (при пустом журнале) — индекс
 * ~2 КиБ. s_dirty (импорт/очистка), 32 записи журнала или битый порядок —
 * компакция; правки, пришедшие во время записи слота, ставят s_dirty
 * повторно, и компакция повторяется со свежим снимком RAM. */
static void favorites_flush_now(void)
{
    if (!s_storage_ready || !s_loaded) return;
    flush_lock();
    omnia_radio_favorites_store_lock();
    /* Сброс всех LUFS-замеров: trim-байты в основном слоте не живут —
     * пишем только sidecar, тем же фоновым потоком fav_flash. */
    if (s_lufs_dirty && lufs_save() == ESP_OK) s_lufs_dirty = false;
    const bool compact = s_dirty || s_journal_ops >= RADIO_DELTA_COMPACT_OPS;
    if (!compact && !s_order_dirty) {
        omnia_radio_favorites_store_unlock();
        flush_unlock();
        return;
    }
    if (!compact && s_order_count == s_favorites.count &&
        order_is_permutation(s_order_count)) {
        const size_t count = s_order_count;
        omnia_radio_favorites_store_unlock();
        (void)order_save(count);
        flush_unlock();
        return;
    }
    omnia_radio_favorites_store_unlock();

    esp_err_t err = favorites_compact_once();
    for (unsigned round = 0U; err == ESP_OK && round < 8U; ++round) {
        omnia_radio_favorites_store_lock();
        const bool again = s_dirty;
        omnia_radio_favorites_store_unlock();
        if (!again) break;
        err = favorites_compact_once();
    }
    flush_unlock();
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

static void favorites_schedule_flush(void)
{
    if (!s_save_timer || !s_flush_task) {
        /* Таймер/задача не подняты — немедленно, как раньше. */
        favorites_flush_now();
        return;
    }
    (void)esp_timer_stop(s_save_timer);            /* перезапуск окна */
    (void)esp_timer_start_once(s_save_timer, RADIO_FAVORITES_FLUSH_DELAY_US);
}

void omnia_radio_favorites_store_mark_dirty(void)
{
    if (!s_storage_ready || !s_loaded) return;
    s_dirty = true;
    favorites_schedule_flush();
}

static size_t favorites_index_of(const char *url)
{
    size_t i = 0U;
    while (i < s_favorites.count && strcmp(s_favorites.items[i].url, url) != 0) ++i;
    return i;
}

esp_err_t omnia_radio_favorites_store_move(const char *url, const char *before)
{
    if (!s_storage_ready || !s_loaded || !url) return ESP_ERR_INVALID_STATE;
    omnia_radio_favorites_store_lock();
    const size_t from = favorites_index_of(url);
    if (!omnia_radio_favorites_move(&s_favorites, url, before)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    const size_t to = favorites_index_of(url);
    if (to != from) {
        /* Тот же сдвиг для индекса порядка. */
        const uint16_t entry = s_order[from];
        if (to > from)
            memmove(&s_order[from], &s_order[from + 1U], (to - from) * sizeof(entry));
        else
            memmove(&s_order[to + 1U], &s_order[to], (from - to) * sizeof(entry));
        s_order[to] = entry;
        if (s_journal_ops > 0U) {
            /* Журнал уже открыт поверх основного слота: позиция показа
             * пишется UPDATE-записью журнала (индекс порядка относится к
             * основному файлу и поверх журнала без компакции неприменим). */
            const omnia_radio_favorite_t *item = &s_favorites.items[to];
            (void)delta_append(RADIO_DELTA_OP_UPDATE,
                               RADIO_DELTA_FLAG_HAS_POSITION,
                               item->name, item->url, item->starred,
                               (uint16_t)to);
        } else {
            s_order_dirty = true;
        }
    }
    omnia_radio_favorites_store_unlock();
    if ((to != from && s_order_dirty) || s_dirty) favorites_schedule_flush();
    return ESP_OK;
}

/* Единая серверная защита от дублей (п.5): добавление станции (ручной
 * ввод в «Своей станции», импорт через API) сравнивает URL по НОРМАЛИЗОВАННОМУ
 * ключу (http/https = один поток, хост в нижнем регистре, без завершающего
 * '/', см. omnia_radio_favorites_url_key). Повтор -> *duplicate = true и
 * ESP_OK БЕЗ изменения списка и mark_dirty (обработчик отвечает
 * duplicate:true, «Станция уже есть в плейлисте»); плейлист полон ->
 * ESP_ERR_NO_MEM; запись не прошла валидацию (имя/URL) -> ESP_ERR_INVALID_ARG.
 * Лок рекурсивный: можно вызывать и под уже взятым store-локом (web). */
esp_err_t omnia_radio_favorites_store_add(const char *name, const char *url,
                                          bool *duplicate)
{
    if (duplicate) *duplicate = false;
    if (!name || !url) return ESP_ERR_INVALID_ARG;
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;

    omnia_radio_favorites_store_lock();
    if (omnia_radio_favorites_find_url(&s_favorites, url) >= 0) {
        if (duplicate) *duplicate = true;
        omnia_radio_favorites_store_unlock();
        return ESP_OK;
    }
    /* Не сохраняем временные локальные потоковые ссылки как веб-радио. Это только
     * add: remove/rename/star и удаление старых записей остаются свободными. */
    if (omnia_radio_favorites_url_is_temporary_stream(url)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_INVALID_ARG;
    }
    if (s_favorites.count >= OMNIA_RADIO_FAVORITES_MAX) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NO_MEM;
    }
    delta_sync_order();   /* ожидающий индекс — на Flash до роста журнала */
    if (!omnia_radio_favorites_upsert(&s_favorites, name, url)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_INVALID_ARG;
    }
    /* Новая станция — конец показа и конец логического списка «основной +
     * журнал»: её логический индекс равен прежнему числу станций. */
    if (s_order_count == s_favorites.count - 1U) {
        s_order[s_order_count++] = (uint16_t)(s_favorites.count - 1U);
    } else {
        s_dirty = true;   /* порядок не велся — выровняет компакция */
    }
    {
        const omnia_radio_favorite_t *item =
            &s_favorites.items[s_favorites.count - 1U];
        (void)delta_append(RADIO_DELTA_OP_ADD, 0, item->name, item->url,
                           item->starred, 0);
    }
    omnia_radio_favorites_store_unlock();
    if (s_dirty) favorites_schedule_flush();
    return ESP_OK;
}

/* ---- Одиночные правки через журнал (rename/star/remove) ---- *
 * Каждая правка: RAM под локом + одна запись radio-delta.log (512 Б),
 * основной слот НЕ переписывается. Компакция — только по порогу 32
 * записи, сбою дописывания (s_dirty) или явному mark_dirty. ESP_OK
 * возвращается и при сбое дописывания: RAM уже консистентна, а
 * долговечность в этом случае обеспечит запланированная компакция. */

/* После журнала: взвести фоновый сброс, если компакция нужна (32 записи,
 * сбой append или правка посреди записи слота). Вызывается без лока. */
static void delta_schedule_if_needed(void)
{
    if (s_dirty) favorites_schedule_flush();
}

esp_err_t omnia_radio_favorites_store_rename(const char *url, const char *name)
{
    if (!url || !name) return ESP_ERR_INVALID_ARG;
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;
    omnia_radio_favorites_store_lock();
    const size_t at = favorites_index_of(url);
    if (at >= s_favorites.count) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    delta_sync_order();
    if (!omnia_radio_favorites_rename(&s_favorites, url, name)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_INVALID_ARG;
    }
    const omnia_radio_favorite_t *item = &s_favorites.items[at];
    (void)delta_append(RADIO_DELTA_OP_UPDATE, 0, item->name, item->url,
                       item->starred, 0);
    omnia_radio_favorites_store_unlock();
    delta_schedule_if_needed();
    return ESP_OK;
}

esp_err_t omnia_radio_favorites_store_set_star(const char *url, bool starred)
{
    if (!url) return ESP_ERR_INVALID_ARG;
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;
    omnia_radio_favorites_store_lock();
    const size_t at = favorites_index_of(url);
    if (at >= s_favorites.count) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    delta_sync_order();
    if (!omnia_radio_favorites_set_star(&s_favorites, url, starred)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    const omnia_radio_favorite_t *item = &s_favorites.items[at];
    (void)delta_append(RADIO_DELTA_OP_UPDATE, 0, item->name, item->url,
                       item->starred, 0);
    omnia_radio_favorites_store_unlock();
    delta_schedule_if_needed();
    return ESP_OK;
}

esp_err_t omnia_radio_favorites_store_remove(const char *url)
{
    if (!url) return ESP_ERR_INVALID_ARG;
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;
    omnia_radio_favorites_store_lock();
    const size_t at = favorites_index_of(url);
    if (at >= s_favorites.count) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    delta_sync_order();
    /* Запись — ДО удаления: url вызывающего может указывать внутрь
     * удаляемого элемента списка. */
    (void)delta_append(RADIO_DELTA_OP_DELETE, 0, "", url, false, 0);
    const bool order_valid = s_order_count == s_favorites.count;
    const uint16_t logical_at = order_valid ? s_order[at] : 0U;
    if (!omnia_radio_favorites_remove(&s_favorites, url)) {
        omnia_radio_favorites_store_unlock();
        return ESP_ERR_NOT_FOUND;
    }
    if (order_valid) {
        /* Тот же вырез в индексе порядка + сдвиг логических номеров. */
        memmove(&s_order[at], &s_order[at + 1U],
                (s_order_count - at - 1U) * sizeof(uint16_t));
        --s_order_count;
        for (size_t i = 0U; i < s_order_count; ++i) {
            if (s_order[i] > logical_at) --s_order[i];
        }
    } else {
        s_dirty = true;   /* порядок не велся — выровняет компакция */
    }
    omnia_radio_favorites_store_unlock();
    delta_schedule_if_needed();
    return ESP_OK;
}

/* Сброс ВСЕХ LUFS-замеров (п.5 UI «Сбросить все замеры»): каждому записанному
 * trim выставляется маркер INT8_MAX («не откалибрована»), *reset_count —
 * сколько станций реально сброшено. Основной слот не трогаем (trim-байты
 * живут только в sidecar) — radio-lufs-{0,1}.bin сохраняется в фоне fav_flash
 * (s_lufs_dirty → favorites_schedule_flush). Лок рекурсивный. */
esp_err_t omnia_radio_favorites_store_lufs_reset_all(size_t *reset_count)
{
    if (reset_count) *reset_count = 0U;
    if (!s_storage_ready || !s_loaded) return ESP_ERR_INVALID_STATE;

    omnia_radio_favorites_store_lock();
    size_t reset = 0U;
    for (size_t i = 0U; i < s_favorites.count; ++i) {
        if (s_favorites.items[i].lufs_trim_half_db == INT8_MAX) continue;
        s_favorites.items[i].lufs_trim_half_db = INT8_MAX;
        ++reset;
    }
    if (reset > 0U) {
        s_lufs_dirty = true;
        favorites_schedule_flush();   /* фоновая запись sidecar в fav_flash */
    }
    omnia_radio_favorites_store_unlock();
    if (reset_count) *reset_count = reset;
    return ESP_OK;
}

void omnia_radio_favorites_store_flush_if_dirty(void)
{
    if (!s_storage_ready || !s_loaded) return;
    if (s_save_timer) (void)esp_timer_stop(s_save_timer);
    /* Уже идущую фоновую запись дожидаемся: уйти в перезагрузку посреди
     * неё — потерять правку. Одиночные правки уже в radio-delta.log;
     * здесь досбрасываем компакцию/индекс/LUFS-sidecar, если висят. */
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
    /* Ищем запись по нормализованному URL (http/https эквивалентны, хост в
     * нижнем регистре, без хвостового '/') — та же нормализация, что и в
     * lufs_trim_lookup() и хранении плейлиста. */
    const int idx = omnia_radio_favorites_find_url(&s_favorites, url);
    if (idx >= 0 && (size_t)idx < s_favorites.count) {
        if (s_favorites.items[idx].lufs_trim_half_db == half_db) {
            result = ESP_OK;
        } else {
            s_favorites.items[idx].lufs_trim_half_db = half_db;
            /* Компактная запись (≤9 КиБ): переживает стриминг, в отличие от
             * полного перезаписа списка на 1024 станции. */
            result = lufs_save();
        }
    }
    omnia_radio_favorites_store_unlock();
    return result;
}
