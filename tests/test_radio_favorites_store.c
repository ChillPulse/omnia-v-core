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
/* ---- Индекс порядка radio-order-{0,1}.bin (чистый move без rewrite) ---- */

#define ORDER_TEST_STATIONS 499U   /* плейлист стенда */

static omnia_radio_favorites_t model;   /* эталон порядка — та же модель */
static uint8_t blob[4][600U * 1024U];

static size_t slurp(const char *path, uint8_t *out)
{
    FILE *file = fopen(path, "rb");
    if (!file) return 0U;
    const size_t n = fread(out, 1U, sizeof(blob[0]), file);
    assert(n < sizeof(blob[0]) && fclose(file) == 0);
    return n;
}

static void spit(const char *path, const uint8_t *data, size_t n)
{
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(data, 1U, n, file) == n && fclose(file) == 0);
}

static void reboot(void)
{
    s_loaded = false;
    s_dirty = s_order_dirty = s_lufs_dirty = false;
    memset(&s_favorites, 0xA5, sizeof(s_favorites));
    memset(s_order, 0xA5, sizeof(s_order));
    assert(omnia_radio_favorites_store_init() == ESP_OK);
}

static void expect_order(const omnia_radio_favorites_t *want)
{
    const omnia_radio_favorites_t *got = omnia_radio_favorites_store_get();
    assert(got->count == want->count);
    for (size_t i = 0U; i < want->count; ++i) {
        assert(strcmp(got->items[i].url, want->items[i].url) == 0);
        assert(strcmp(got->items[i].name, want->items[i].name) == 0);
        assert(got->items[i].starred == want->items[i].starred);
    }
}

static const char *url_at(size_t i)
{
    static char url[2][64];
    static unsigned turn;
    turn ^= 1U;
    (void)snprintf(url[turn], sizeof(url[turn]), "https://radio.example/%zu/stream", i);
    return url[turn];
}

static void move_both(const char *url, const char *before)
{
    assert(omnia_radio_favorites_move(&model, url, before));
    assert(omnia_radio_favorites_store_move(url, before) == ESP_OK);
}

/* Основной слот со снимком model + пустые файлы порядка. */
static void order_fixture(size_t stations)
{
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
    (void)remove(RADIO_ORDER_SLOT0); (void)remove(RADIO_ORDER_SLOT1);
    reboot();
    memset(&model, 0, sizeof(model));
    for (size_t i = 0U; i < stations; ++i) {
        char name[32];
        (void)snprintf(name, sizeof(name), "Station %zu", i);
        assert(omnia_radio_favorites_upsert(&model, name, url_at(i)));
        assert(omnia_radio_favorites_set_star(&model, url_at(i), i % 3U == 0U));
    }
    omnia_radio_favorites_store_lock();
    s_favorites = model;
    omnia_radio_favorites_store_unlock();
    /* Как на плате: правки только взводят таймер, а запись делает «фоновая
     * задача» — в тесте явный favorites_flush_now(). */
    s_flush_task = (TaskHandle_t)1;
    omnia_radio_favorites_store_mark_dirty();
    assert(s_dirty);
    favorites_flush_now();
    assert(!s_dirty);
}

static const char *newest_order_path(void)
{
    return s_order_active_slot == 0U ? RADIO_ORDER_SLOT0 : RADIO_ORDER_SLOT1;
}

/* Портит слот порядка и чинит (или нет) его CRC. */
static void patch_order(const char *path, size_t at, uint16_t value, bool fix_crc)
{
    const size_t n = slurp(path, blob[3]);
    assert(n == RADIO_ORDER_FILE_SIZE);
    put_le16(&blob[3][at], value);
    if (fix_crc) {
        uint32_t crc = crc32_update(0xFFFFFFFFU, blob[3], 20U);
        crc = crc32_update(crc, &blob[3][RADIO_ORDER_HEADER_SIZE],
                           n - RADIO_ORDER_HEADER_SIZE);
        put_le32(&blob[3][20], crc ^ 0xFFFFFFFFU);
    }
    spit(path, blob[3], n);
}

