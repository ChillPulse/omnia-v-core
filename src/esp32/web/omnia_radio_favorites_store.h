/* SPIFFS persistence for the bounded radio favorites list. */
#ifndef OMNIA_RADIO_FAVORITES_STORE_H
#define OMNIA_RADIO_FAVORITES_STORE_H

#include "esp_err.h"
#include "omnia_radio_favorites.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mount the `storage` SPIFFS partition and load the newest valid slot. */
esp_err_t omnia_radio_favorites_store_init(void);
/* The cached list is immutable to callers; change it with store_save(). */
const omnia_radio_favorites_t *omnia_radio_favorites_store_get(void);
/* Validate and atomically persist a new list before publishing it in RAM.
 * Полная запись основного слота = компакция журнала: radio-delta.log
 * сбрасывается, индекс порядка синхронизируется. */
esp_err_t omnia_radio_favorites_store_save(const omnia_radio_favorites_t *favorites);

/* Одиночные правки (rename/star/remove/add) НЕ переписывают основной слот
 * (~245 КиБ): они дописываются одной компактной записью (512 Б) в журнал
 * radio-delta.log (base_generation + op + CRC32, буфер в EXT_RAM). При
 * загрузке: основной слот -> накат журнала -> порядок/LUFS. Полная
 * компакция (слияние в слот + сброс журнала + индекс порядка) — только
 * при массовом импорте/очистке (mark_dirty) или после 32 записей журнала.
 * NOT_FOUND — станции нет; лок берут сами (рекурсивный). */
esp_err_t omnia_radio_favorites_store_rename(const char *url, const char *name);
esp_err_t omnia_radio_favorites_store_set_star(const char *url, bool starred);
esp_err_t omnia_radio_favorites_store_remove(const char *url);

/* Единая RAM-копия списка разделяется httpd-задачей (add/remove/replace,
 * импорт, экспорт) и декодером (LUFS-trim). Мьютекс рекурсивный: обработчики
 * веба берут его на разборе/правке списка, а store_save/store_set_trim
 * вкладываются внутрь повторно. Flash-запись основного слота идёт ВНЕ
 * лока (структуры не трогает, trim-байта в файле нет) — декодер ждёт только
 * коротких RAM-секций. */
void omnia_radio_favorites_store_lock(void);
void omnia_radio_favorites_store_unlock(void);

/* Откат единой RAM-копии из активного слота Flash после сбоя разбора
 * (replace/импорт пишут список по мере разбора). Под локом вызывается
 * не нужно — функция берёт её сама. */
esp_err_t omnia_radio_favorites_store_reload(void);

/* Требуется полная компакция: массовый импорт (replace/import) или полная
 * очистка списка. Одиночные add/rename/star/remove сюда НЕ попадают — они
 * уже дописаны в radio-delta.log. Дебаунс 5000 мс: слот пишет ровно один
 * раз фоновая задача fav_flash крупным непрерывным буфером (32 КиБ),
 * следом сбрасывается журнал и синхронизируется индекс порядка. */
void omnia_radio_favorites_store_mark_dirty(void);
/* Перестановка станции url перед before ("" — в конец) с тем же дебаунсом.
 * Основной слот не переписывается: fav_flash пишет только индекс порядка
 * radio-order-N.bin (~2 КиБ), поэтому чистый move не душит PSRAM/I2S.
 * ESP_ERR_NOT_FOUND — нет url или before; лок берёт сама. */
esp_err_t omnia_radio_favorites_store_move(const char *url, const char *before);

/* Добавление с ЕДИНОЙ дедупликацией по нормализованному ключу URL.
 * Успешное добавление дописывает ADD-запись в radio-delta.log (основной
 * слот не трогается); дубль журнал не растёт.
 * (http/https = один поток, завершающий '/' срезается). Дубль ->
 * *duplicate = true, ESP_OK и список без изменений; полон ->
 * ESP_ERR_NO_MEM; бад-запись -> ESP_ERR_INVALID_ARG; лок берёт сама
 * (рекурсивный — можно под уже взятым store-локом). */
esp_err_t omnia_radio_favorites_store_add(const char *name, const char *url,
                                          bool *duplicate);

/* Сброс ВСЕХ LUFS-замеров: маркер INT8_MAX («не откалибрована») всем записям
 * с trim != 127; *reset_count — число сброшенных. Основной слот не
 * переписывается: radio-lufs-{0,1}.bin сохраняется в фоне fav_flash. */
esp_err_t omnia_radio_favorites_store_lufs_reset_all(size_t *reset_count);
/* Принудительный сброс (запись сейчас же), если есть что писать; идущую
 * фоновую запись дожидается. Вызывается перед перезагрузкой
 * (shutdown-хендлер) и перед «выключением» домашнего доступа («Забыть
 * сеть»). */
void omnia_radio_favorites_store_flush_if_dirty(void);

/* LUFS-trim одной станции: правка в RAM-копии + запись компактного
 * sidecar-файла (station_id + 1 байт, ≤9 КиБ на 1024 станции) — быстрая
 * запись, безопасная для стриминга. Сброс = trim 0. */
esp_err_t omnia_radio_favorites_store_set_trim(const char *url, int8_t half_db);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_RADIO_FAVORITES_STORE_H */
