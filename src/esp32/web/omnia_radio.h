#ifndef OMNIA_RADIO_H
#define OMNIA_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "omnia_esp32.h"
#include "omnia_radio_parser.h"
#include "omnia_station_id.h"
#include "omnia_web_api.h"

typedef enum {
    OMNIA_RADIO_STOPPED = 0,
    OMNIA_RADIO_CONNECTING,
    OMNIA_RADIO_BUFFERING,
    OMNIA_RADIO_PLAYING,
    OMNIA_RADIO_PAUSED,
    OMNIA_RADIO_ERROR
} omnia_radio_state_t;

typedef struct {
    omnia_radio_state_t state;
    char station[OMNIA_RADIO_STATION_CAP];
    char title[OMNIA_RADIO_TITLE_CAP];
    char error[OMNIA_RADIO_STATION_CAP];
    /* Рабочий/исходный URL потока: queue_command() сохраняет ЗАПРОШЕННЫЙ
     * адрес, редиректы меняют только рабочий s_worker.url и сюда не пишутся. */
    char url[OMNIA_RADIO_URL_CAP];
    /* Идентичность станции для подсветки строки (аудит §7.2): исходный
     * запрошенный URL и стабильный station_id (FNV-1a 64 от него). Оба
     * поля НИКОГДА не перезаписываются адресом HTTP-редиректа. */
    char requested_url[OMNIA_RADIO_URL_CAP];
    char station_id[OMNIA_STATION_ID_CAP];
    char codec[8];
    char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP];
    uint16_t bitrate_kbps;
    /* Реальная входная битность потока (Этап 2.1): 16/24 бит. MP3 всегда 16
     * (выход minimp3), FLAC/AAC — valid_bits из заголовка формата плагина.
     * 0 = формат ещё не распознан. */
    uint8_t  bits_per_sample;
    uint32_t sample_rate_hz;
} omnia_radio_status_t;

typedef struct {
    bool save_last;     /* сохранять URL в NVS last_station (false для DLNA) */
    bool finite_track;  /* конечный трек (DLNA/NAS/M4A/MP4): EOF без Auto-Heal */
} omnia_radio_play_opts_t;

esp_err_t omnia_radio_init(omnia_static_pools_t *pools);
esp_err_t omnia_radio_play(const char *url, const char *station);
esp_err_t omnia_radio_play_with_opts(const char *url, const char *station,
                                     const omnia_radio_play_opts_t *opts);
esp_err_t omnia_radio_set_paused(bool paused);
void omnia_radio_stop(void);
/* Мягкая остановка текущего эфира (fade-out AT32 + Stop) при переключении в DLNA. */
void omnia_radio_soft_stop(uint32_t fade_ms);
/* true, если радио активно (connecting/buffering/playing/paused). */
bool omnia_radio_is_active(void);
/* Однократное чтение флага естественного EOF конечного трека. */
bool omnia_radio_consume_natural_eof(void);
void omnia_radio_get_status(omnia_radio_status_t *out);
/* Неблокирующий снимок радио-состояния для /api/state и WS-кадра статуса.
 * Читает кэшированный снимок короткой критической секцией без ожидания
 * сетевой задачи радио. */
void omnia_radio_get_web_snapshot(omnia_web_radio_snapshot_t *out);
/* URL активной LUFS-сессии (пустая строка, если сессия не активна). */
void omnia_radio_lufs_report_url(char *out, size_t cap);
/* Идентичность текущей/последней станции для /api/state: исходный URL
 * (обрезается до cap) и station_id (OMNIA_STATION_ID_CAP). */
void omnia_radio_get_identity(char *requested_url, size_t url_cap,
                              char *station_id, size_t id_cap);
/* Единый контроллер Fs (аудит §5.3): ручной SET_FS из веба синхронизирует
 * локальную частоту радио, чтобы декодер увидел рассинхрон и прошёл полную
 * транзакцию MUTE → drain/reset → SET_FS → UNMUTE, а не тихо играл 44.1k
 * данными на 48k-потреблении. */
void omnia_radio_sync_fs(uint32_t hz);
esp_err_t omnia_radio_save_custom(const char *url, const char *station);
void omnia_radio_get_custom(char *url, size_t url_cap, char *station, size_t station_cap);
/* Последняя ЗАПУЩЕННАЯ станция (Этап 2.1, автозапуск): сохраняется при
 * каждом Play и переживает Stop/выключение — по ней OMNIA возобновляет эфир
 * при подаче питания (autoplay). Пустая строка = станция ещё не запускалась. */
void omnia_radio_get_last(char *url, size_t url_cap, char *station, size_t station_cap);

/* LUFS-автоуровень (NVS radio_cfg/lufs_en; замер в декодере, trim — в
 * sidecar-файле плейлиста). Включено по умолчанию? — НЕТ: выключено,
 * пока пользователь не включил тумблер «Авто-уровень громкости (LUFS)». */
bool omnia_radio_lufs_enabled(void);
void omnia_radio_lufs_set_enabled(bool on);
/* Активная поправка текущей станции в половинах дБ (0 — станция не в
 * плейлисте / эфир не играет / не откалибрована). */
int8_t omnia_radio_lufs_trim_half_db(void);
/* Для кадра статуса (WS и HTTP /api/state): trim текущей откалиброванной
 * станции сессии либо INT8_MAX (127) — «не откалибрована». */
int8_t omnia_radio_lufs_report_half_db(void);
/* Отправить SET_VOLUME AT32: volume_db = пользовательский ползунок,
 * replaygain_db = clamp-итог поправки (см. omnia_lufs_replaygain_db). */
void omnia_radio_lufs_apply(void);
/* Смена trim извне (сброс в вебе): перечитать trim текущей станции из
 * плейлиста и применить к тракту. */
void omnia_radio_lufs_refresh(void);
/* Отложенная запись LUFS-trim во Flash (§Часть1.1): калибровка копит
 * (url, trim) в слоте EXT_RAM_BSS из задачи декодера (PSRAM-стек, Flash
 * запрещён), реальный fopen() выполняется здесь — из главного цикла
 * app_main() со стеком во внутренней SRAM. Безопасно вызывать на каждом
 * тике (нет работы — мгновенный выход). */
void omnia_radio_lufs_flush_pending(void);

#endif