static void test_order_move_skips_main_slot(void)
{
    assert(crc32_update(0xFFFFFFFFU, (const uint8_t *)"123456789", 9U) ==
           (0xCBF43926U ^ 0xFFFFFFFFU));   /* эталонный вектор CRC-32 */
    assert(RADIO_ORDER_FILE_SIZE == 2072U);

    test_delay_calls = 0U;
    order_fixture(ORDER_TEST_STATIONS);
    /* Состав: основной слот при компакции пишется крупным непрерывным
     * буфером 32 КиБ без пауз — только yield (0 тиков) между порциями. */
    const size_t main_bytes = slurp(RADIO_FAVORITES_SLOT0, blob[0]);
    assert(main_bytes > 10U * 1024U);
    assert(RADIO_FAVORITES_CHUNK_BYTES == 32768U);
    assert(test_delay_calls ==
           (main_bytes + RADIO_FAVORITES_CHUNK_BYTES - 1U) /
               RADIO_FAVORITES_CHUNK_BYTES);
    assert(test_delay_last == 0U);
    /* …и сразу синхронизирован индекс: исходный порядок 0..count-1. */
    assert(slurp(newest_order_path(), blob[1]) == RADIO_ORDER_FILE_SIZE);
    assert(memcmp(blob[1], "OMNIAOR1", 8U) == 0);
    assert(get_le16(&blob[1][10]) == ORDER_TEST_STATIONS);
    for (size_t i = 0U; i < ORDER_TEST_STATIONS; ++i)
        assert(get_le16(&blob[1][RADIO_ORDER_HEADER_SIZE + i * 2U]) == i);
    reboot();
    expect_order(&model);

    /* LUFS-trim едет вместе со станцией (привязан к URL, не к месту). */
    assert(omnia_radio_favorites_store_set_trim(url_at(7U), -9) == ESP_OK);

    /* Серия перестановок: до сброса — ни одного байта на Flash, после —
     * только файл порядка; основной слот не тронут, пауз нет. */
    const unsigned slot_before = s_active_slot;
    const uint32_t generation_before = s_generation;
    const uint32_t order_generation = s_order_generation;
    test_delay_calls = 0U;
    move_both(url_at(7U), url_at(0U));             /* вверх */
    move_both(url_at(0U), url_at(300U));           /* вниз */
    move_both(url_at(11U), "");                    /* в конец */
    move_both(url_at(498U), url_at(7U));           /* с конца в начало */
    assert(s_order_dirty && !s_dirty && s_order_generation == order_generation);
    favorites_flush_now();
    assert(!s_order_dirty && s_order_generation == order_generation + 1U);
    assert(s_active_slot == slot_before && s_generation == generation_before);
    assert(test_delay_calls == 0U);
    assert(slurp(RADIO_FAVORITES_SLOT0, blob[1]) == main_bytes);
    assert(memcmp(blob[0], blob[1], main_bytes) == 0);
    assert(slurp(RADIO_FAVORITES_SLOT1, blob[1]) == 0U);
    reboot();
    expect_order(&model);
    assert(s_favorites.items[1].lufs_trim_half_db == -9);

    /* Пустой move (станция уже на месте) и неизвестные URL — без записи. */
    assert(omnia_radio_favorites_store_move(url_at(7U), url_at(7U)) == ESP_OK);
    assert(omnia_radio_favorites_store_move("https://no.example", "") == ESP_ERR_NOT_FOUND);
    assert(omnia_radio_favorites_store_move(url_at(7U), "https://no.example") ==
           ESP_ERR_NOT_FOUND);
    assert(!s_order_dirty && !s_dirty);

    /* Случайные перестановки с перезагрузками: индекс не накапливает ошибку. */
    unsigned seed = 1U;
    for (unsigned step = 0U; step < 400U; ++step) {
        seed = seed * 1103515245U + 12345U;
        const size_t a = (seed >> 8U) % ORDER_TEST_STATIONS;
        const size_t b = (seed >> 18U) % ORDER_TEST_STATIONS;
        if (a == b) continue;
        move_both(url_at(a), step % 17U == 0U ? "" : url_at(b));
        if (step % 40U == 0U) {
            favorites_flush_now();
            reboot();
            expect_order(&model);
        }
    }
    omnia_radio_favorites_store_flush_if_dirty();   /* как перед esp_restart() */
    reboot();
    expect_order(&model);
    assert(s_active_slot == slot_before && s_generation == generation_before);
}

static void test_order_fallbacks(void)
{
    static omnia_radio_favorites_t in_file, first_move;
    order_fixture(ORDER_TEST_STATIONS);
    in_file = model;
    move_both(url_at(5U), url_at(1U));
    favorites_flush_now();
    first_move = model;
    move_both(url_at(9U), url_at(0U));
    favorites_flush_now();
    const char *newest = newest_order_path();
    const char *older = s_order_active_slot == 0U ? RADIO_ORDER_SLOT1 : RADIO_ORDER_SLOT0;
    const size_t newest_n = slurp(newest, blob[1]);
    reboot();
    expect_order(&model);

    /* Битый CRC у нового слота: берётся второй слот (предыдущий порядок). */
    patch_order(newest, RADIO_ORDER_HEADER_SIZE + 4U, 77U, false);
    reboot();
    expect_order(&first_move);
    /* …и следующая запись перезатирает именно битый слот. */
    move_both(url_at(9U), url_at(0U));
    model = s_favorites;
    favorites_flush_now();
    assert(strcmp(newest_order_path(), newest) == 0);
    reboot();
    expect_order(&model);

    /* CRC битый у обоих: порядок основного файла 0..count-1. */
    patch_order(newest, RADIO_ORDER_HEADER_SIZE + 4U, 77U, false);
    patch_order(older, RADIO_ORDER_HEADER_SIZE + 4U, 77U, false);
    reboot();
    expect_order(&in_file);
    assert(order_is_permutation(s_order_count) && s_order_count == ORDER_TEST_STATIONS);

    /* Оборванная запись (хвост файла не дописан). */
    spit(newest, blob[1], newest_n - 700U);
    (void)remove(older);
    reboot();
    expect_order(&in_file);

    /* Валидный CRC, но count другой; не перестановка (дубль, номер вне
     * диапазона); индекс от другого поколения основного слота. */
    const struct { size_t at; uint16_t value; } bad[] = {
        { 10U, ORDER_TEST_STATIONS - 1U },
        { RADIO_ORDER_HEADER_SIZE, 3U },
        { RADIO_ORDER_HEADER_SIZE, ORDER_TEST_STATIONS },
        { 16U, 0xBEEFU },
    };
    for (size_t i = 0U; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        spit(newest, blob[1], newest_n);
        patch_order(newest, bad[i].at, bad[i].value, true);
        reboot();
        expect_order(&in_file);
    }
    /* Контроль: тот же файл без порчи применяется. */
    spit(newest, blob[1], newest_n);
    reboot();
    assert(strcmp(s_favorites.items[0].url, url_at(9U)) == 0);
}

/* Правка из «httpd-задачи», пока fav_flash спит между кусками. */
static void move_mid_write(void)
{
    test_delay_hook = NULL;
    move_both(url_at(20U), url_at(2U));
}

static void reload_mid_write(void)
{
    test_delay_hook = NULL;
    assert(omnia_radio_favorites_store_reload() == ESP_OK);
}

static void test_order_with_content_changes(void)
{
    order_fixture(ORDER_TEST_STATIONS);
    move_both(url_at(5U), url_at(1U));
    favorites_flush_now();
    const size_t order0 = slurp(RADIO_ORDER_SLOT0, blob[1]);
    const size_t order1 = slurp(RADIO_ORDER_SLOT1, blob[2]);

    /* Перестановка + правка поля в одном окне: полный слот в порядке показа,
     * индекс сброшен в 0..count-1. */
    const uint32_t generation = s_generation;
    move_both(url_at(6U), url_at(0U));
    assert(omnia_radio_favorites_rename(&model, url_at(6U), "Renamed"));
    assert(omnia_radio_favorites_rename(&s_favorites, url_at(6U), "Renamed"));
    omnia_radio_favorites_store_mark_dirty();
    favorites_flush_now();
    assert(s_generation == generation + 1U && !s_dirty && !s_order_dirty);
    for (size_t i = 0U; i < ORDER_TEST_STATIONS; ++i) assert(s_order[i] == i);
    reboot();
    expect_order(&model);

    /* Питание пропало между основным слотом и индексом: на Flash остались
     * файлы порядка прежнего списка с ТЕМ ЖЕ count — применять их нельзя. */
    spit(RADIO_ORDER_SLOT0, blob[1], order0);
    spit(RADIO_ORDER_SLOT1, blob[2], order1);
    reboot();
    expect_order(&model);

    /* Перестановка во время фоновой записи не теряется: входит в индекс,
     * который пишется следом за слотом. */
    assert(omnia_radio_favorites_upsert(&model, "Extra", "https://extra.example/"));
    assert(omnia_radio_favorites_upsert(&s_favorites, "Extra", "https://extra.example/"));
    omnia_radio_favorites_store_mark_dirty();
    test_delay_hook = move_mid_write;
    favorites_flush_now();
    assert(test_delay_hook == NULL && !s_dirty && !s_order_dirty);
    reboot();
    expect_order(&model);
    assert(model.count == ORDER_TEST_STATIONS + 1U);

    /* Откат RAM (битый импорт) посреди записи: s_order относится к старому
     * файлу, поэтому следующий move обязан уйти полной записью. */
    assert(omnia_radio_favorites_remove(&s_favorites, url_at(3U)));
    omnia_radio_favorites_store_mark_dirty();
    test_delay_hook = reload_mid_write;
    favorites_flush_now();
    expect_order(&model);
    const uint32_t reloaded = s_generation;
    move_both(url_at(30U), url_at(4U));
    favorites_flush_now();
    assert(s_generation == reloaded + 1U);
    reboot();
    expect_order(&model);

    /* Flash не принял основной слот: прежний слот цел, правка остаётся в
     * очереди, и следующий сброс — снова полный, а не один индекс. */
    assert(omnia_radio_favorites_remove(&model, url_at(8U)));
    assert(omnia_radio_favorites_remove(&s_favorites, url_at(8U)));
    omnia_radio_favorites_store_mark_dirty();
    const char *target = s_active_slot == 0U ? RADIO_FAVORITES_SLOT1 : RADIO_FAVORITES_SLOT0;
    (void)remove(target);
    assert(mkdir(target, 0700) == 0);
    favorites_flush_now();
    assert(s_dirty);
    move_both(url_at(40U), url_at(4U));
    favorites_flush_now();
    assert(s_dirty && remove(target) == 0);
    favorites_flush_now();
    assert(!s_dirty && !s_order_dirty);
    reboot();
    expect_order(&model);

    /* Полная ёмкость 1024 станции и пустой список. */
    order_fixture(OMNIA_RADIO_FAVORITES_MAX);
    move_both(url_at(1023U), url_at(0U));
    move_both(url_at(0U), "");
    favorites_flush_now();
    reboot();
    expect_order(&model);
    memset(&s_favorites, 0, sizeof(s_favorites));
    omnia_radio_favorites_store_mark_dirty();
    favorites_flush_now();
    reboot();
    assert(omnia_radio_favorites_store_get()->count == 0U);

    s_flush_task = NULL;
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_ORDER_SLOT0); (void)remove(RADIO_ORDER_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
}

/* ---- Журнал radio-delta.log: одиночные правки без rewrite слота ---- */

static size_t delta_file_size(void)
{
    struct stat st;
    return stat(RADIO_DELTA_LOG, &st) == 0 ? (size_t)st.st_size : 0U;
}

static const char *active_main_path(void)
{
    return s_active_slot == 0U ? RADIO_FAVORITES_SLOT0 : RADIO_FAVORITES_SLOT1;
}

static void craft_delta_record(uint32_t base_generation, uint8_t op,
                               const char *name, const char *url, bool starred)
{
    uint8_t *rec = s_delta_record;
    memset(rec, 0, RADIO_DELTA_RECORD_SIZE);
    memcpy(rec, "OMNIADL1", 8U);
    put_le32(rec + 8, base_generation);
    rec[12] = op;
    rec[13] = starred ? RADIO_DELTA_FLAG_STARRED : 0U;
    put_le16(rec + 16, (uint16_t)RADIO_DELTA_PAYLOAD_SIZE);
    uint8_t *pay = rec + RADIO_DELTA_HEADER_SIZE;
    const size_t n = strlen(name), u = strlen(url);
    put_le16(pay, (uint16_t)n);
    put_le16(pay + 2, (uint16_t)u);
    pay[4] = starred ? 1U : 0U;
    memcpy(pay + 8, name, n);
    memcpy(pay + 8 + OMNIA_RADIO_FAV_NAME_CAP, url, u);
    put_le32(rec + 20, delta_record_crc(rec));
    FILE *file = fopen(RADIO_DELTA_LOG, "ab");
    assert(file && fwrite(rec, 1U, RADIO_DELTA_RECORD_SIZE, file) ==
               RADIO_DELTA_RECORD_SIZE && fclose(file) == 0);
}

static int journal_index_of(const char *url)
{
    for (size_t i = 0U; i < s_favorites.count; ++i) {
        if (strcmp(s_favorites.items[i].url, url) == 0) return (int)i;
    }
    return -1;
}

static void test_delta_journal(void)
{
    /* Свежая Flash: ни слота, ни журнала; задача/таймер как после init
     * (s_flush_task=NULL — расписание уходит в синхронный flush). */
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1);
    (void)remove(RADIO_ORDER_SLOT0); (void)remove(RADIO_ORDER_SLOT1);
    (void)remove(RADIO_DELTA_LOG);
    reboot();
    s_flush_task = NULL;

    static omnia_radio_favorites_t base;
    memset(&base, 0, sizeof(base));
    assert(omnia_radio_favorites_upsert(&base, "Alpha", "https://alpha.example/stream"));
    assert(omnia_radio_favorites_upsert(&base, "Bravo", "https://bravo.example/stream"));
    assert(omnia_radio_favorites_upsert(&base, "Charlie", "https://charlie.example/stream"));
    assert(omnia_radio_favorites_set_star(&base, "https://bravo.example/stream", true));
    assert(omnia_radio_favorites_store_save(&base) == ESP_OK);
    assert(s_generation == 1U && s_journal_ops == 0U && delta_file_size() == 0U);
    const size_t main_bytes = slurp(active_main_path(), blob[0]);
    assert(main_bytes > RADIO_DELTA_HEADER_SIZE);

    /* ADD: одна запись 512 Б, основной слот байт-в-байт прежний. */
    bool dup = true;
    assert(omnia_radio_favorites_store_add(
               "Delta", "https://delta.example/stream", &dup) == ESP_OK && !dup);
    assert(s_journal_ops == 1U && s_active_slot == 0U && s_generation == 1U);
    assert(delta_file_size() == RADIO_DELTA_RECORD_SIZE);
    assert(slurp(active_main_path(), blob[1]) == main_bytes &&
           memcmp(blob[0], blob[1], main_bytes) == 0);
    assert(slurp(RADIO_DELTA_LOG, blob[1]) == RADIO_DELTA_RECORD_SIZE);
    assert(memcmp(blob[1], "OMNIADL1", 8U) == 0);
    assert(get_le32(&blob[1][8]) == 1U);                    /* base_generation */
    assert(blob[1][12] == RADIO_DELTA_OP_ADD);
    assert(get_le16(&blob[1][16]) == RADIO_DELTA_PAYLOAD_SIZE);
    assert(delta_record_crc(blob[1]) == get_le32(&blob[1][20]));
    assert(get_le16(&blob[1][24]) == 5U);                   /* name_len "Delta" */
    reboot();
    assert(s_favorites.count == 4U && s_journal_ops == 1U);
    assert(strcmp(s_favorites.items[3].name, "Delta") == 0);

    /* UPDATE (rename) и UPDATE (star): по записи, слот цел, переживают reboot. */
    assert(omnia_radio_favorites_store_rename(
               "https://delta.example/stream", "Delta FM") == ESP_OK);
    assert(s_journal_ops == 2U && delta_file_size() == 2U * RADIO_DELTA_RECORD_SIZE);
    assert(slurp(active_main_path(), blob[1]) == main_bytes &&
           memcmp(blob[0], blob[1], main_bytes) == 0);
    reboot();
    assert(strcmp(s_favorites.items[3].name, "Delta FM") == 0);

    assert(omnia_radio_favorites_store_set_star(
               "https://alpha.example/stream", true) == ESP_OK);
    reboot();
    assert(s_favorites.items[0].starred && s_journal_ops == 3U);
    assert(omnia_radio_favorites_store_set_star(
               "https://missing.example/x", true) == ESP_ERR_NOT_FOUND);
    assert(s_journal_ops == 3U);

    /* DELETE: запись в журнал, остаток списка и порядок целы после reboot. */
    assert(omnia_radio_favorites_store_remove(
               "https://bravo.example/stream") == ESP_OK);
    assert(s_journal_ops == 4U);
    assert(slurp(active_main_path(), blob[1]) == main_bytes &&
           memcmp(blob[0], blob[1], main_bytes) == 0);
    reboot();
    assert(s_favorites.count == 3U);
    assert(journal_index_of("https://bravo.example/stream") < 0);
    assert(strcmp(s_favorites.items[0].name, "Alpha") == 0 &&
           strcmp(s_favorites.items[1].name, "Charlie") == 0 &&
           strcmp(s_favorites.items[2].name, "Delta FM") == 0);

    /* Битый CRC последней записи: накат останавливается, хвост отброшен,
     * применённые до него правки (add/rename/star) на месте. */
    FILE *file = fopen(RADIO_DELTA_LOG, "r+b");
    assert(file && fseek(file, 3L * RADIO_DELTA_RECORD_SIZE +
                               RADIO_DELTA_HEADER_SIZE + 10L, SEEK_SET) == 0);
    assert(fputc(0x5A, file) != EOF && fclose(file) == 0);
    reboot();
    assert(s_favorites.count == 4U);   /* delete Bravo не применился */
    assert(journal_index_of("https://bravo.example/stream") >= 0);
    assert(s_journal_ops == 3U);
    /* Компакция текущим RAM-состоянием чинит журнал (сброс + новый слот). */
    assert(omnia_radio_favorites_store_save(
               omnia_radio_favorites_store_get()) == ESP_OK);
    assert(s_journal_ops == 0U && delta_file_size() == 0U);

    /* Оборванный хвост (частичная запись): применённые записи целы. */
    dup = true;
    assert(omnia_radio_favorites_store_add(
               "Epsilon", "https://epsilon.example/stream", &dup) == ESP_OK && !dup);
    file = fopen(RADIO_DELTA_LOG, "ab");
    assert(file && fwrite(blob[0], 1U, 100U, file) == 100U && fclose(file) == 0);
    reboot();
    assert(journal_index_of("https://epsilon.example/stream") >= 0);
    assert(s_journal_ops == 1U);
    assert(omnia_radio_favorites_store_save(
               omnia_radio_favorites_store_get()) == ESP_OK);

    /* Чужая base_generation: запись пропущена, следующая валидная — нет. */
    craft_delta_record(s_generation + 999U, RADIO_DELTA_OP_ADD, "Foreign",
                       "https://foreign.example/stream", false);
    craft_delta_record(s_generation, RADIO_DELTA_OP_ADD, "After Foreign",
                       "https://after.example/stream", false);
    reboot();
    assert(journal_index_of("https://foreign.example/stream") < 0);
    assert(journal_index_of("https://after.example/stream") >= 0);
    assert(s_journal_ops == 1U);
    assert(omnia_radio_favorites_store_save(
               omnia_radio_favorites_store_get()) == ESP_OK);
    assert(delta_file_size() == 0U);

    /* Порядок + журнал: move уходит индексом, add — журналом; после reboot
     * и то и другое на месте (порядок применяется к основному слоту,
     * журнал накатывается в пространстве показа). */
    const int after_at = journal_index_of("https://after.example/stream");
    assert(after_at > 0);
    assert(omnia_radio_favorites_store_move(
               "https://after.example/stream",
               s_favorites.items[0].url) == ESP_OK);
    favorites_flush_now();   /* только radio-order-N.bin */
    dup = true;
    assert(omnia_radio_favorites_store_add(
               "Zulu", "https://zulu.example/stream", &dup) == ESP_OK && !dup);
    reboot();
    assert(strcmp(s_favorites.items[0].url, "https://after.example/stream") == 0);
    assert(strcmp(s_favorites.items[s_favorites.count - 1U].url,
                  "https://zulu.example/stream") == 0);
    /* Move при открытом журнале — UPDATE-запись с позицией; слот цел. */
    const size_t compacted_bytes = slurp(active_main_path(), blob[0]);
    assert(omnia_radio_favorites_store_move(
               "https://zulu.example/stream",
               "https://after.example/stream") == ESP_OK);
    assert(s_journal_ops == 2U);
    favorites_flush_now();
    assert(slurp(active_main_path(), blob[1]) == compacted_bytes &&
           memcmp(blob[0], blob[1], compacted_bytes) == 0);
    reboot();
    assert(strcmp(s_favorites.items[0].url, "https://zulu.example/stream") == 0);
    assert(strcmp(s_favorites.items[1].url, "https://after.example/stream") == 0);

    /* Компакция ровно на 32-й записи: журнал сброшен, поколение выросло,
     * все станции на месте после reboot. Сейчас в журнале 2 записи. */
    const uint32_t generation_before = s_generation;
    const size_t count_before = s_favorites.count;
    for (size_t i = 0U; i < 30U; ++i) {
        char name[32], url[64];
        (void)snprintf(name, sizeof(name), "Filler %zu", i);
        (void)snprintf(url, sizeof(url), "https://filler%zu.example/s", i);
        dup = true;
        assert(omnia_radio_favorites_store_add(name, url, &dup) == ESP_OK && !dup);
    }
    assert(s_journal_ops == 0U && delta_file_size() == 0U);
    assert(s_generation == generation_before + 1U);
    reboot();
    assert(s_favorites.count == count_before + 30U);
    assert(strcmp(s_favorites.items[0].url, "https://zulu.example/stream") == 0);

    /* Полная очистка (путь веба: memset + mark_dirty) — компакция. */
    omnia_radio_favorites_store_lock();
    memset(&s_favorites, 0, sizeof(s_favorites));
    omnia_radio_favorites_store_unlock();
    omnia_radio_favorites_store_mark_dirty();
    favorites_flush_now();
    assert(s_favorites.count == 0U && s_journal_ops == 0U);
    assert(omnia_radio_favorites_store_get()->count == 0U);
    reboot();
    assert(omnia_radio_favorites_store_get()->count == 0U);
    (void)remove(RADIO_DELTA_LOG);
    puts("[OK] radio-delta.log: add/update/delete одной записью 512 Б без "
         "rewrite слота, битый CRC/хвост отброшены, чужой base_generation "
         "пропущен, порядок+журнал, компакция на 32 записях и на очистке");
}

int main(void)
{
    (void)mkdir(OMNIA_RADIO_STORAGE_PATH, 0700);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_ORDER_SLOT0); (void)remove(RADIO_ORDER_SLOT1);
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
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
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
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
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

    test_order_move_skips_main_slot();
    test_order_fallbacks();
    test_order_with_content_changes();
    puts("[OK] radio-order: move пишет только индекс 2072 Б, fallback на битый "
         "CRC/count/поколение, состав — крупный буфер 32 КиБ без пауз");

    /* ---- Единая дедупликация URL при добавлении (store_add, п.5) ---- */
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_ORDER_SLOT0); (void)remove(RADIO_ORDER_SLOT1);
    reboot();
    bool dup = true;
    bool temp_dup = true;
    assert(omnia_radio_favorites_store_add(
               "Temporary stream", "http://192.168.1.50:8080/track.mp3",
               &temp_dup) == ESP_ERR_INVALID_ARG);
    assert(!temp_dup && s_favorites.count == 0U);

    /* Legacy entries are still removable, and a duplicate is not a new add. */
    const char *legacy_temp = "http://192.168.1.50:8080/legacy.mp3";
    omnia_radio_favorites_store_lock();
    assert(omnia_radio_favorites_upsert(&s_favorites, "Legacy temporary", legacy_temp));
    omnia_radio_favorites_store_unlock();
    dup = false;
    assert(omnia_radio_favorites_store_add("Legacy temporary", legacy_temp, &dup) == ESP_OK);
    assert(dup && s_favorites.count == 1U);
    assert(omnia_radio_favorites_store_remove(legacy_temp) == ESP_OK);
    assert(s_favorites.count == 0U);

    assert(omnia_radio_favorites_store_add("Soma FM Groove Salad",
            "https://SomaFM.com/groovesalad.mp3/", &dup) == ESP_OK);
    assert(!dup && s_favorites.count == 1U);
    /* http vs https, другой регистр хоста, без завершающего '/' —
     * один ключ: дубль, список и имя не меняются. */
    dup = false;
    assert(omnia_radio_favorites_store_add("Soma FM",
            "http://somafm.com/groovesalad.mp3", &dup) == ESP_OK);
    assert(dup && s_favorites.count == 1U);
    assert(strcmp(s_favorites.items[0].name, "Soma FM Groove Salad") == 0);
    /* Query — часть ключа: другой query = другая станция. */
    dup = true;
    assert(omnia_radio_favorites_store_add("Groove Salad",
            "https://somafm.com/groovesalad.mp3?a=1", &dup) == ESP_OK);
    assert(!dup && s_favorites.count == 2U);
    /* Некорректная запись (пустое имя) — INVALID_ARG, не дубль. */
    dup = true;
    assert(omnia_radio_favorites_store_add("", "https://bad.example",
                                           &dup) == ESP_ERR_INVALID_ARG);
    assert(!dup && s_favorites.count == 2U);
    /* Лимит 1024: новая станция -> NO_MEM. */
    for (size_t i = s_favorites.count; i < OMNIA_RADIO_FAVORITES_MAX; ++i) {
        char url[64];
        (void)snprintf(url, sizeof(url), "https://fill.example/%zu", i);
        assert(omnia_radio_favorites_store_add("Fill", url, &dup) == ESP_OK);
        assert(!dup);
    }
    assert(s_favorites.count == OMNIA_RADIO_FAVORITES_MAX);
    dup = false;
    assert(omnia_radio_favorites_store_add("Full", "https://full.example/x",
                                           &dup) == ESP_ERR_NO_MEM);
    assert(!dup);
    /* Дубль при ПОЛНОМ плейлисте возвращает существующую запись. */
    dup = false;
    assert(omnia_radio_favorites_store_add("Dup",
            "http://FILL.example/3/", &dup) == ESP_OK);
    assert(dup && s_favorites.count == OMNIA_RADIO_FAVORITES_MAX);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    puts("[OK] store_add: нормализованный ключ URL (http/https, регистр, '/'), "
         "duplicate:true, лимит NO_MEM");

    /* ---- П.5: массовый сброс LUFS-замеров (маркер 127, sidecar в фоне) ---- */
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
    reboot();
    size_t reset = 99;
    /* Пусто — сбрасывать нечего. */
    assert(omnia_radio_favorites_store_lufs_reset_all(&reset) == ESP_OK);
    assert(reset == 0U && !s_dirty && !s_lufs_dirty);

    bool reset_dup = false;
    assert(omnia_radio_favorites_store_add("One", "https://one.example/",
                                           &reset_dup) == ESP_OK);
    assert(omnia_radio_favorites_store_add("Two", "https://two.example/",
                                           &reset_dup) == ESP_OK);
    assert(omnia_radio_favorites_store_set_trim("https://one.example/", 18) == ESP_OK);
    /* Нормализованное совпадение URL: http вместо https, верхний регистр хоста,
     * без хвостового '/' обновляет ту же запись плейлиста. */
    assert(omnia_radio_favorites_store_set_trim("http://ONE.EXAMPLE", 14) == ESP_OK);
    assert(s_favorites.items[0].lufs_trim_half_db == 14);
    assert(omnia_radio_favorites_store_set_trim("http://TWO.EXAMPLE///", -12) == ESP_OK);
    assert(s_favorites.items[1].lufs_trim_half_db == -12);
    favorites_flush_now();
    assert(!s_dirty && !s_lufs_dirty);

    /* Сброс: обе записи → 127, счётчик = число сброшенных; основной слот
     * НЕ помечен (trim в него не входит) — dirty нужен только sidecar,
     * который на хосте пишется немедленно (таймера/задачи нет). */
    assert(omnia_radio_favorites_store_lufs_reset_all(&reset) == ESP_OK);
    assert(reset == 2U && !s_dirty && !s_lufs_dirty);
    assert(s_favorites.items[0].lufs_trim_half_db == INT8_MAX);
    assert(s_favorites.items[1].lufs_trim_half_db == INT8_MAX);

    /* Повторный вызов: всё уже 127 — сбрасывать нечего. */
    reset = 99;
    assert(omnia_radio_favorites_store_lufs_reset_all(&reset) == ESP_OK);
    assert(reset == 0U && !s_lufs_dirty);

    /* Переживает перезагрузку: состав цел, trim — маркер (записи с 127
     * в sidecar не сохраняются). */
    reboot();
    assert(s_favorites.count == 2U);
    assert(s_favorites.items[0].lufs_trim_half_db == INT8_MAX);
    assert(s_favorites.items[1].lufs_trim_half_db == INT8_MAX);
    (void)remove(RADIO_FAVORITES_SLOT0); (void)remove(RADIO_FAVORITES_SLOT1);
    (void)remove(RADIO_LUFS_SLOT0); (void)remove(RADIO_LUFS_SLOT1); (void)remove(RADIO_DELTA_LOG);
    puts("[OK] lufs_reset_all: маркер 127 всем, счётчик, main не тронут, "
         "сторонний sidecar переживает сброс");

    test_delta_journal();
}
