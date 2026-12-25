/* Minimal Internet radio pipeline: HTTP(S) -> ICY/M3U/PLS -> MP3 -> PSRAM PCM ring -> I2S. */
#include "omnia_radio.h"
#include "omnia_dlna.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "omnia_protocol.h"
#include "omnia_byte_ring.h"
#include "omnia_hls_seg.h"             /* MP4-боксы/ADTS для HLS-сегментов */
#include "omnia_mp3_stream.h"
#include "omnia_radio_parser.h"
#include "omnia_decoder_plugins.h"   /* Stage-2: FLAC/AAC ops */
#include "omnia_bitrate.h"           /* стабильный KBPS (CBR/icy-br/5s окно) */
#include "omnia_pcm_prebuffer.h"
#include "omnia_radio_pacing.h"      /* плавный pacing сокета и сброс Auto-Heal */
#include "omnia_resample.h"          /* Stage-2: выход44,1/48 из любой Fs */
#include "omnia_start_watchdog.h"    /* Stage-2: кап 12–20 с от цели / окно 6 с */
#include "omnia_diag.h"              /* телеметрия [DIAG]/[DIAG-EVT] в UART */
#include "omnia_lufs.h"              /* LUFS-автоуровень: K-weighting + trim */
#include "omnia_web.h"               /* omnia_web_volume_db(): пользовательский ползунок */
#include "omnia_radio_favorites_store.h" /* trim станции живёт в плейлисте */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#include "lwip/opt.h"
#if !defined(CONFIG_LWIP_TCP_WND_DEFAULT)
#error "CONFIG_LWIP_TCP_WND_DEFAULT is missing; sync sdkconfig.defaults (scripts/sync_esp32_sdkconfig.py)"
#else
/* Окно зафиксировано: 32 КиБ без масштабирования RFC 1323 (см. sdkconfig.defaults). */
#if defined(CONFIG_LWIP_WND_SCALE) && (CONFIG_LWIP_WND_SCALE)
#error "OMNIA pins CONFIG_LWIP_WND_SCALE off (sync sdkconfig.defaults / remove stale sdkconfig)"
#endif
_Static_assert(CONFIG_LWIP_TCP_WND_DEFAULT == 32768,
               "CONFIG_LWIP_TCP_WND_DEFAULT is pinned to 32768 (sync sdkconfig.defaults)");
#if defined(CONFIG_LWIP_TCP_RCV_SCALE)
_Static_assert(CONFIG_LWIP_TCP_RCV_SCALE == 0,
               "CONFIG_LWIP_TCP_RCV_SCALE is pinned to 0 (sync sdkconfig.defaults)");
#endif
#if defined(TCP_WND)
_Static_assert((TCP_WND) == 32768,
               "lwIP TCP_WND is pinned to 32768; run scripts/sync_esp32_sdkconfig.py");
#endif
#endif
_Static_assert(CONFIG_FREERTOS_HZ == 1000,
               "CONFIG_FREERTOS_HZ must be 1000 (delete stale sdkconfig/sdkconfig.esp32s3_omnia and rebuild from sdkconfig.defaults)");
#endif
/* The decoder task is the exclusive minimp3 owner. Its large frame scratch is
 * static PSRAM BSS rather than a 17 KiB internal task-stack allocation. */
#define MINIMP3_STATIC_SCRATCH
#define MINIMP3_STATIC_SCRATCH_ATTR EXT_RAM_BSS_ATTR
#define MINIMP3_IMPLEMENTATION
#include "../third_party/minimp3.h"

static const char *TAG = "omnia_radio";
/* ICY-стейджинг аудио перед записью в сжатое кольцо: 8192 Б (было 2048 —
 * мелкие куски добавляли лишние проходы цикла разбора ICY-стрима). */
#define RADIO_HTTP_CHUNK_BYTES         8192U
/* Этап 2.1 (§5.4/аудит сети): чтение TLS-сокета ПАЧКАМИ по 16 КБ (в PSRAM
 * worker-буфере) — 2048 Б не успевали за FLAC ~1000 kbps и AAC 320 kbps,
 * отсюда периодические провалы буферизации (CPU AT32 38% → 25%). Вычитка
 * идёт подряд, без искусственных пауз, пока в сжатом кольце 1.5 МиБ есть
 * место (backpressure даёт сам compressed_ring_write). */
#define RADIO_HTTP_READ_BYTES          16384U
/* Жёсткий потолок таймаута сокета lwIP (SO_RCVTIMEO <= 4 с):
 * config.timeout_ms передаётся в esp_tls_set_socket_options() при
 * esp_http_client_open() (выставляет SO_RCVTIMEO и SO_SNDTIMEO = 4 с),
 * а esp_http_client_set_timeout_ms() сразу после open() ограничивает
 * каждое чтение 1000 мс (<= 4 с). */
#define RADIO_HTTP_SOCKET_RCVTIMEO_MS  OMNIA_RADIO_SOCKET_RCVTIMEO_MAX_MS
#define RADIO_HTTP_TIMEOUT_MS          RADIO_HTTP_SOCKET_RCVTIMEO_MS
#define RADIO_HTTP_KEEPALIVE_IDLE_S    4
#define RADIO_HTTP_KEEPALIVE_INTVL_S   2
#define RADIO_HTTP_KEEPALIVE_CNT       2
/* Poll slice of the non-blocking open/fetch/read loop in run_station(): every
 * blocking esp_http_client call is bounded by this timeout, so Play/Stop and
 * station switches are observed within one slice without ever calling the
 * client API from a foreign task. */
#define RADIO_HTTP_READ_TIMEOUT_MS     1000U
_Static_assert(RADIO_HTTP_READ_TIMEOUT_MS <= RADIO_HTTP_SOCKET_RCVTIMEO_MS,
               "HTTP read timeout must not exceed SO_RCVTIMEO");
_Static_assert(RADIO_HTTP_SOCKET_RCVTIMEO_MS <= 4000U,
               "SO_RCVTIMEO must be <= 4 s");
#define RADIO_HTTP_BUFFER_BYTES        16384
#define RADIO_AT32_STATUS_MAX_AGE_MS    2500U
/* Stage-2 (§5.4): жёсткий потолок старта (функция цели буфера —
 * omnia_start_timeout_us) и окно прогресса живут в
 * omnia_start_watchdog.h (OMNIA_STALL_WINDOW_US). */
/* Единый текст отказа сетевой фазы старта: первые аудио-байты (Radio locked)
 * не пришли за OMNIA_START_NET_BUDGET_US (8 с от входа в run_station). */
#define RADIO_START_NET_FAIL_MSG \
    "Старт: первые аудио-байты не получены за 8 с (DNS/редиректы/TLS)"
/* Верхняя граница produced плагина за один вызов: до размера блока FLAC
 * (STREAMINFO max_block_size проверяется в плагине) и кадра HE-AAC (2048). */
#define RADIO_PLUGIN_MAX_FRAMES      16384U
/* Окно подачи для FLAC/Ogg-FLAC (64 КиБ в PSRAM, по эталону Youradio
 * MF_WEB_BLOCK_DEFAULT = 65535): вмещает крупные Ogg-страницы и 24/96–192
 * кадры FLAC без преждевременного no-sync discard на 8-КиБ MP3-окне. */
#define RADIO_PLUGIN_WINDOW_BYTES    65536U
/* Стабилизация (анти-«барабанная дробь»): FLAC-сессии пикают 16 КиБ —
 * burst-трафик PSRAM за один decode_chunk падает в 4 раза (окно 64 КиБ ×
 * пакет из 4 кадров PR #53 глушить I2S feeder). До 64 КиБ окно вырастает
 * ТОЛЬКО по возврату NEED_INPUT (кадр не влез в 16 КиБ, например 192 кГц /
 * 24 бит), и снова сужается после успешного кадра. */
#define RADIO_FLAC_WINDOW_BASE_BYTES 16384U
/* Число подряд идущих нулевых проходов (consumed==0 && produced==0) на
 * полном окне перед сбросом половины: защищает decode_ogg от 20-мс бюджета. */
#define RADIO_PLUGIN_STALL_CYCLES    8U
#define RADIO_NETWORK_TASK_STACK_BYTES 24576U
#define RADIO_DECODER_TASK_STACK_BYTES 16384U
#define RADIO_MAX_REDIRECT_HOPS        12U
#define RADIO_AUTO_HEAL_MAX_RETRIES    5U
#define RADIO_AUTO_HEAL_DELAY_MS       500U
/* Мгновенный фоновый реконнект (0 мс) при закрытии сокета сервером во время
 * PLAYING; защитный интервал 1 с гасит плотный цикл при мгновенных повторных FIN. */
#define RADIO_GAPLESS_RECONNECT_DELAY_MS 0U
#define RADIO_GAPLESS_SPIN_GUARD_US    (1000LL * 1000LL)
#define RADIO_NVS_NS                   "radio_cfg"
#define RADIO_NVS_URL                  "user_url"
#define RADIO_NVS_NAME                 "user_name"
/* Этап 2.1 (автозапуск): последняя запущенная станция — восстанавливается при
 * подаче питания, если в настройках включён «Автозапуск при включении». */
#define RADIO_NVS_LAST_URL             "last_url"
#define RADIO_NVS_LAST_NAME            "last_name"
/* LUFS-автоуровень: переключатель «Авто-уровень громкости (LUFS)» (выключен
 * по умолчанию; читается в omnia_radio_init — декодер к Flash/NVS не ходит). */
#define RADIO_NVS_LUFS_EN              "lufs_en"
#define RADIO_PCM_SAMPLES_PER_FRAME    1152U
/* Аудит §3.6 (P1): отсутствие входных данных дольше 8 с подряд при живом
 * сокете — реальный обрыв сессии. Короткий таймаут esp_http_client_read()
 * (200 мс при паузе сервера или полном PSRAM-кольце) фатальным НЕ считается. */
#define RADIO_HTTP_STALL_TIMEOUT_US    (8LL * 1000000LL)
/* 3 с непрерывно здорового воспроизведения (либо получение новых валидных
 * декодированных аудиофреймов после реконнекта) сбрасывают счётчик Auto-Heal
 * в 0/5 — потоки с коротким циклом сегментов (SECTOR/GGRN 24-bit) не обрываются
 * на 5-м реконнекте (24/7). */
#define RADIO_AUTO_HEAL_HEALTHY_RESET_US (3LL * 1000000LL)
/* Аудит §7.1 (P1): BUFFERING без прогресса дольше 6 с после MP3 lock —
 * watchdog с диагностикой этапов вместо вечного BUFFERING. */
#define RADIO_BUFFERING_WATCHDOG_US   (6LL * 1000000LL)
/* Хотфикс стабилизации: первое решение о кодеке сессии — не раньше 128 байт
 * в окне детекции (диапазон 64-256 по ТЗ живого стенда). OggS + fLaC лежит
 * во внутреннем BOS-пакете (~28-40 байт), но до этого окна minimp3-путь
 * мог успеть съесть сигнатуру no-sync-сбросом, а решение «по 4 баям» было
 * неверным для Ogg-FLAC станций (SECTOR). */
#define RADIO_CODEC_DETECT_MIN_BYTES   128U
/* Максимальная глубина сканирования первых страниц OggS (fLaC / OpusHead /
 * \x01vorbis): при 255 сегментах в таблице BOS-заголовок может достигать 282 Б. */
#define RADIO_OGG_DETECT_MAX_BYTES     512U
/* Защита task_wdt: радио-декодер на Core 1 уступает ядру не чаще 1 раза в
 * 250 мс — этого с 20-кратным запасом хватает для сброса task_wdt на IDLE1
 * (порог 5 с). При CONFIG_FREERTOS_HZ=1000 тик pdMS_TO_TICKS(1) = 1 мс,
 * доля пауз ≤ 0.4 % — Core 1 сохраняет > 99 % мощности. */
#define RADIO_DECODER_YIELD_INTERVAL_US (250LL * 1000LL)

typedef enum { RADIO_CMD_PLAY, RADIO_CMD_STOP } radio_cmd_kind_t;
typedef struct {
    radio_cmd_kind_t kind;
    uint32_t generation;
    bool finite_track;
    char url[OMNIA_RADIO_URL_CAP];
    char station[OMNIA_RADIO_STATION_CAP];
} radio_cmd_t;

typedef struct {
    radio_cmd_t command;
    uint32_t generation;
    char url[OMNIA_RADIO_URL_CAP];
    char station[OMNIA_RADIO_STATION_CAP];
    char next_url[OMNIA_RADIO_URL_CAP];
    char prev_redirect_url[OMNIA_RADIO_URL_CAP];
    uint8_t audio_chunk[RADIO_HTTP_CHUNK_BYTES];
    uint8_t http_read_scratch[RADIO_HTTP_READ_BYTES];
    int http_status;
    bool redirect_response;
    bool redirect_location_seen;
    bool redirect_location_invalid;
    bool audio_started;
    bool content_type_logged;
} radio_worker_buffers_t;

static omnia_static_pools_t *s_pools;
static QueueHandle_t s_queue;
static SemaphoreHandle_t s_submit_lock;
static SemaphoreHandle_t s_compressed_lock;
static SemaphoreHandle_t s_decoder_reset_ack;
static TaskHandle_t s_decoder_task;
EXT_RAM_BSS_ATTR static radio_cmd_t s_submit_command;
static uint32_t s_submit_generation;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_stream_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_lufs_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_snapshot_mux = portMUX_INITIALIZER_UNLOCKED;
EXT_RAM_BSS_ATTR static omnia_radio_status_t s_state;
EXT_RAM_BSS_ATTR static omnia_web_radio_snapshot_t s_web_snapshot;
static volatile bool s_last_pcm_buffering = true;
static volatile bool s_paused;
static volatile bool s_stop_requested;
static volatile uint16_t s_icy_bitrate_kbps;
static int64_t s_last_gapless_reconnect_us;
/* Дефект живого теста §7.1: BUFFERING-watchdog после успешного старта
 * (mp3_frame=1) уводит сессию в Auto-Heal (переподключение), а не в ERROR.
 * Ставится задачей декодера, потребляется сетевой задачей сессии; сброс —
 * в autoheal_wait() и queue_command() (новое поколение). */
static volatile bool s_watchdog_reconnect;
/* Дефект «Сейчас играет»: если запрос назвал человекочитаемое имя станции,
 * ICY-заголовок icy-name не имеет права его перезаписывать (иначе в UI
 * вылезает внутренний station_id вида «Radio 019e214d-…»). */
static volatile bool s_station_name_authoritative;
static bool s_pause_muted;
static uint32_t s_stream_generation;
static uint32_t s_decoder_ack_generation;
static uint32_t s_compressed_generation; /* protected by s_compressed_lock */
static bool s_compressed_eof;             /* protected by s_compressed_lock */
static uint64_t s_compressed_written_bytes;  /* protected by s_compressed_lock */
static uint64_t s_compressed_consumed_bytes; /* protected by s_compressed_lock */
static uint32_t s_decoded_frame_seq;         /* protected by s_state_mux */
static omnia_byte_ring_t s_compressed_ring;
EXT_RAM_BSS_ATTR static uint8_t s_decode_window[RADIO_DECODE_WINDOW_BYTES];
EXT_RAM_BSS_ATTR static uint8_t s_plugin_window[RADIO_PLUGIN_WINDOW_BYTES];
EXT_RAM_BSS_ATTR static int32_t s_pcm_block_storage[RADIO_PCM_SAMPLES_PER_FRAME * 2U];
static int32_t *s_pcm_block = s_pcm_block_storage;
EXT_RAM_BSS_ATTR static int16_t s_decoded[MINIMP3_MAX_SAMPLES_PER_FRAME];
EXT_RAM_BSS_ATTR static mp3dec_t s_mp3;

/* ---- Stage-2 (§5.1a/§5.4): сессия плагинного кодека и стартовый watchdog ---- */
typedef enum {
    SESSION_UNKNOWN = 0,  /* сигнатура ещё не увидена */
    SESSION_MP3,          /* minimp3-путь (без изменений) */
    SESSION_FLAC,         /* плагин flac_decoder (PSRAM) + micro_ogg */
    SESSION_AAC,          /* плагин libfaad2 */
    SESSION_OPUS,         /* плагин Ogg Opus (SILK/CELT/Hybrid, PSRAM) */
    SESSION_VORBIS        /* плагин Ogg Vorbis (Tremor, PSRAM) */
} session_codec_t;

static inline bool session_is_ogg(session_codec_t c)
{
    return c == SESSION_FLAC || c == SESSION_OPUS || c == SESSION_VORBIS;
}

static inline bool session_is_plugin(session_codec_t c)
{
    return c == SESSION_FLAC || c == SESSION_AAC ||
           c == SESSION_OPUS || c == SESSION_VORBIS;
}

static inline const char *session_codec_name(session_codec_t c)
{
    switch (c) {
    case SESSION_MP3:    return "MP3";
    case SESSION_FLAC:   return "FLAC";
    case SESSION_AAC:    return "AAC";
    case SESSION_OPUS:   return "OPUS";
    case SESSION_VORBIS: return "VORBIS";
    default:             return "UNKNOWN";
    }
}

static inline void expand_mono_s32_inplace(int32_t *buf, size_t frames)
{
    for (size_t i = frames; i-- > 0U;) {
        const int32_t s = buf[i];
        buf[i * 2U] = s;
        buf[i * 2U + 1U] = s;
    }
}
static session_codec_t s_session_codec;
/* Кодек, назначенный HLS-сессией по init-сегменту (stsd) или прогрессивным
 * ISO BMFF демуксером (.m4a/.mp4): decoder task применяет его вместо
 * байтовой детекции (фрагменты fMP4 и ADTS/FLAC-чанки без стартовых сигнатур). */
EXT_RAM_BSS_ATTR static volatile session_codec_t s_hls_codec_hint;
/* Прогрессивный ISO BMFF (.m4a/.mp4) демуксер — строго в Octal PSRAM
 * (проверяется scripts/check_esp32_map.py). Владелец — только radio_task. */
EXT_RAM_BSS_ATTR static omnia_mp4_prog_t s_mp4_prog;
EXT_RAM_BSS_ATTR static struct {
    uint8_t  sniff[8];
    size_t   sniff_len;
    uint32_t generation;
    bool     active;
    bool     mime_hint;
    bool     logged;
    bool     sniff_decided;
} s_mp4_stream;
/* Конечный трек (файл .m4a/.mp4/NAS) и естественный EOF без Auto-Heal. */
static volatile bool s_finite_track;
static volatile bool s_decoder_eof_reached;
static volatile bool s_natural_eof;
static volatile bool s_decoded_any;
static const omnia_decoder_ops_t *s_plugin_ops;
static omnia_decoder_format_t s_plugin_format;
/* Адаптивное окно FLAC-сессии (см. RADIO_FLAC_WINDOW_BASE_BYTES). */
static bool s_flac_wide_window;
/* Стартовый watchdog живёт между HTTP-поколениями (overall-потолок
 * 12–20 с по активной цели буфера переживает быстрые переподключения);
 * полный init — в omnia_radio_play(). */
static omnia_start_wd_t s_start_wd;
/* Радио-локация и сетевая фаза старта (см. OMNIA_START_NET_BUDGET_US):
 * s_net_phase_t0_us — вход в run_station (DNS/редиректы/TLS), s_radio_locked —
 * первые аудио-байты уже в сжатом кольце (только там заканчивается сетевой
 * бюджет; стартовый кап по традиции arm() стартует от первых
 * декодируемых байтов). */
static bool    s_radio_locked;
static int64_t s_radio_locked_us;
static int64_t s_net_phase_t0_us;
/* LUFS-автоуровень текущей сессии. Всё новое состояние — в Octal PSRAM
 * (EXT_RAM_BSS_ATTR): внутренний SRAM на флагманский UX не тратим.
 * s_lufs_en — RAM-копия NVS radio_cfg/lufs_en (подгружается в init,
 * декодер и httpd к Flash за значением не обращаются). */
EXT_RAM_BSS_ATTR static omnia_lufs_meter_t s_lufs_meter;
EXT_RAM_BSS_ATTR static char s_lufs_url[OMNIA_RADIO_URL_CAP];
EXT_RAM_BSS_ATTR static bool    s_lufs_en;
EXT_RAM_BSS_ATTR static bool    s_lufs_session;   /* станция из плейлиста играет */
EXT_RAM_BSS_ATTR static bool    s_lufs_measuring; /* сбор трёх окон по 1.5 с */
EXT_RAM_BSS_ATTR static uint8_t s_lufs_windows;   /* валидных окон (0..3) */
EXT_RAM_BSS_ATTR static float   s_lufs_values[3];
EXT_RAM_BSS_ATTR static int8_t  s_lufs_trim;      /* trim станции (половины дБ) */
/* true — станция сессии ОТКАЛИБРОВАНА (trim из плейлиста либо замер готов).
 * Отделяет легальный 0.0 дБ от маркера 127 «не откалибрована» в кадре статуса. */
EXT_RAM_BSS_ATTR static bool    s_lufs_calibrated;
/* Отложенный слот LUFS-trim (§Часть1.1, LUFS Flash Crash): калибровка
 * завершается в radio_decoder_task, чей стек лежит в Octal PSRAM — при
 * выключенном кэше Flash прямой fopen() из него падает на assert
 * esp_task_stack_is_sane_cache_disabled. Декодер только фиксирует
 * (url, trim) здесь (под мьютексом), а запись во Flash выполняет
 * app_main() — его стек во внутренней SRAM (см.
 * omnia_radio_lufs_flush_pending). */
typedef struct {
    char   url[OMNIA_RADIO_URL_CAP];
    int8_t trim;
    bool   valid;
} lufs_pending_t;
EXT_RAM_BSS_ATTR static lufs_pending_t s_lufs_pending;
static SemaphoreHandle_t s_lufs_pending_lock;
/* Выход плагинов и выход ресамплера — статика в PSRAM (см. sdkconfig:
 * CONFIG_SPIRAM_USE_MALLOC выделяет BSS в PSRAM при нехватке внутренней). */
EXT_RAM_BSS_ATTR static int32_t s_plugin_out[RADIO_PLUGIN_MAX_FRAMES * 2U];
EXT_RAM_BSS_ATTR static int32_t s_resample_out[RADIO_PLUGIN_MAX_FRAMES * 2U];
static omnia_resample_t s_resample;
static uint32_t s_resample_in_hz;
EXT_RAM_BSS_ATTR static radio_worker_buffers_t s_worker;
EXT_RAM_BSS_ATTR static omnia_radio_parser_t s_parser;
/* Non-DMA workspaces live in external BSS; I2S keeps its feeder block internal. */
static uint32_t s_fs_hz = 48000U;

static size_t bounded_strlen(const char *text, size_t cap)
{
    if (!text) return cap;
    size_t n = 0U;
    while (n < cap && text[n] != '\0') ++n;
    return n;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    omnia_radio_copy_text(dst, cap, src);
}

static const char *radio_state_name(omnia_radio_state_t st)
{
    switch (st) {
    case OMNIA_RADIO_STOPPED:    return "stopped";
    case OMNIA_RADIO_CONNECTING: return "connecting";
    case OMNIA_RADIO_BUFFERING:  return "buffering";
    case OMNIA_RADIO_PLAYING:    return "playing";
    case OMNIA_RADIO_PAUSED:     return "paused";
    case OMNIA_RADIO_ERROR:      return "error";
    default:                     return "stopped";
    }
}

/* Неблокирующая синхронизация кэшированного web-снимка s_web_snapshot из
 * s_state. Вложенных спинлоков нет: поля копируются под s_state_mux в локальные
 * переменные, блокировка освобождается, и только потом берётся s_snapshot_mux.
 * Снимок — кэш для чтения, ему не нужна атомарность с другими полями состояния. */
static void web_snapshot_sync_from_state(bool include_identity)
{
    char state_name[sizeof(s_web_snapshot.state_name)];
    char station_id[sizeof(s_web_snapshot.station_id)];
    char url[sizeof(s_web_snapshot.url)];
    char requested_url[sizeof(s_web_snapshot.requested_url)];
    uint16_t bitrate_kbps;
    uint8_t bits_per_sample;

    portENTER_CRITICAL(&s_state_mux);
    copy_text(state_name, sizeof(state_name), radio_state_name(s_state.state));
    bitrate_kbps = s_state.bitrate_kbps;
    bits_per_sample = s_state.bits_per_sample;
    if (include_identity) {
        copy_text(station_id, sizeof(station_id), s_state.station_id);
        copy_text(url, sizeof(url),
                  s_state.requested_url[0] ? s_state.requested_url : s_state.url);
        copy_text(requested_url, sizeof(requested_url), s_state.requested_url);
    }
    portEXIT_CRITICAL(&s_state_mux);

    portENTER_CRITICAL(&s_snapshot_mux);
    copy_text(s_web_snapshot.state_name, sizeof(s_web_snapshot.state_name), state_name);
    s_web_snapshot.bitrate_kbps = bitrate_kbps;
    s_web_snapshot.bits_per_sample = bits_per_sample;
    if (include_identity) {
        copy_text(s_web_snapshot.station_id, sizeof(s_web_snapshot.station_id), station_id);
        copy_text(s_web_snapshot.url, sizeof(s_web_snapshot.url), url);
        copy_text(s_web_snapshot.requested_url, sizeof(s_web_snapshot.requested_url),
                  requested_url);
    }
    portEXIT_CRITICAL(&s_snapshot_mux);
}

/* Синхронизация LUFS-полей в s_web_snapshot (s_lufs_mux и s_snapshot_mux
 * никогда не вкладываются друг в друга). */
static void web_snapshot_sync_lufs(void)
{
    bool session = false;
    bool calibrated = false;
    int8_t trim = 0;
    char lufs_url[OMNIA_RADIO_URL_CAP];
    portENTER_CRITICAL(&s_lufs_mux);
    session = s_lufs_session;
    calibrated = s_lufs_calibrated;
    trim = s_lufs_trim;
    copy_text(lufs_url, sizeof(lufs_url), s_lufs_url);
    portEXIT_CRITICAL(&s_lufs_mux);

    char requested_url[OMNIA_WEB_STATE_URL_CAP];
    portENTER_CRITICAL(&s_snapshot_mux);
    copy_text(requested_url, sizeof(requested_url), s_web_snapshot.requested_url);
    const int8_t report = omnia_web_radio_lufs_report(
        session, calibrated, trim, lufs_url, requested_url);
    s_web_snapshot.lufs_half_db = report;
    if (report != (int8_t)OMNIA_WEB_LUFS_UNCAL && lufs_url[0] != '\0') {
        copy_text(s_web_snapshot.lufs_url, sizeof(s_web_snapshot.lufs_url), lufs_url);
    } else {
        s_web_snapshot.lufs_url[0] = '\0';
    }
    portEXIT_CRITICAL(&s_snapshot_mux);
}

/* Немедленный сброс LUFS-сессии (PLAY/STOP/обрыв): обнуляет активность,
 * замер, счётчик окон, trim, calibrated и s_lufs_url, а также сбрасывает
 * кэшированный отчёт в s_web_snapshot (s_lufs_pending сохраняется для flush). */
static bool lufs_reset_immediate(void)
{
    portENTER_CRITICAL(&s_lufs_mux);
    const bool was_active = s_lufs_session || s_lufs_measuring || s_lufs_calibrated;
    s_lufs_session = false;
    s_lufs_measuring = false;
    s_lufs_windows = 0U;
    s_lufs_trim = 0;
    s_lufs_calibrated = false;
    s_lufs_url[0] = '\0';
    portEXIT_CRITICAL(&s_lufs_mux);

    portENTER_CRITICAL(&s_snapshot_mux);
    s_web_snapshot.lufs_half_db = (int8_t)OMNIA_WEB_LUFS_UNCAL;
    s_web_snapshot.lufs_url[0] = '\0';
    portEXIT_CRITICAL(&s_snapshot_mux);
    return was_active;
}

static bool lufs_is_measuring(void)
{
    portENTER_CRITICAL(&s_lufs_mux);
    const bool m = s_lufs_measuring;
    portEXIT_CRITICAL(&s_lufs_mux);
    return m;
}

static bool radio_active(void)
{
    return !s_stop_requested;
}

static uint32_t current_stream_generation(void)
{
    portENTER_CRITICAL(&s_stream_mux);
    const uint32_t generation = s_stream_generation;
    portEXIT_CRITICAL(&s_stream_mux);
    return generation;
}

static void set_stream_generation(uint32_t generation)
{
    portENTER_CRITICAL(&s_stream_mux);
    s_stream_generation = generation;
    portEXIT_CRITICAL(&s_stream_mux);
}

static uint32_t decoder_ack_generation(void)
{
    portENTER_CRITICAL(&s_stream_mux);
    const uint32_t generation = s_decoder_ack_generation;
    portEXIT_CRITICAL(&s_stream_mux);
    return generation;
}

static void acknowledge_decoder_reset(uint32_t generation)
{
    omnia_audio_pcm_release_eof_gate();
    portENTER_CRITICAL(&s_stream_mux);
    s_decoder_ack_generation = generation;
    portEXIT_CRITICAL(&s_stream_mux);
    if (s_decoder_reset_ack) (void)xSemaphoreGive(s_decoder_reset_ack);
}

static bool stream_active(uint32_t generation)
{
    return radio_active() && current_stream_generation() == generation;
}

/* Сброс телеметрии [DIAG] (NET+DEC); определён ниже, рядом с push. */
static void diag_net_reset(void);

static void compressed_ring_reset(uint32_t generation)
{
    if (!s_compressed_lock) return;
    if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return;
    omnia_byte_ring_clear(&s_compressed_ring);
    s_compressed_generation = generation;
    s_compressed_eof = false;
    s_compressed_written_bytes = 0U;
    s_compressed_consumed_bytes = 0U;
    xSemaphoreGive(s_compressed_lock);
    if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
    /* Остановка станции/смена поколения: скорость NET и имя кодека в
     * [DIAG] сбрасываются вместе с кольцом. */
    diag_net_reset();
}

static void compressed_ring_mark_eof(uint32_t generation)
{
    if (!s_compressed_lock) return;
    if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return;
    if (s_compressed_generation == generation) s_compressed_eof = true;
    xSemaphoreGive(s_compressed_lock);
    if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
}

/* A broken live connection has reached EOF, but already-decoded PCM remains
 * queued for playback. Reopening the compressed FIFO preserves its buffered
 * bytes while allowing a fresh HTTP response to append after the reconnect. */
static void compressed_ring_reopen(uint32_t generation)
{
    if (!s_compressed_lock) return;
    if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return;
    if (s_compressed_generation == generation) s_compressed_eof = false;
    xSemaphoreGive(s_compressed_lock);
    if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
}

static bool compressed_ring_write(const uint8_t *data, size_t len,
                                  uint32_t generation)
{
    if (len == 0U) return true;
    if (!data || !s_compressed_lock) return false;

    size_t offset = 0U;
    while (offset < len) {
        if (!stream_active(generation) || s_watchdog_reconnect) return false;
        if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return false;
        size_t written = 0U;
        if (s_compressed_generation == generation && stream_active(generation)) {
            written = omnia_byte_ring_write(&s_compressed_ring, data + offset,
                                            len - offset);
            s_compressed_written_bytes += written;
        }
        xSemaphoreGive(s_compressed_lock);
        if (written > 0U) {
            offset += written;
            if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
            continue;
        }
        if (!stream_active(generation) || s_watchdog_reconnect) return false;
        /* Fallback when a callback delivers more bytes than currently free:
         * yield in 1-ms ticks (HZ=1000) while preserving TCP backpressure. */
        if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return true;
}

static size_t compressed_ring_peek(uint8_t *dst, size_t cap,
                                   uint32_t generation, bool *eof)
{
    if (eof) *eof = false;
    if (!dst || cap == 0U || !s_compressed_lock) return 0U;
    if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return 0U;
    size_t copied = 0U;
    if (s_compressed_generation == generation) {
        copied = omnia_byte_ring_peek(&s_compressed_ring, dst, cap);
        if (eof) *eof = s_compressed_eof && copied == omnia_byte_ring_size(&s_compressed_ring);
    }
    xSemaphoreGive(s_compressed_lock);
    return copied;
}

static bool compressed_ring_consume(size_t len, uint32_t generation)
{
    if (!s_compressed_lock) return false;
    if (xSemaphoreTake(s_compressed_lock, portMAX_DELAY) != pdTRUE) return false;
    const bool same_stream = s_compressed_generation == generation;
    const size_t consumed = same_stream
        ? omnia_byte_ring_consume(&s_compressed_ring, len) : 0U;
    s_compressed_consumed_bytes += consumed;
    xSemaphoreGive(s_compressed_lock);
    return same_stream && consumed == len;
}

static void note_decoded_frame_accepted(void)
{
    portENTER_CRITICAL(&s_state_mux);
    ++s_decoded_frame_seq;
    portEXIT_CRITICAL(&s_state_mux);
}

static uint32_t current_decoded_frame_seq(void)
{
    portENTER_CRITICAL(&s_state_mux);
    const uint32_t seq = s_decoded_frame_seq;
    portEXIT_CRITICAL(&s_state_mux);
    return seq;
}

static bool wait_for_decoder_reset(uint32_t generation)
{
    while (current_stream_generation() == generation) {
        if (decoder_ack_generation() == generation) return true;
        if (!s_decoder_reset_ack ||
            xSemaphoreTake(s_decoder_reset_ack, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
    }
    return false;
}

static bool has_suffix_ci(const char *text, const char *suffix)
{
    if (!text || !suffix) return false;
    const size_t n = bounded_strlen(text, OMNIA_RADIO_URL_CAP);
    const size_t m = strlen(suffix);
    if (n == OMNIA_RADIO_URL_CAP || n < m) return false;
    for (size_t i = 0U; i < m; ++i) {
        if (tolower((unsigned char)text[n - m + i]) !=
            tolower((unsigned char)suffix[i])) return false;
    }
    return true;
}

/* ===================== LUFS-автоуровень станции ========================== *
 * Замер K-weighted RMS (BS.1770) идёт в декодере на PCM ДО ресампера:
 * 3 окна по 1.5 с → медиана → trim в половинах дБ → sidecar-файл плейлиста.
 * Итог на AT32: volume_db = ползунок пользователя, replaygain_db =
 * clamp(user+trim, -96, 0) (см. omnia_lufs_replaygain_db). NVS-флаг
 * radio_cfg/lufs_en подгружается в omnia_radio_init (Flash только там). */

static int8_t lufs_trim_lookup(const char *url, bool *found)
{
    if (found) *found = false;
    const omnia_radio_favorites_t *favorites = omnia_radio_favorites_store_get();
    if (!favorites || !url || !url[0]) return 0;
    /* Нормализованный ключ URL: http/https эквивалентны, хост в нижнем
     * регистре, без хвостового '/' — та же нормализация, что и в хранении
     * плейлиста (omnia_radio_favorites_url_key). */
    char want[OMNIA_RADIO_FAV_URL_CAP];
    if (omnia_radio_favorites_url_key(url, want, sizeof(want)) != 0 ||
        want[0] == '\0') {
        return 0;
    }
    /* Под мьютексом store: httpd-задача может memmove-ать список
     * (remove/move) прямо во время итерации. Лок рекурсивный — вызов из
     * обработчика, уже держащего лок, безопасен. */
    omnia_radio_favorites_store_lock();
    int8_t trim = 0;
    for (size_t i = 0U; i < favorites->count; ++i) {
        if (favorites->items[i].url[0] == '\0') continue;
        char have[OMNIA_RADIO_FAV_URL_CAP];
        if (omnia_radio_favorites_url_key(favorites->items[i].url,
                                          have, sizeof(have)) != 0) {
            continue;
        }
        if (strcmp(have, want) == 0) {
            if (found) *found = true;
            trim = favorites->items[i].lufs_trim_half_db;
            break;
        }
    }
    omnia_radio_favorites_store_unlock();
    return trim;
}

void omnia_radio_lufs_apply(void)
{
    portENTER_CRITICAL(&s_lufs_mux);
    const bool active = s_lufs_session;
    const int8_t trim = s_lufs_trim;
    portEXIT_CRITICAL(&s_lufs_mux);
    const float user_db = omnia_web_volume_db();
    const float rg = omnia_lufs_replaygain_db(user_db, active ? trim : 0);
    (void)omnia_at32_set_volume(user_db, rg, 0.0f, 40U);
}

int8_t omnia_radio_lufs_trim_half_db(void)
{
    portENTER_CRITICAL(&s_lufs_mux);
    const int8_t trim = s_lufs_session ? s_lufs_trim : 0;
    portEXIT_CRITICAL(&s_lufs_mux);
    return trim;
}

int8_t omnia_radio_lufs_report_half_db(void)
{
    /* Кадр статуса: поправка отдаётся ТОЛЬКО у активной откалиброванной
     * LUFS-сессии, чей нормализованный s_lufs_url совпадает с нормализованным
     * s_state.requested_url текущей станции. Иначе — маркер 127 (INT8_MAX). */
    bool session = false;
    bool calibrated = false;
    int8_t trim = 0;
    char lufs_url[OMNIA_RADIO_URL_CAP];
    portENTER_CRITICAL(&s_lufs_mux);
    session = s_lufs_session;
    calibrated = s_lufs_calibrated;
    trim = s_lufs_trim;
    copy_text(lufs_url, sizeof(lufs_url), s_lufs_url);
    portEXIT_CRITICAL(&s_lufs_mux);

    char requested_url[OMNIA_WEB_STATE_URL_CAP];
    portENTER_CRITICAL(&s_snapshot_mux);
    copy_text(requested_url, sizeof(requested_url), s_web_snapshot.requested_url);
    portEXIT_CRITICAL(&s_snapshot_mux);

    return omnia_web_radio_lufs_report(session, calibrated, trim,
                                       lufs_url, requested_url);
}

void omnia_radio_lufs_report_url(char *out, size_t cap)
{
    if (!out || cap == 0U) return;
    out[0] = '\0';
    portENTER_CRITICAL(&s_lufs_mux);
    const bool active = s_lufs_session && s_lufs_calibrated && s_lufs_url[0] != '\0';
    if (active) copy_text(out, cap, s_lufs_url);
    portEXIT_CRITICAL(&s_lufs_mux);
    if (out[0] != '\0') {
        char requested_url[OMNIA_WEB_STATE_URL_CAP];
        portENTER_CRITICAL(&s_snapshot_mux);
        copy_text(requested_url, sizeof(requested_url), s_web_snapshot.requested_url);
        portEXIT_CRITICAL(&s_snapshot_mux);
        if (!omnia_web_url_keys_equal(out, requested_url)) {
            out[0] = '\0';
        }
    }
}

void omnia_radio_lufs_refresh(void)
{
    /* Сброс trim из веба: перечитываем значение текущей станции и шлём
     * SET_VOLUME заново. Повторный замер не стартуем здесь (общий мерж
     * состояния с декодером) — после сброса станция измерится при СЛЕДУЮЩЕМ
     * запуске (trim снова 0). */
    char url[OMNIA_RADIO_URL_CAP];
    portENTER_CRITICAL(&s_lufs_mux);
    const bool active = s_lufs_session && s_lufs_url[0] != '\0';
    if (active) copy_text(url, sizeof(url), s_lufs_url);
    portEXIT_CRITICAL(&s_lufs_mux);

    if (active) {
        bool found = false;
        const int8_t trim = lufs_trim_lookup(url, &found);
        if (!found) {
            /* Станцию удалили из плейлиста во время эфира — поправка гаснет. */
            (void)lufs_reset_immediate();
            omnia_radio_lufs_apply();
            return;
        }
        /* Маркер INT8_MAX = калибровка забыта/сброшена: поправка гаснет,
         * замер стартует при следующем старте станции (lufs_session_start).
         * Легальный 0.0 дБ — тоже гасит замер (откалибрована). */
        portENTER_CRITICAL(&s_lufs_mux);
        s_lufs_trim = (trim == INT8_MAX) ? 0 : trim;
        s_lufs_calibrated = (trim != INT8_MAX);
        if (trim != INT8_MAX) s_lufs_measuring = false;
        portEXIT_CRITICAL(&s_lufs_mux);
        web_snapshot_sync_lufs();
    }
    omnia_radio_lufs_apply();
}

/* Конец сессии (стоп/обрыв): trim гаснет, чтобы поправка прошлой станции
 * не влияла на другие источники (USB/тон/локальный файл). */
static void lufs_deactivate(void)
{
    const bool was_active = lufs_reset_immediate();
    if (was_active) omnia_radio_lufs_apply(); /* volume=ползунок, rg=0 */
}

static void lufs_load_enabled(void)
{
    nvs_handle_t h;
    if (nvs_open(RADIO_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t on = 0U;
    if (nvs_get_u8(h, RADIO_NVS_LUFS_EN, &on) == ESP_OK) s_lufs_en = on != 0U;
    nvs_close(h);
}

bool omnia_radio_lufs_enabled(void)
{
    return s_lufs_en;
}

void omnia_radio_lufs_set_enabled(bool on)
{
    s_lufs_en = on;
    nvs_handle_t h; /* вызывается из httpd-задачи — Flash разрешён */
    if (nvs_open(RADIO_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, RADIO_NVS_LUFS_EN, on ? 1U : 0U) == ESP_OK)
        (void)nvs_commit(h);
    nvs_close(h);
}

/* Отложенная запись trim: producer — задача декодера (PSRAM-стек, Flash
 * запрещён), consumer — app_main (внутренний SRAM-стек). Слот один: более
 * свежая калибровка перекрывает не отложенную. */
static void lufs_queue_trim_save(const char *url, int8_t trim)
{
    if (!s_lufs_pending_lock || !url) return;
    xSemaphoreTake(s_lufs_pending_lock, portMAX_DELAY);
    copy_text(s_lufs_pending.url, sizeof(s_lufs_pending.url), url);
    s_lufs_pending.trim = trim;
    s_lufs_pending.valid = true;
    xSemaphoreGive(s_lufs_pending_lock);
}

void omnia_radio_lufs_flush_pending(void)
{
    if (!s_lufs_pending_lock) return;
    if (xSemaphoreTake(s_lufs_pending_lock, 0) != pdTRUE) return; /* кал. в ходе */
    lufs_pending_t job;
    job.valid = s_lufs_pending.valid;
    if (job.valid) {
        job.trim = s_lufs_pending.trim;
        copy_text(job.url, sizeof(job.url), s_lufs_pending.url);
        s_lufs_pending.valid = false;
    }
    xSemaphoreGive(s_lufs_pending_lock);
    if (!job.valid) return;
    if (omnia_radio_favorites_store_set_trim(job.url, job.trim) != ESP_OK) {
        ESP_LOGW(TAG, "LUFS: trim не сохранён, значение осталось в RAM");
    }
}

/* Три окна → медиана → trim; вызывается из декодера. */
static void lufs_finish_calibration(uint32_t generation)
{
    if (!stream_active(generation)) return;
    const float median = omnia_lufs_median3(s_lufs_values[0],
                                            s_lufs_values[1],
                                            s_lufs_values[2]);
    const int8_t trim = omnia_lufs_trim_half_db(OMNIA_LUFS_TARGET_DB, median);
    char lufs_url[OMNIA_RADIO_URL_CAP];
    portENTER_CRITICAL(&s_lufs_mux);
    if (!s_lufs_session || !s_lufs_measuring) {
        portEXIT_CRITICAL(&s_lufs_mux);
        return;
    }
    s_lufs_measuring = false;
    s_lufs_windows = 0U;
    s_lufs_trim = trim;
    s_lufs_calibrated = true;
    copy_text(lufs_url, sizeof(lufs_url), s_lufs_url);
    portEXIT_CRITICAL(&s_lufs_mux);

    if (!stream_active(generation)) {
        (void)lufs_reset_immediate();
        return;
    }

    web_snapshot_sync_lufs();

    /* Сохранение — компактный sidecar (≤18 КиБ): переживает стриминг,
     * в отличие от полного перезаписа плейлиста на 2048 станций. Пишем
     * только в отложенный слот (см. lufs_pending_t): стек декодера в Octal
     * PSRAM, Flash-вызов отсюда — краш. Фактическую запись выполняет
     * app_main() (стек во внутренней SRAM) из главного цикла. */
    lufs_queue_trim_save(lufs_url, trim);
    const int tenths = (int)trim * 5;
    ESP_LOGI(TAG, "LUFS: медиана %.1f LUFS -> trim %d.%d дБ (запись — из app_main)",
             (double)median, tenths / 10,
             (tenths < 0 ? -(tenths % 10) : tenths % 10));
    omnia_diag_event("LUFS: автоуровень станции %d.%d дБ",
                     tenths / 10, (tenths < 0 ? -(tenths % 10) : tenths % 10));
    omnia_radio_lufs_apply();
}

/* Подача PCM в замер (стерео int32 до ресампера). Окно тишины обнуляет
 * серию — мёртвый поток не должен выставлять +12 дБ. */
static void lufs_meter_step(const int32_t *pcm, size_t frames, uint32_t hz,
                            uint32_t generation)
{
    if (s_lufs_meter.fs != (float)hz) {
        omnia_lufs_meter_reset(&s_lufs_meter, (float)hz);
        portENTER_CRITICAL(&s_lufs_mux);
        s_lufs_windows = 0U;
        portEXIT_CRITICAL(&s_lufs_mux);
    }
    size_t off = 0U;
    while (stream_active(generation) && lufs_is_measuring() && off < frames) {
        const uint32_t before = s_lufs_meter.fed_frames;
        omnia_lufs_meter_feed(&s_lufs_meter, pcm + off * 2U, frames - off, 2U);
        const uint32_t after = s_lufs_meter.fed_frames;
        off += (after > before) ? (size_t)(after - before) : (frames - off);
        if (!omnia_lufs_meter_window_done(&s_lufs_meter)) break;
        const float lufs = omnia_lufs_meter_lufs(&s_lufs_meter);
        omnia_lufs_meter_restart_window(&s_lufs_meter);
        if (!(lufs > OMNIA_LUFS_SILENCE_FLOOR)) {
            portENTER_CRITICAL(&s_lufs_mux);
            s_lufs_windows = 0U; /* тишина — серия заново */
            portEXIT_CRITICAL(&s_lufs_mux);
            continue;
        }
        uint8_t win_count = 0U;
        portENTER_CRITICAL(&s_lufs_mux);
        if (s_lufs_windows < 3U) {
            s_lufs_values[s_lufs_windows++] = lufs;
        }
        win_count = s_lufs_windows;
        portEXIT_CRITICAL(&s_lufs_mux);
        if (win_count >= 3U) lufs_finish_calibration(generation);
    }
}

/* Первый PCM сессии: станция, trim, замер (если авто-уровень включён) и
 * ОБЯЗАТЕЛЬНОЕ применение громкости — чистит поправку прошлой станции. */
static void lufs_session_start(uint32_t native_hz, uint32_t generation)
{
    if (!stream_active(generation)) return;
    char req_url[OMNIA_RADIO_URL_CAP];
    portENTER_CRITICAL(&s_state_mux);
    copy_text(req_url, sizeof(req_url), s_state.requested_url);
    portEXIT_CRITICAL(&s_state_mux);

    bool found = false;
    const int8_t raw = lufs_trim_lookup(req_url, &found);
    if (!stream_active(generation)) return;
    /* INT8_MAX — маркер «ещё не откалибрована» (§Часть2): в тракт не идёт,
     * стартует замер; 0 — легальная калибровка 0.0 дБ, замер не нужен. */
    const int8_t trim_val = (raw == INT8_MAX) ? 0 : raw;
    const bool calibrated = found && (raw != INT8_MAX);
    const bool start_measure = s_lufs_en && found && (raw == INT8_MAX);

    portENTER_CRITICAL(&s_lufs_mux);
    copy_text(s_lufs_url, sizeof(s_lufs_url), req_url);
    s_lufs_trim = trim_val;
    s_lufs_calibrated = calibrated;
    s_lufs_session = found;
    s_lufs_measuring = start_measure;
    s_lufs_windows = 0U;
    portEXIT_CRITICAL(&s_lufs_mux);

    if (!stream_active(generation)) {
        (void)lufs_reset_immediate();
        return;
    }

    web_snapshot_sync_lufs();

    if (start_measure) {
        omnia_lufs_meter_reset(&s_lufs_meter, (float)native_hz);
        ESP_LOGI(TAG, "LUFS: старт авто-калибровки станции (3 окна по 1.5 с)");
    }
    omnia_radio_lufs_apply();
}

static void set_state(omnia_radio_state_t state, const char *error)
{
    portENTER_CRITICAL(&s_state_mux);
    s_state.state = state;
    copy_text(s_state.error, sizeof(s_state.error), error);
    portEXIT_CRITICAL(&s_state_mux);
    web_snapshot_sync_from_state(false);
}

static bool record_stream_error(uint32_t generation, const char *message)
{
    /* Pair the epoch check with the ERROR state update. A late HTTP callback or
     * decoder result from the previous station must not stop/flush its successor.
     * Единственная намеренная вложенность радио-спинлоков: порядок всегда
     * s_stream_mux -> s_state_mux (обратного пути нет, взаимоблокировки нет).
     * Разбиение на две секции открыло бы гонку: queue_command_ex() сменяет
     * поколение без ожидания воркера, и устаревшая ошибка попала бы в новую станцию. */
    portENTER_CRITICAL(&s_stream_mux);
    const bool current = s_stream_generation == generation && !s_stop_requested;
    if (current) {
        s_stop_requested = true;
        portENTER_CRITICAL(&s_state_mux);
        s_state.state = OMNIA_RADIO_ERROR;
        copy_text(s_state.error, sizeof(s_state.error), message);
        portEXIT_CRITICAL(&s_state_mux);
    }
    portEXIT_CRITICAL(&s_stream_mux);
    if (!current) return false;
    web_snapshot_sync_from_state(false);

    /* The ring mutex serializes this flush with a write already in flight;
     * subsequent decoder writes see the stopped stream epoch. */
    omnia_audio_pcm_stream_reset(false);
    ESP_LOGW(TAG, "%s", message ? message : "radio stream error");
    return true;
}

static void fail_stream(uint32_t generation, const char *message)
{
    /* record_stream_error() flips s_stop_requested, which makes the network
     * task leave its bounded read loop within one read timeout and clean up
     * the HTTP client on its own. No cross-thread client calls: they raced
     * esp_http_client_cleanup() and double-freed the TLS state (tlsf_free:
     * block already marked as free). */
    if (record_stream_error(generation, message))
        lufs_deactivate(); /* обрыв эфира: trim гаснет, rg=0 для прочих источников */
}

/* Человеческое имя станции: непустое и не служебный идентификатор. UUID
 * station_id («Radio 019e214d-…» либо чистые 32 hex) именем не является —
 * такое значение не должно становиться «авторитетным» и перебивать ICY-имя. */
static bool human_station_name(const char *name)
{
    if (!name || !*name) return false;
    const char *p = name;
    if ((p[0] == 'R' || p[0] == 'r') && (p[1] == 'a' || p[1] == 'A') &&
        (p[2] == 'd' || p[2] == 'D') && (p[3] == 'i' || p[3] == 'I') &&
        (p[4] == 'o' || p[4] == 'O') && p[5] == ' ') p += 6;
    size_t hex = 0U, dashes = 0U;
    for (const char *q = p; *q; ++q) {
        const bool is_hex = (*q >= '0' && *q <= '9') ||
                            (*q >= 'a' && *q <= 'f') ||
                            (*q >= 'A' && *q <= 'F');
        if (is_hex) ++hex;
        else if (*q == '-') ++dashes;
        else return true;  /* обычные символы — точно человекочитаемое имя */
    }
    const size_t len = hex + dashes; /* длина «голого» хвоста после префикса */
    if (dashes == 4U && hex == 32U && len == 36U) return false; /* UUID */
    if (dashes == 0U && hex == 32U && len == 32U) return false;  /* raw hex */
    return true;
}

/* The mailbox item is static as well: Play/Stop calls may come from HTTPD or
 * other tasks, so serialize the small copy before xQueueOverwrite(). */
static esp_err_t queue_command_ex(radio_cmd_kind_t kind,
                                  const char *url, const char *station,
                                  bool finite_track)
{
    if (!s_queue || !s_submit_lock || !s_compressed_lock || !s_decoder_task) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Ограниченное ожидание вместо бесконечного: HTTP-задача (httpd) не может
     * зависнуть на мьютексе воркера. Занято дольше 50 мс — ESP_ERR_TIMEOUT,
     * команда не ставится, вызывающий решает (повторить или ответить 503). */
    if (xSemaphoreTake(s_submit_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    ++s_submit_generation;
    if (s_submit_generation == 0U) ++s_submit_generation;
    s_submit_command.kind = kind;
    s_submit_command.generation = s_submit_generation;
    s_submit_command.finite_track = (kind == RADIO_CMD_PLAY) ? finite_track : false;
    copy_text(s_submit_command.url, sizeof(s_submit_command.url), url);
    copy_text(s_submit_command.station, sizeof(s_submit_command.station), station);
    s_stop_requested = true;
    s_watchdog_reconnect = false; /* новая команда — хвост старого watchdog'а не тащим */
    s_finite_track = (kind == RADIO_CMD_PLAY) ? finite_track : false;
    s_decoder_eof_reached = false;
    s_decoded_any = false;
    s_natural_eof = false;
    set_stream_generation(s_submit_generation);
    s_paused = false;
    s_pause_muted = false;
    /* Disable producers before flushing. The decoder acknowledges this epoch
     * before a new network request can re-enable PCM writes. The network task
     * notices the new generation within one read timeout, tears the previous
     * HTTP session down itself and then dequeues this command. */
    omnia_audio_pcm_release_eof_gate();
    omnia_audio_pcm_stream_reset(false);
    compressed_ring_reset(s_submit_generation);

    /* Немедленный сброс LUFS-сессии на каждом PLAY и STOP ДО смены
     * s_state.requested_url: старый trim и s_lufs_url не могут просочиться
     * в новую станцию или в кадр статуса сразу после STOP. s_lufs_pending
     * при этом сохраняется для flush. */
    const bool lufs_was_active = lufs_reset_immediate();

    /* Аудит §7.2: идентичность станции — детерминированная от ИСХОДНОГО
     * запрошенного URL (FNV-1a 64). Редиректы меняют только рабочий
     * s_worker.url; эти поля не перезаписываются никогда. */
    char station_id[OMNIA_STATION_ID_CAP];
    omnia_station_id_from_url(s_submit_command.url, station_id);

    portENTER_CRITICAL(&s_state_mux);
    s_state.state = (kind == RADIO_CMD_PLAY) ? OMNIA_RADIO_CONNECTING : OMNIA_RADIO_STOPPED;
    s_state.error[0] = '\0';
    if (kind == RADIO_CMD_PLAY) {
        /* На STOP станция, трек и параметры потока сохраняются, чтобы на экране
         * было видно, что именно запустится по кнопке Play. Очистка — только
         * при запуске нового потока (RADIO_CMD_PLAY). */
        s_state.title[0] = '\0';
        s_state.codec[0] = '\0';
        s_state.content_type[0] = '\0';
        s_state.bitrate_kbps = 0U;
        s_state.bits_per_sample = 0U;
        s_state.sample_rate_hz = 0U;
        s_icy_bitrate_kbps = 0U;
        copy_text(s_state.url, sizeof(s_state.url), s_submit_command.url);
        copy_text(s_state.station, sizeof(s_state.station), s_submit_command.station);
        copy_text(s_state.requested_url, sizeof(s_state.requested_url),
                  s_submit_command.url);
        copy_text(s_state.station_id, sizeof(s_state.station_id), station_id);
        /* Человеческое имя из запроса (name/title) главнее ICY icy-name;
         * URL-дубликат и UUID-подобные значения авторитетными не считаем —
         * имён из запроса нет, пусть называет станция сама. */
        s_station_name_authoritative =
            human_station_name(s_submit_command.station) &&
            strcmp(s_submit_command.station, s_submit_command.url) != 0;
    }
    portEXIT_CRITICAL(&s_state_mux);

    web_snapshot_sync_from_state(kind == RADIO_CMD_PLAY);

    const BaseType_t queued = xQueueOverwrite(s_queue, &s_submit_command);
    xSemaphoreGive(s_submit_lock);
    if (lufs_was_active) {
        omnia_radio_lufs_apply(); /* volume=ползунок, rg=0 вне критических секций */
    }
    return queued == pdPASS ? ESP_OK : ESP_FAIL;
}

static esp_err_t queue_command(radio_cmd_kind_t kind,
                               const char *url, const char *station)
{
    return queue_command_ex(kind, url, station, false);
}

static void update_title(const char *title)
{
    if (!title || !*title) return;
    /* Parser already bounds and sanitizes the title; avoid a nested stack copy
     * while in the HTTP data callback. */
    portENTER_CRITICAL(&s_state_mux);
    copy_text(s_state.title, sizeof(s_state.title), title);
    portEXIT_CRITICAL(&s_state_mux);
}

static void update_content_type(const char *content_type)
{
    if (!content_type) return;
    portENTER_CRITICAL(&s_state_mux);
    copy_text(s_state.content_type, sizeof(s_state.content_type), content_type);
    portEXIT_CRITICAL(&s_state_mux);
}

static void update_mp3_format(uint32_t bitrate_kbps, uint32_t sample_rate_hz)
{
    portENTER_CRITICAL(&s_state_mux);
    copy_text(s_state.codec, sizeof(s_state.codec), "MP3");
    s_state.bitrate_kbps = (uint16_t)bitrate_kbps;
    /* minimp3 всегда декодирует в 16 бит — это и есть реальная входная
     * битность MP3-потока (Этап 2.1, флагманский бейдж «Сейчас играет»). */
    s_state.bits_per_sample = 16U;
    s_state.sample_rate_hz = sample_rate_hz;
    portEXIT_CRITICAL(&s_state_mux);
    web_snapshot_sync_from_state(false);
}

static bool text_contains_ci(const char *text, const char *needle)
{
    if (!text || !needle || !*needle) return false;
    const size_t text_len = strlen(text);
    const size_t needle_len = strlen(needle);
    if (needle_len > text_len) return false;
    for (size_t i = 0U; i <= text_len - needle_len; ++i) {
        size_t j = 0U;
        while (j < needle_len && tolower((unsigned char)text[i + j]) ==
                                   tolower((unsigned char)needle[j])) ++j;
        if (j == needle_len) return true;
    }
    return false;
}

static bool text_starts_ci(const char *text, const char *prefix)
{
    if (!text || !prefix) return false;
    while (*prefix != '\0') {
        if (*text == '\0' || tolower((unsigned char)*text) !=
                              tolower((unsigned char)*prefix)) return false;
        ++text;
        ++prefix;
    }
    return true;
}

static bool url_path_has_suffix_ci(const char *url, const char *suffix)
{
    if (!url || !suffix) return false;
    const char *end = strchr(url, '?');
    if (!end) end = strchr(url, '#');
    if (!end) end = url + strlen(url);
    const size_t slen = strlen(suffix);
    if ((size_t)(end - url) < slen) return false;
    return has_suffix_ci(end - slen, suffix);
}

static bool content_type_is_mp4(const char *content_type, const char *url)
{
    if (url_path_has_suffix_ci(url, ".m4a") ||
        url_path_has_suffix_ci(url, ".mp4")) {
        return true;
    }
    if (!content_type || !*content_type) return false;
    return text_contains_ci(content_type, "mp4") ||
           text_contains_ci(content_type, "m4a");
}

static bool content_type_is_unsupported(const char *content_type, const char *url)
{
    (void)url;
    if (!content_type || !*content_type) return false;
    if (text_starts_ci(content_type, "audio/")) {
        /* Поддерживаем MP3, AAC/HE-AAC, FLAC, Ogg (FLAC/Opus/Vorbis), Opus, Vorbis
         * и прогрессивный ISO BMFF (audio/mp4, audio/x-m4a, audio/m4a). */
        return !text_contains_ci(content_type, "mpeg") &&
               !text_contains_ci(content_type, "mp3") &&
               !text_contains_ci(content_type, "mpg") &&
               !text_contains_ci(content_type, "flac") &&
               !text_contains_ci(content_type, "aac") &&
               !text_contains_ci(content_type, "opus") &&
               !text_contains_ci(content_type, "vorbis") &&
               !text_contains_ci(content_type, "ogg") &&
               !text_contains_ci(content_type, "mp4") &&
               !text_contains_ci(content_type, "m4a");
    }
    if (text_starts_ci(content_type, "video/")) {
        /* NAS/телефоны/DLNA нередко отдают .m4a/.mp4 с Content-Type: video/mp4. */
        if (text_contains_ci(content_type, "mp4") &&
            !text_contains_ci(content_type, "mpeg")) {
            return false;
        }
        return true;
    }
    /* application/ogg, application/aac, application/flac, application/mp4 —
     * контейнер подтверждает байтовая детекция или ISO BMFF демуксер. */
    return false;
}

/* ЕДИНСТВЕННЫЙ контроллер частоты радио (аудит §5.3, P1): полная транзакция
 * MUTE → drain/reset (omnia_audio_set_sample_rate чистит PCM-ring) → SET_FS →
 * UNMUTE. Ручной SET_FS из веба во время эфира запрещён (h_fs → 409), а вне
 * эфира omnia_radio_sync_fs() синхронизирует s_fs_hz до первого кадра. */
static esp_err_t set_audio_rate(uint32_t hz)
{
    if (hz != 44100U && hz != 48000U) return ESP_ERR_NOT_SUPPORTED;

    /* Reconcile against the actual DSP status first (the web UI may have changed Fs). */
    omnia_at32_status_t before = {0};
    if (!omnia_at32_get_recent_status(&before, RADIO_AT32_STATUS_MAX_AGE_MS))
        return ESP_ERR_INVALID_STATE;
    const bool actual_rate_known = before.sample_rate_hz == 44100U ||
                                   before.sample_rate_hz == 48000U;
    if (actual_rate_known) s_fs_hz = before.sample_rate_hz;
    if (actual_rate_known && hz == before.sample_rate_hz) {
        const esp_err_t audio_err = omnia_audio_set_sample_rate(hz);
        if (audio_err == ESP_OK) s_fs_hz = hz;
        return audio_err;
    }

    /* Unknown or different AT32 Fs is explicitly negotiated before PCM can be
     * enabled; leave a quiet settling window at the sample-rate boundary. */
    const bool was_muted = before.muted != 0U;
    const omnia_cmd_mute_t mute = { .ramp_ms = 50U, .hard_xsmt = 0U };
    esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute), 400U);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(55));
    const omnia_cmd_set_fs_t fs = { .sample_rate_hz = hz, .word_bits = 24U };
    err = omnia_at32_send_cmd_sync(OMNIA_CMD_SET_FS, &fs, sizeof(fs), 400U);
    if (err == ESP_OK) {
        err = omnia_audio_set_sample_rate(hz);
        if (err == ESP_OK) s_fs_hz = hz;
    }
    if (!was_muted) {
        const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
        const esp_err_t unmute_err = omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, &unmute, sizeof(unmute), 400U);
        if (err == ESP_OK) err = unmute_err;
    }
    return err;
}

/* Диагностика buffering-watchdog (определена ниже, перед autoheal_wait). */
static size_t compressed_ring_used(void);
/* Последняя станция для автозапуска (Этап 2.1; определена рядом с NVS внизу). */
static void radio_save_last_station(const char *url, const char *name);

static void write_pcm_s32(const int32_t *pcm, size_t frames, uint32_t native_hz,
                          uint32_t generation, bool *pcm_stream_ready);

/* §Часть2 (сетевой буфер): авто-глубина по потоку, когда в Web-UI выбран
 * «Авто (по потоку)» (NVS 0): ≤192 kbps → 800 мс, 256–320 kbps → 1500 мс,
 * Lossless FLAC >700 kbps → 4000 мс; прочее (в т.ч. битрейт ещё неизвестен)
 * → 1500 мс. Audio-слой принимает разрешение только в авто-режиме — ручной
 * пресет 600/1500/2500 из NVS/Web никуда не сдвигается. Вызывается из
 * write_pcm_s32 на каждом кадре: критическая секция + сравнение с прошлым
 * разрешением дёшевы, реальный apply — только при смене кодека/битрейта.
 * §Часть1-финал (дальний Hi-Res, пакет «стабилизация живого эфира»):
 * в авто-режиме для FLAC >700 kbps воспроизведение ОТКРЫВАЕТСЯ сразу на
 * полной цели AUTO_FLAC_MS (4000 мс) — стартовый кап считается от этой же
 * цели (omnia_start_timeout_us: 4000 мс → 20 с), поэтому волны скорости
 * на 24-битных потоках (SECTOR) больше не роняют подушку до u=1, а
 * переподключение после TCP EOF (Auto-Heal 0.9–3.0 с) проходит без
 * опустошения PCM-кольца. */
static void radio_auto_prebuffer_sync(void)
{
    if (!omnia_audio_prebuffer_is_auto()) return;
    char codec[8];
    uint16_t kbps;
    portENTER_CRITICAL(&s_state_mux);
    copy_text(codec, sizeof(codec), s_state.codec);
    kbps = s_state.bitrate_kbps;
    portEXIT_CRITICAL(&s_state_mux);

    uint32_t want = OMNIA_PCM_PREBUFFER_BALANCED_MS; /* 1500 мс по умолчанию */
    const bool flac = strstr(codec, "FLAC") != NULL || strstr(codec, "flac") != NULL;
    if (flac && kbps > 700U) {
        want = OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS;      /* 4000 мс — сразу цель */
    } else if (kbps > 0U && kbps <= 192U) {
        want = OMNIA_PCM_PREBUFFER_AUTO_LOW_MS;       /* 800 мс */
    }
    omnia_audio_set_prebuffer_auto_ms(want);
    /* Lossless >700 kbps: первый underrun PCM сразу поднимает порог до
     * 4000 мс (OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS), минуя шаг +50 мс. */
    omnia_audio_set_prebuffer_flac_ms(
        (flac && kbps > 700U) ? OMNIA_PCM_PREBUFFER_AUTO_FLAC_MS : 0U);
}

/* MP3-путь (int16-адаптер minimp3) сводится к общему write_pcm_s32:
 * нативная частота уходит ресамплеру, состояние кодека — в update_mp3_format. */
static void write_decoded_pcm(const int16_t *pcm, int samples, int channels,
                              uint32_t hz, uint32_t bitrate_kbps,
                              uint32_t generation, bool *pcm_stream_ready)
{
    if (!pcm || !s_pcm_block || !pcm_stream_ready || samples <= 0 || samples > 1152 ||
        (channels != 1 && channels != 2) || !stream_active(generation)) return;
    for (int i = 0; i < samples; ++i) {
        const int16_t l = pcm[i * channels];
        const int16_t r = (channels == 1) ? l : pcm[i * channels + 1];
        s_pcm_block[i * 2] = (int32_t)l * 65536;
        s_pcm_block[i * 2 + 1] = (int32_t)r * 65536;
    }
    update_mp3_format(bitrate_kbps, hz);
    write_pcm_s32(s_pcm_block, (size_t)samples, hz, generation, pcm_stream_ready);
}

/* Единый вход PCM в кольцо (Stage-2 §5.4): ресампл нативной частоты декодера
 * под I2S 44,1/48 кГц + транзакция set_audio_rate → stream_reset(true).
 * Вызывается из write_decoded_pcm (MP3) и из плагин-ветки FLAC/AAC (int32). */
static void write_pcm_s32(const int32_t *pcm, size_t frames, uint32_t native_hz,
                          uint32_t generation, bool *pcm_stream_ready)
{
    if (!pcm || !pcm_stream_ready || frames == 0U || !stream_active(generation)) return;
    const uint32_t hz = omnia_resample_target(native_hz);
    if (hz != 44100U && hz != 48000U) {
        fail_stream(generation, "Неподдерживаемая частота потока: нет цели 44,1/48 кГц");
        return;
    }
    if (!*pcm_stream_ready || hz != s_fs_hz) {
        const esp_err_t rate_err = set_audio_rate(hz);
        if (rate_err != ESP_OK) {
            fail_stream(generation, "AT32 не принял частоту потока");
            return;
        }
        if (!stream_active(generation)) return;
        if (!*pcm_stream_ready) {
            /* Первый декодированный кадр задаёт формат и Fs AT32; только
             * теперь PCM пускается в кольцо — адаптивный порог prebuffer
             * держит I2S молчающим до полной стартовой подушки. */
            omnia_audio_pcm_stream_reset(true);
            *pcm_stream_ready = true;
            char station[OMNIA_RADIO_STATION_CAP];
            char content_type[OMNIA_RADIO_CONTENT_TYPE_CAP];
            char codec[8];
            portENTER_CRITICAL(&s_state_mux);
            copy_text(station, sizeof(station), s_state.station);
            copy_text(content_type, sizeof(content_type), s_state.content_type);
            copy_text(codec, sizeof(codec), s_state.codec);
            portEXIT_CRITICAL(&s_state_mux);
            ESP_LOGI(TAG, "Radio locked: codec=%s station=%s type='%s' native=%lu Hz -> I2S %lu Hz; PCM prebuffer enabled",
                     codec[0] ? codec : "?",
                     station[0] ? station : "Internet Radio",
                     content_type[0] ? content_type : "unknown",
                     (unsigned long)native_hz, (unsigned long)hz);
            /* LUFS: станция сессии, её trim на тракт и, при включённом
             * авто-уровне, старт замера (3 окна по 1.5 с). */
            lufs_session_start(native_hz, generation);
        }
    }
    /* Авто-пресет буфера: кодек/битрейт потока уже в s_state (update_mp3_format
     * или плагин-ветка шли раньше) — применить при их смене, пока выбран «Авто». */
    radio_auto_prebuffer_sync();
    if (s_paused || !stream_active(generation)) return;
    /* LUFS-замер копит PCM до ресампера (нативная частота потока). */
    if (lufs_is_measuring()) lufs_meter_step(pcm, frames, native_hz, generation);
    /* Этап 2.1: снятие стартового капа переехало в radio_decoder_task —
     * здесь (первый PCM-кадр) звук ещё НЕ пошёл: adaptive prebuffer-гейт
     * не пропустил кольцо в I2S. Ранний снимок капа на первом кадре как раз
     * и позволял BUFFERING-watchdog'у перехватывать старт (35-секундные
     * циклы Auto-Heal на стенде) вместо единого стартового капа. */

    if (native_hz == hz) {
        /* Частоты совпали — ресамплер не нужен, пишем как есть. */
        size_t offset = 0U;
        while (offset < frames && !s_paused && stream_active(generation)) {
            const size_t written = omnia_audio_pcm_write(&pcm[offset * 2U],
                                                          frames - offset);
            offset += written;
            if (offset < frames && stream_active(generation))
                vTaskDelay(pdMS_TO_TICKS(1));
        }
        if (offset > 0U) note_decoded_frame_accepted();
        return;
    }

    if (s_resample_in_hz != native_hz) {
        omnia_resample_init(&s_resample, native_hz, hz);
        s_resample_in_hz = native_hz;
    }
    /* Порция входа режется так, чтобы фазовый остаток гарантированно
     * влезал в s_resample_out (см. контракт omnia_resample_process). */
    const size_t out_cap = RADIO_PLUGIN_MAX_FRAMES;
    size_t in_off = 0U;
    size_t total_written = 0U;
    while (in_off < frames && !s_paused && stream_active(generation)) {
        size_t chunk = frames - in_off;
        const size_t max_chunk = (out_cap - 2U) * native_hz / hz;
        if (chunk > max_chunk) chunk = max_chunk;
        const size_t produced = omnia_resample_process(
            &s_resample, &pcm[in_off * 2U], chunk, s_resample_out, out_cap);
        size_t woff = 0U;
        while (woff < produced && !s_paused && stream_active(generation)) {
            const size_t written = omnia_audio_pcm_write(&s_resample_out[woff * 2U],
                                                          produced - woff);
            woff += written;
            total_written += written;
            if (woff < produced && stream_active(generation))
                vTaskDelay(pdMS_TO_TICKS(1));
        }
        in_off += chunk;
    }
    if (total_written > 0U) note_decoded_frame_accepted();
}

/* Детекция кодека сессии (Stage-2 §5.1a): байтовые сигнатуры главнее
 * Content-Type — MIME помогает только пока в окне меньше4 байт. Решение
 * принимается один раз на первом окне сессии. */
static session_codec_t detect_session_codec(const char *content_type,
                                            const uint8_t *b, size_t n)
{
    if (n >= 4U) {
        if (b[0] == 'f' && b[1] == 'L' && b[2] == 'a' && b[3] == 'C')
            return SESSION_FLAC;
        if (b[0] == 'O' && b[1] == 'g' && b[2] == 'g' && b[3] == 'S') {
            /* Различаем кодек внутри первых страниц OggS (до 512 Б):
             *  - Ogg-FLAC:   'fLaC' (внутри BOS-пакета 0x7F 'F''L''A''C'… или raw)
             *  - Ogg-Opus:   'OpusHead' (RFC 7845)
             *  - Ogg-Vorbis: '\x01vorbis' (Vorbis I identification header) */
            const size_t lim = (n < RADIO_OGG_DETECT_MAX_BYTES)
                                   ? n : RADIO_OGG_DETECT_MAX_BYTES;
            for (size_t i = 4U; i + 4U <= lim; ++i) {
                if (b[i] == 'f' && b[i + 1] == 'L' && b[i + 2] == 'a' &&
                    b[i + 3] == 'C')
                    return SESSION_FLAC;
                if (i + 8U <= lim && memcmp(b + i, "OpusHead", 8U) == 0)
                    return SESSION_OPUS;
                if (i + 7U <= lim && b[i] == 0x01U &&
                    memcmp(b + i + 1U, "vorbis", 6U) == 0)
                    return SESSION_VORBIS;
            }
            return SESSION_UNKNOWN;
        }
        const bool content_aac = content_type != NULL &&
            text_contains_ci(content_type, "aac");
        if (b[0] == 0xFFU && (b[1] & 0xE0U) == 0xE0U) {
            /* ADTS: sync 11111111 11111xxx + layer == 00 (AAC). Слой
             * 01/10/11 — MPEG audio (Layer III/II/I): для MIME audio/aac/
             * aacp (Naim Radio, Radio Caprice) ВСЁ ЖЕ AAC — поток никогда
             * не уходит в minimp3, а AAC-плагин дожидается первого
             * валидного ADTS-заголовка. Без aac-MIME — как раньше MP3. */
            if ((b[1] & 0x06U) == 0U) return SESSION_AAC;
            if (content_aac) return SESSION_AAC;
            return SESSION_MP3;
        }
        if (b[0] == 'I' && b[1] == 'D' && b[2] == '3' &&
            (b[3] == 3U || b[3] == 4U)) {
            /* ID3v2.3/2.4 (раньше версия сравнивалась с 7 — константа
             * 0x04U+0x03U — и никогда не совпадала с 3/4: тег уходил в
             * no-sync discard вместо точного пропуска).
             * По умолчанию MP3; FLAC/AAC с префиксным тегом — сессия
             * остаётся UNKNOWN: контроллер пропустит тег точно по размеру
             * (omnia_mp3_id3v2_size) и детекция повторится на байтах после
             * тега, где MIME audio/aac/aacp даст SESSION_AAC. */
            if (content_type &&
                (text_contains_ci(content_type, "flac") || content_aac))
                return SESSION_UNKNOWN;
            return SESSION_MP3;
        }
        /* MIME audio/aac/aacp с метаданными/мусором до первого ADTS —
         * всё равно AAC (не MP3): плагин сожжёт мусор до синхра. */
        if (content_aac) return SESSION_AAC;
        if (content_type) {
            if (text_contains_ci(content_type, "opus")) return SESSION_OPUS;
            if (text_contains_ci(content_type, "vorbis")) return SESSION_VORBIS;
        }
        return SESSION_UNKNOWN;
    }
    if (content_type) {
        if (text_contains_ci(content_type, "flac")) return SESSION_FLAC;
        if (text_contains_ci(content_type, "opus")) return SESSION_OPUS;
        if (text_contains_ci(content_type, "vorbis")) return SESSION_VORBIS;
        if (text_contains_ci(content_type, "aac")) return SESSION_AAC;
        if (text_contains_ci(content_type, "mpeg") ||
            text_contains_ci(content_type, "mp3"))
            return SESSION_MP3;
    }
    return SESSION_UNKNOWN;
}

/* Уступка Core-1 задачам (IDLE1 сбрасывает task_wdt за 5 с): сплошная
 * работа декодера не должна держать ядро дольше 250 мс. Хелпер ВЫЗЫВАЕТСЯ
 * из всех веток цикла — на вершине, после mp3dec_decode_frame (поиск
 * кадра/сброс мусора) и в ветке no-sync discard — чтобы ни одна ветка
 * не могла пропустить yield при сплошном переборе байтов. 1 тик
 * pdMS_TO_TICKS(1) при HZ=1000 равен 1 мс; частые паузы недопустимы —
 * они отнимали ~50 % ядра, поэтому интервал держим 250 мс (доля пауз ≤4 %). */
static void decoder_yield_if_due(int64_t *last_yield_us)
{
    const int64_t now_us = esp_timer_get_time();
    if (now_us - *last_yield_us >= RADIO_DECODER_YIELD_INTERVAL_US) {
        /* ВСЕГДА уходим в сон на 1 тик, а не taskYIELD(): taskYIELD() лишь
         * отдаёт квант задачам того же приоритета и НЕ пускает к ядру IDLE1
         * с более низким приоритетом — на тяжёлом HE-AAC/SBR (AsiaFM,
         * ~30 мс на кадр) IDLE1 не получал квант и task_wdt срабатывал на
         * Core 1. При CONFIG_FREERTOS_HZ == 1000 vTaskDelay(pdMS_TO_TICKS(1))
         * — это 1 мс раз в 250 мс (доля пауз ≤ 0.4 %), гарантированно
         * сбрасывает task_wdt на любом HE-AAC/FLAC; старые 250-мс паузы
         * между кадрами не возвращаются. */
        vTaskDelay(pdMS_TO_TICKS(1));
        *last_yield_us = esp_timer_get_time();
    }
}

static void radio_decoder_task(void *arg)
{
    (void)arg;
    uint32_t generation = 0U;
    bool pcm_stream_ready = false;
    bool mp3_frame_seen = false;
    /* Остаток ID3v2-тега, который ещё надо выплюнуть из кольца (аудит §7.1). */
    uint32_t id3_skip_remaining = 0U;
    /* Дедлайн buffering-watchdog: 0 = не взведён (аудит §7.1). */
    int64_t buffer_fill_deadline_us = 0;
    /* Stage-2 §5.3/§5.4: пауза пропуска ID3 (не ест стартовый потолок)
     * и база «без роста» — окно 6 с сбрасывается только от растущих
     * PCM/сжатого. */
    int64_t id3_pause_from_us = 0;
    size_t pcm_frames_prev = 0;
    size_t compressed_prev_used = 0;
    /* Размер сжатого кольца на прошлой итерации (Часть 2: «кольцо
     * изменилось → уступаем без сна», устранение провалов n=0). */
    size_t ring_prev = 0U;
    /* Этап 2.1: регулярная уступка Core-1 задачам (IDLE1 сбрасывает task_wdt
     * за 5 с) — без неё HE-AAC/SBR крутит цикл сплошняком и уводит систему
     * в Task Watchdog. Плюс окно оценки битрейта FLAC/AAC по входным байтам. */
    int64_t last_yield_us = esp_timer_get_time();
    omnia_bitrate_t bitrate;
    uint16_t published_kbps = 0U;
    unsigned plugin_zero_progress = 0U;
    bool plugin_drain_pending = false;
    omnia_bitrate_reset(&bitrate);
    mp3dec_init(&s_mp3);

    for (;;) {
        const uint32_t requested_generation = current_stream_generation();
        if (requested_generation != generation) {
            generation = requested_generation;
            pcm_stream_ready = false;
            mp3_frame_seen = false;
            id3_skip_remaining = 0U;
            buffer_fill_deadline_us = 0;
            id3_pause_from_us = 0;
            pcm_frames_prev = 0;
            compressed_prev_used = 0;
            s_resample_in_hz = 0U;
            if (s_plugin_ops) s_plugin_ops->reset(NULL);
            s_plugin_ops = NULL;
            s_session_codec = SESSION_UNKNOWN;
            s_hls_codec_hint = SESSION_UNKNOWN;   /* HLS-назначение старой сессии */
            memset(&s_plugin_format, 0, sizeof(s_plugin_format));
            /* Быстрое переподключение (Auto-Heal) не сбрасывает общий
             * стартовый кап. */
            omnia_start_wd_restart_after_success(&s_start_wd);
            omnia_bitrate_reset(&bitrate);
            published_kbps = 0U;
            portENTER_CRITICAL(&s_state_mux);
            s_decoded_frame_seq = 0U;
            portEXIT_CRITICAL(&s_state_mux);
            s_decoded_any = false;
            plugin_zero_progress = 0U;
            plugin_drain_pending = false;
            s_flac_wide_window = false;
            last_yield_us = esp_timer_get_time();
            mp3dec_init(&s_mp3);
            /* Queue submission disabled PCM writes. We are now the sole decoder
             * and have left any old write loop, so this epoch is safe to flush. */
            omnia_audio_pcm_stream_reset(false);
            acknowledge_decoder_reset(generation);
            continue;
        }
        if (!radio_active()) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (s_paused) {
            /* Пользовательская пауза: не расходуем сжатый буфер и не двигаем
             * стартовый watchdog/I2S пока эфир на паузе. */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }

        /* Этап 2.1-хотфикс (защита task_wdt без потери производительности):
         * сплошная работа не должна держать ядро занятой дольше 250 мс —
         * IDLE сбрасывает watchdog за 5 с, то есть здесь 20-кратный запас.
         * Вызов есть на вершине цикла и ВНУТРИ тяжёлых веток (см.
         * decoder_yield_if_due) — включая поиск кадра/mp3d_find_frame. */
        decoder_yield_if_due(&last_yield_us);

        bool eof = false;
        const bool use_large_window = session_is_ogg(s_session_codec);
        uint8_t *const decode_window = use_large_window ? s_plugin_window : s_decode_window;
        /* FLAC: пикаем 16 КиБ (анти-burst по шине PSRAM); 64 КиБ — только
         * когда плагин вернул NEED_INPUT (кадр не влез в базовое окно). */
        const size_t window_cap = (s_session_codec == SESSION_FLAC)
            ? (s_flac_wide_window ? sizeof(s_plugin_window)
                                  : (size_t)RADIO_FLAC_WINDOW_BASE_BYTES)
            : (use_large_window ? sizeof(s_plugin_window) : sizeof(s_decode_window));
        const size_t available = compressed_ring_peek(
            decode_window, window_cap, generation, &eof);
        const bool ring_changed = (available != ring_prev);
        ring_prev = available;
        if (current_stream_generation() != generation) continue;
        omnia_bitrate_set_icy(&bitrate, s_icy_bitrate_kbps);
        /* Stage-2 §5.4: общий стартовый потолок (12–20 с по активной цели)
         * от первого байта (не зависит от количества переподключений: кап
         * переживает быстрые reconnect'и). Пропуск ID3-тега окно паузирует
         * (shift ниже). */
        const int64_t now_wd = esp_timer_get_time();
        /* Этап 2.1: «устойчивый PLAYING» = PCM-поток открыт и adaptive
         * prebuffer-гейт уже пропустил кольцо в I2S (не буферизация). Только
         * теперь: 1) стартовый кап/окно 6 с сняты (старт завершён);
         * 2) включается штатный 5-попыточный Auto-Heal на обрывы эфира.
         * До этого момента стартом управляет ЕДИНСТВЕННЫЙ стартовый watchdog
         * (никаких параллельных 6-секундных циклов Auto-Heal). */
        if (!s_start_wd.start_completed && pcm_stream_ready && !s_paused &&
            stream_active(generation) && !omnia_audio_pcm_is_buffering()) {
            omnia_start_wd_started(&s_start_wd);
            ESP_LOGI(TAG, "Эфир вышел на устойчивый PLAYING — стартовый watchdog снят "
                     "(цель=%u мс, INTERNAL=%u КБ, DMA=%u КБ, PSRAM=%u КБ)",
                     (unsigned)omnia_audio_get_prebuffer_ms(),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024U),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024U),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024U));
        }
        /* Стартовый кап (12–20 с по активной цели) стартует от Radio locked
         * (первые аудио-байты в кольце, после ID3-пропуска — тег не ест
         * потолок), а НЕ от начала DNS/TLS: сетевая фаза живёт отдельным
         * бюджетом OMNIA_START_NET_BUDGET_US. */
        if (available > 0U && id3_skip_remaining == 0U)
            omnia_start_wd_arm(&s_start_wd, now_wd);
        if (id3_skip_remaining == 0U) {
            /* Активная цель набора подушки задаёт потолок (auto-режим может
             * поднять её до 4000 мс уже в ходе старта → кап 12 → 20 с). */
            omnia_start_wd_set_target(&s_start_wd, omnia_audio_get_prebuffer_ms());
            omnia_start_wd_progress(&s_start_wd, omnia_audio_pcm_filled_frames(),
                                    compressed_ring_used(), now_wd);
            if (!s_paused && !(s_finite_track && eof)) switch (omnia_start_wd_tick(&s_start_wd, now_wd)) {
            case OMNIA_WD_EXPIRED:
                if (s_session_codec == SESSION_UNKNOWN) {
                    fail_stream(generation,
                        "Неподдерживаемый кодек: радиопоток не распознан (MP3/AAC/FLAC/Opus/Vorbis)");
                } else {
                    char fail_msg[160];
                    const unsigned timeout_s = (unsigned)(
                        omnia_start_timeout_us(s_start_wd.target_ms) / 1000000LL);
                    snprintf(fail_msg, sizeof(fail_msg),
                             "Старт эфира не удался: звук не пошёл за %u с (кодек %s не вышел на порог)",
                             timeout_s, session_codec_name(s_session_codec));
                    fail_stream(generation, fail_msg);
                }
                continue;
            case OMNIA_WD_STALL:
                if (omnia_start_wd_take_fast_reconnect(&s_start_wd)) {
                    /* Ровно одно быстрое переподключение на старт: потолок
                     * НЕ сбрасывается (reconnect не двигает session_start_us),
                     * окно прогресса начинается заново — дальше либо звук,
                     * либо EXPIRED/повторный STALL -> ERROR. */
                    s_watchdog_reconnect = true;
                    omnia_start_wd_reconnect(&s_start_wd);
                    ESP_LOGW(TAG, "Старт завис (окно 6 с) — быстрое переподключение (1 из 1)");
                } else {
                    fail_stream(generation,
                        "Старт завис: звук не идёт, быстрое переподключение исчерпано");
                }
                continue;
            case OMNIA_WD_OK:
            default:
                break;
            }
        }

        /* Аудит §7.1 (P1): «MP3 locked», но порог старта PCM не набирается —
         * 6 с без прогресса → диагностика этапов и понятный ERROR вместо
         * вечного BUFFERING (залипание). Пауза и идущий ID3-пропуск — не
         * зависание: дедлайн заново взводится после них.
         * Этап 2.1: на этапе ЗАПУСКА этот watchdog выключен (гейт
         * start_completed) — стартом владеет единый стартовый
         * watchdog (кап 12–20 с по цели), а Auto-Heal сюда приходит только
         * из уже играющего эфира. */
        const bool buffering_stuck = s_start_wd.start_completed &&
            pcm_stream_ready && !s_paused && !(s_finite_track && eof) &&
            id3_skip_remaining == 0U && omnia_audio_pcm_is_buffering();
        if (buffering_stuck) {
            const int64_t now = esp_timer_get_time();
            /* §5.3: окно 6 с продлевается только пока PCM-фреймы или сжатый
             * буфер РАСТУТ — статичное «наличие байтов» прогрессом не считаем
             * (зависший AU-сервер не живёт вечно). */
            const size_t pcm_now = omnia_audio_pcm_filled_frames();
            const size_t ring_now = compressed_ring_used();
            const bool grew = (pcm_now != pcm_frames_prev) ||
                              (ring_now != compressed_prev_used);
            pcm_frames_prev = pcm_now;
            compressed_prev_used = ring_now;
            if (buffer_fill_deadline_us == 0 || grew) {
                buffer_fill_deadline_us = now + RADIO_BUFFERING_WATCHDOG_US;
            } else if (now >= buffer_fill_deadline_us) {
                /* One diagnostic episode per reconnect: the network task owns
                 * the flag and clears it only in autoheal_wait(). While it is
                 * set, do not log again or request another reconnect. */
                if (!s_watchdog_reconnect) {
                    ESP_LOGW(TAG, "BUFFERING watchdog (6 с): PCM-порог не набран — "
                             "compressed=%u Б, pcm=%u фр., http=%d, mp3_frame=%d, "
                             "поколение=%u",
                             (unsigned)compressed_ring_used(),
                             (unsigned)omnia_audio_pcm_filled_frames(),
                             s_worker.http_status, mp3_frame_seen ? 1 : 0,
                             (unsigned)generation);
                    if (mp3_frame_seen || s_plugin_ops != NULL) {
                        /* Аудит §7.1/P1: эфир УЖЕ шёл (mp3_frame=1 или сессия
                         * FLAC/AAC) — виноват сетевой сбой/недобор кольца, а не
                         * кодек. Уводим сессию в Auto-Heal (переподключение),
                         * ERROR — только если стартовать с нуля не удалось или
                         * ретраи исчерпаны. */
                        ESP_LOGW(TAG, "BUFFERING watchdog → Auto-Heal: "
                                 "переподключение вместо ERROR");
                        s_watchdog_reconnect = true;
                        /* Свежее окно 6 с: иначе, пока идёт переподключение,
                         * застрявший дедлайн сработает повторно мгновенно и
                         * сожжёт бюджет ретраев Auto-Heal зря. */
                        buffer_fill_deadline_us = now + RADIO_BUFFERING_WATCHDOG_US;
                    } else {
                        fail_stream(generation, "Буферизация зависла: PCM-порог не набран за 6 с — поток остановлен");
                    }
                } else {
                    /* Не крутим expired deadline, пока network task не
                     * заберёт уже запрошенный reconnect. */
                    buffer_fill_deadline_us = now + RADIO_BUFFERING_WATCHDOG_US;
                }
                continue;
            }
        } else {
            buffer_fill_deadline_us = 0;  /* прогресс/пауза/пропуск — снимаем */
            pcm_frames_prev = omnia_audio_pcm_filled_frames();
            compressed_prev_used = compressed_ring_used();
        }

        if (available == 0U) {
            /* Дорабатываем хвост ogg_stash_ (в т.ч. финальный пакет перед EOS)
             * даже когда сжатое кольцо временно опустело. */
            if (session_is_ogg(s_session_codec) && s_plugin_ops && plugin_drain_pending) {
                size_t consumed = 0U;
                size_t produced = 0U;
                const omnia_decoder_result_t res = s_plugin_ops->decode_chunk(
                    NULL, decode_window, 0U, &consumed, s_plugin_out,
                    RADIO_PLUGIN_MAX_FRAMES, &produced, &s_plugin_format);
                if (current_stream_generation() != generation) continue;
                if (res == OMNIA_DECODER_FORMAT_CHANGED) {
                    portENTER_CRITICAL(&s_state_mux);
                    s_state.sample_rate_hz = s_plugin_format.sample_rate_hz;
                    s_state.bits_per_sample = (uint8_t)s_plugin_format.valid_bits;
                    copy_text(s_state.codec, sizeof(s_state.codec), s_plugin_ops->name);
                    portEXIT_CRITICAL(&s_state_mux);
                    web_snapshot_sync_from_state(false);
                    continue;
                }
                if (produced > 0U) {
                    if (s_plugin_format.channels == 1U)
                        expand_mono_s32_inplace(s_plugin_out, produced);
                    omnia_bitrate_add_stream(&bitrate, 0U, produced,
                                             s_plugin_format.sample_rate_hz);
                    write_pcm_s32(s_plugin_out, produced,
                                  s_plugin_format.sample_rate_hz, generation,
                                  &pcm_stream_ready);
                    continue;
                }
                plugin_drain_pending = false;
            }
            /* Reset decoder reservoir state at a clean stream boundary, even
             * when EOF followed an exact frame boundary with no tail bytes. */
            if (eof) {
                if (s_finite_track && !s_decoder_eof_reached &&
                    s_decoded_any) {
                    /* Естественный конец конечного трека: разрешаем I2S доиграть
                     * хвост PCM-кольца без underrun и будим сетевую задачу. */
                    omnia_audio_pcm_mark_eof();
                    s_decoder_eof_reached = true;
                    ESP_LOGI(TAG, "PCM EOF: декодер дошёл до конца конечного трека (хвост доигрывается)");
                    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
                    continue;
                }
                mp3dec_init(&s_mp3);
                if (session_is_ogg(s_session_codec) && s_plugin_ops) {
                    /* Фоновый реконнект ТОЙ ЖЕ станции (тот же generation,
                     * EOF сокета): FLAC — мягкий сброс с сохранением STREAMINFO,
                     * чтобы после переподключения ловить первый sync-кадр
                     * 0xFFF8..0xFFFF, а не ждать нового BOS/STREAMINFO (по
                     * стенду [DIAG] — потеря до 6.5 с, DEC FLAC n=0). Смена
                     * станции — другой generation, полный reset в начале
                     * задачи декодера. Прочие Ogg-кодеки — без изменений. */
                    if (s_session_codec == SESSION_FLAC) omnia_flac_reset_session();
                    else s_plugin_ops->reset(NULL);
                    plugin_drain_pending = false;
                }
                id3_skip_remaining = 0U;  /* тег оборван на EOF — не тащим дальше */
            }
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
            continue;
        }

        /* Хотфикс стабилизации: накапливаем ≥ RADIO_CODEC_DETECT_MIN_BYTES
         * байтов ДО любого решения о кодеке и до того, как minimp3-путь ниже
         * (no-sync-сброс) съест сигнатуру. Если кодек уже назначен HLS init
         * или прогрессивным MP4/M4A демуксером (s_hls_codec_hint), стартуем
         * немедленно без ожидания 128 Б. */
        if (s_session_codec == SESSION_UNKNOWN &&
            s_hls_codec_hint == SESSION_UNKNOWN &&
            available < RADIO_CODEC_DETECT_MIN_BYTES && !eof) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }

        /* Stage-2 §5.1a: байтовая детекция кодека на первом окне сессии;
         * MP3 уходит в прежний minimp3-путь ниже (без изменений).
         * Пока идёт точный пропуск ID3 (id3_skip_remaining > 0) детекция
         * СТОИТ: середина тега не должна определить кодек по мусорным
         * байтам (APIC-картинка), а после тега MIME audio/aac/aacp даст
         * SESSION_AAC — AAC-плагин дождётся первого валидного ADTS. */
        if (s_session_codec == SESSION_UNKNOWN && available > 0U &&
            id3_skip_remaining == 0U) {
            /* HLS: кодек назначен по init-сегменту (stsd: mp4a/fLaC/Opus) —
             * байтовая детекция не участвует, фрагменты fMP4 без сигнатур. */
            const session_codec_t hinted = s_hls_codec_hint;
            s_session_codec = (hinted != SESSION_UNKNOWN)
                ? hinted
                : detect_session_codec(s_parser.content_type,
                                       decode_window, available);
            s_flac_wide_window = false;  /* свежая сессия — окно пика заново */
            if (session_is_plugin(s_session_codec)) {
                if (s_session_codec == SESSION_FLAC) s_plugin_ops = omnia_flac_ops();
                else if (s_session_codec == SESSION_AAC) s_plugin_ops = omnia_aac_ops();
                else if (s_session_codec == SESSION_OPUS) s_plugin_ops = omnia_opus_ops();
                else s_plugin_ops = omnia_vorbis_ops();
                s_plugin_ops->reset(NULL);
                memset(&s_plugin_format, 0, sizeof(s_plugin_format));
                omnia_bitrate_set_mode(&bitrate,
                    (s_session_codec == SESSION_FLAC) ? OMNIA_BR_MODE_FLAC
                                                      : OMNIA_BR_MODE_AAC);
                ESP_LOGI(TAG, "Кодек сессии: %s (Content-Type '%s')",
                         s_plugin_ops->name,
                         s_parser.content_type[0] ? s_parser.content_type : "?");
                omnia_diag_event("смена кодека: %s", s_plugin_ops->name);
            } else if (s_session_codec == SESSION_MP3) {
                omnia_bitrate_set_mode(&bitrate, OMNIA_BR_MODE_MP3);
                ESP_LOGI(TAG, "Кодек сессии: MP3 (minimp3)");
                omnia_diag_event("смена кодека: MP3 (minimp3)");
            } else if (!eof && available >= 4U && available < RADIO_OGG_DETECT_MAX_BYTES &&
                       decode_window[0] == 'O' && decode_window[1] == 'g' &&
                       decode_window[2] == 'g' && decode_window[3] == 'S') {
                /* Длинная BOS-страница OggS (до 282 Б заголовка): ждём до 512 Б,
                 * чтобы minimp3 no-sync не откусил 'OggS' до прихода OpusHead/fLaC/vorbis. */
                (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
                continue;
            }
        }

        if (session_is_plugin(s_session_codec)) {
            size_t consumed = 0;
            size_t produced = 0;
            const int64_t dec_t0 = esp_timer_get_time();
            const omnia_decoder_result_t res = s_plugin_ops->decode_chunk(
                NULL, decode_window, available, &consumed, s_plugin_out,
                RADIO_PLUGIN_MAX_FRAMES, &produced, &s_plugin_format);
            if (current_stream_generation() != generation) continue;
            decoder_yield_if_due(&last_yield_us);
            if (s_session_codec == SESSION_FLAC) {
                /* NEED_INPUT: кадр не влез в базовые 16 КиБ — расширяем
                 * окно пика до 64 КиБ; после декодированного кадра
                 * (NEED_OUTPUT/FORMAT_CHANGED) сужаем обратно до 16 КиБ. */
                if (res == OMNIA_DECODER_NEED_INPUT) {
                    s_flac_wide_window = true;
                } else if (res == OMNIA_DECODER_NEED_OUTPUT ||
                           res == OMNIA_DECODER_FORMAT_CHANGED) {
                    s_flac_wide_window = false;
                }
            }
            if (produced > 0U) {
                omnia_diag_dec_frame(session_codec_name(s_session_codec),
                                     (uint32_t)(esp_timer_get_time() - dec_t0));
            }
            if (consumed > 0U && !compressed_ring_consume(consumed, generation))
                continue;
            plugin_drain_pending = (produced > 0U || res == OMNIA_DECODER_FORMAT_CHANGED ||
                                    (s_session_codec == SESSION_OPUS && consumed > 0U));
            if (res == OMNIA_DECODER_FORMAT_CHANGED) {
                ESP_LOGI(TAG, "Формат %s: %lu Гц, %u бит, %u ch",
                         s_plugin_ops->name,
                         (unsigned long)s_plugin_format.sample_rate_hz,
                         (unsigned)s_plugin_format.valid_bits,
                         (unsigned)s_plugin_format.channels);
                omnia_diag_event("смена формата: %s %lu Гц, %u бит, %u ch",
                                 s_plugin_ops->name,
                                 (unsigned long)s_plugin_format.sample_rate_hz,
                                 (unsigned)s_plugin_format.valid_bits,
                                 (unsigned)s_plugin_format.channels);
                portENTER_CRITICAL(&s_state_mux);
                /* §5.6: полная нативная частота декодера — в статус/UI. */
                s_state.sample_rate_hz = s_plugin_format.sample_rate_hz;
                /* Этап 2.1: реальная входная битность из заголовка формата
                 * (STREAMINFO FLAC / профиль AAC / Opus / Vorbis). */
                s_state.bits_per_sample = (uint8_t)s_plugin_format.valid_bits;
                copy_text(s_state.codec, sizeof(s_state.codec), s_plugin_ops->name);
                portEXIT_CRITICAL(&s_state_mux);
                web_snapshot_sync_from_state(false);
            }
            /* Стабильный KBPS: AAC/Opus/Vorbis берут точный icy-br (без шума),
             * FLAC и потоки без icy-br — скользящее 5-с окно по длительности PCM
             * с округлением до 5–10 kbps. Метаданные заголовков Ogg/FLAC в
             * битрейт не считаем. */
            const bool count_bytes = (s_plugin_format.sample_rate_hz > 0U) &&
                !(session_is_ogg(s_session_codec) && res == OMNIA_DECODER_FORMAT_CHANGED);
            omnia_bitrate_add_stream(&bitrate, count_bytes ? consumed : 0U,
                                     produced, s_plugin_format.sample_rate_hz);
            const uint16_t est_kbps = omnia_bitrate_kbps(&bitrate);
            if (est_kbps > 0U && est_kbps != published_kbps) {
                published_kbps = est_kbps;
                portENTER_CRITICAL(&s_state_mux);
                s_state.bitrate_kbps = est_kbps;
                portEXIT_CRITICAL(&s_state_mux);
                web_snapshot_sync_from_state(false);
            }
            if (produced > 0U) {
                s_decoded_any = true;
                if (s_plugin_format.channels == 1U)
                    expand_mono_s32_inplace(s_plugin_out, produced);
                write_pcm_s32(s_plugin_out, produced,
                              s_plugin_format.sample_rate_hz, generation,
                              &pcm_stream_ready);
                if (!stream_active(generation)) continue;
            }
            switch (res) {
            case OMNIA_DECODER_ERROR: {
                char err_msg[96];
                snprintf(err_msg, sizeof(err_msg),
                         "%s-поток повреждён или не декодируется",
                         session_codec_name(s_session_codec));
                fail_stream(generation, err_msg);
                continue;
            }
            case OMNIA_DECODER_EOF:
                if (s_finite_track && eof && s_decoded_any && !s_decoder_eof_reached) {
                    if (session_is_ogg(s_session_codec) && s_plugin_ops) {
                        s_plugin_ops->reset(NULL);
                        plugin_drain_pending = false;
                    }
                    if (available == 0U) {
                        omnia_audio_pcm_mark_eof();
                        s_decoder_eof_reached = true;
                        ESP_LOGI(TAG, "PCM EOF: декодер завершил конечный трек (хвост доигрывается)");
                    }
                    continue;
                }
                if (session_is_ogg(s_session_codec)) {
                    /* Межкодековый переход на границе OggS BOS (напр. Opus -> Vorbis
                     * в одном HTTP-потоке): передетекция следующего сегмента без
                     * разрыва соединения и сброса PCM-подушки. */
                    s_plugin_ops->reset(NULL);
                    s_plugin_ops = NULL;
                    s_session_codec = SESSION_UNKNOWN;
                    memset(&s_plugin_format, 0, sizeof(s_plugin_format));
                    plugin_drain_pending = false;
                }
                continue;  /* конец потока: ждём закрытия/Auto-Heal */
            default:
                break;
            }
            if (consumed == 0U && produced == 0U &&
                res != OMNIA_DECODER_FORMAT_CHANGED) {
                if (eof && s_finite_track && s_decoded_any && available > 0U) {
                    /* Хвостовые байты метаданных/выравнивания в конце конечного файла —
                     * добираем, чтобы на следующей итерации зафиксировать EOF. */
                    (void)compressed_ring_consume(available, generation);
                    continue;
                }
                /* Не сжигаем окно, если плагин выдал PCM (из ogg_stash_/pending)
                 * или сменил формат. Для decode_ogg (20-мс бюджет) также ждём
                 * RADIO_PLUGIN_STALL_CYCLES пустых циклов на полном окне, прежде
                 * чем сбросить половину мусора. */
                if (available >= window_cap) {
                    ++plugin_zero_progress;
                    if (plugin_zero_progress >= RADIO_PLUGIN_STALL_CYCLES) {
                        plugin_zero_progress = 0U;
                        (void)compressed_ring_consume(window_cap / 2U, generation);
                    } else {
                        /* Полное окно без прогресса (кадр больше окна или
                         * мусор): НЕ спим — только уступаем ядро. */
                        taskYIELD();
                    }
                } else {
                    plugin_zero_progress = 0U;
                    if (available == 0U || !ring_changed) {
                        /* Пустое кольцо или данных не прибыло: короткая
                         * пауза 1 мс (запись в кольцо шлёт уведомление). */
                        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1));
                    } else {
                        /* Кольцо пополняется — спать нельзя, только уступить. */
                        taskYIELD();
                    }
                }
            } else {
                plugin_zero_progress = 0U;
            }
            continue;
        }

        /* Аудит §7.1 (P1): ID3v2 любого размера — в начале потока и между
         * кадрами — пропускается точно по размеру тега. Иначе большой
         * APIC-файл съедает лимит «MP3 lock» либо крутится в no-sync discard,
         * и сессия умирает в BUFFERING/ERROR на валидном MP3-потоке. */
        if (id3_skip_remaining == 0U && available >= RADIO_ID3V2_HEADER_BYTES) {
            const uint32_t tag_size = omnia_mp3_id3v2_size(s_decode_window, available);
            if (tag_size > 0U) {
                id3_pause_from_us = now_wd;   /* пропуск тега паузирует кап */
                id3_skip_remaining = tag_size;
                ESP_LOGI(TAG, "ID3v2: тег %u Б — пропускаем перед MP3 sync",
                         (unsigned)tag_size);
            }
        }
        if (id3_skip_remaining > 0U) {
            const size_t take = (available < (size_t)id3_skip_remaining)
                ? available : (size_t)id3_skip_remaining;
            if (!compressed_ring_consume(take, generation)) continue;
            id3_skip_remaining -= (uint32_t)take;
            if (id3_skip_remaining == 0U) {
                ESP_LOGI(TAG, "ID3v2: тег пропущен, ищем MP3 sync");
                if (id3_pause_from_us > 0) {
                    /* Стартовый потолок сдвигается на длительность тега
                     * (раньше это делал сброс first_audio_us) + свежие 6 с
                     * прогресса. */
                    s_start_wd.session_start_us += now_wd - id3_pause_from_us;
                    if (s_start_wd.stall_deadline_us > 0)
                        s_start_wd.stall_deadline_us =
                            now_wd + OMNIA_STALL_WINDOW_US;
                    id3_pause_from_us = 0;
                }
            }
            continue;
        }

        if (!eof && available < RADIO_MP3_DECODE_MIN_BYTES) {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
            continue;
        }
        mp3dec_frame_info_t info = {0};
        const int64_t dec_t0 = esp_timer_get_time();
        const int samples = mp3dec_decode_frame(&s_mp3, s_decode_window,
                                                 (int)available, s_decoded, &info);
        if (current_stream_generation() != generation) continue;
        if (samples > 0) {
            /* Телеметрия [DIAG]: время декодирования одного кадра MP3. */
            omnia_diag_dec_frame("MP3",
                                 (uint32_t)(esp_timer_get_time() - dec_t0));
        }
        /* После каждого разбора кадра (ветка поиска синхрослова в
         * mp3d_find_frame в том числе) — гарантированная уступка ядру,
         * даже если дальше цикл пойдёт по коротким веткам continue. */
        decoder_yield_if_due(&last_yield_us);

        if (info.frame_bytes > 0 && (info.hz > 0 || samples > 0)) {
            const size_t consumed = (size_t)info.frame_bytes;
            if (consumed > available) {
                fail_stream(generation, "Повреждённый MP3-фрейм");
                continue;
            }
            const bool frame_header_seen = info.hz > 0 && info.layer > 0;
            if ((frame_header_seen && info.layer != 3) ||
                (samples > 0 && !frame_header_seen)) {
                /* Толерантный разбор (эталон Youradio findNextSync): битый
                 * или «чужой слой» кадр — ПРОПУСКАЕМ и ищем следующий
                 * синхр, НЕ роняем эфир от единичного сбойного пакета.
                 * Целиком не-MP3 поток отловит лимит «MP3 lock» выше. */
                (void)compressed_ring_consume(consumed, generation);
                continue;
            }
            if (!compressed_ring_consume(consumed, generation)) continue;
            if (samples > 0) {
                mp3_frame_seen = true;
                s_decoded_any = true;
                if (bitrate.mode == OMNIA_BR_MODE_UNKNOWN) {
                    omnia_bitrate_set_mode(&bitrate, OMNIA_BR_MODE_MP3);
                }
                omnia_bitrate_add_mp3_frame(&bitrate, (uint16_t)info.bitrate_kbps,
                                            consumed, (size_t)samples, (uint32_t)info.hz);
                const uint16_t shown_kbps = omnia_bitrate_kbps(&bitrate);
                const uint32_t report_kbps = shown_kbps
                    ? (uint32_t)shown_kbps : (uint32_t)info.bitrate_kbps;
                published_kbps = (uint16_t)report_kbps;
                write_decoded_pcm(s_decoded, samples, info.channels,
                                  (uint32_t)info.hz, report_kbps,
                                  generation, &pcm_stream_ready);
            }
            continue;
        }

        if (eof) {
            /* Do not carry a truncated tail into a later HTTP response. */
            (void)compressed_ring_consume(omnia_mp3_no_sync_discard(available, true), generation);
            mp3dec_init(&s_mp3);
        } else if ((size_t)info.frame_bytes >= available) {
            /* Толерантный MP3 (эталон Youradio findNextSync): minimp3
             * просканировал окно (sync 0xFF 0xE0 + валидация заголовка кадра)
             * и не нашёл НИ ОДНОГО полного кандидата — байты целиком мусор
             * (битые кадры, обрывки Xing/VBRI/LAME/ID3v1, содержимое APIC
             * после тега, гарбуз на стыках TCP-чанков). Жжём сразу, сохраняя
             * хвост под частичный кадр на границе (роль findNextSync → len),
             * не дожидаясь заполнения окна: иначе битый префикс съедает
             * лимит «MP3 lock» и роняет валидный эфир (аудит §7.1). */
            if (available > RADIO_MP3_SYNC_RETAIN_BYTES) {
                /* Ветка дискретизации мусора: yield обязателен и здесь —
                 * сплошной no-sync discard не должен держать ядро. */
                decoder_yield_if_due(&last_yield_us);
                (void)compressed_ring_consume(
                    omnia_mp3_no_sync_discard(available, false), generation);
                continue;
            }
            /* Хвост не больше retain — ждём свежих байтов. */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        } else if (info.frame_bytes > 0) {
            /* minimp3 нашёл валидный синхр со смещением, но кадр ещё
             * неполный (стык чанков/конец окна): выравниваемся немедленно —
             * как findNextSync в Youradio — и ждём продолжения кадра. */
            (void)compressed_ring_consume((size_t)info.frame_bytes, generation);
        } else {
            /* Валидный кадр в голове окна, данных мало: ждём продолжения
             * (неизвестные кодеки уходят в лимит «MP3 lock»). */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        }
    }
}

static bool audio_bytes(const uint8_t *data, size_t len)
{
    if (!s_parser.audio_mode || len == 0U) return true;
    if (!data) {
        (void)record_stream_error(s_worker.generation,
                                  "radio input buffer is not initialized");
        return false;
    }
    if (!s_radio_locked) {
        /* Radio locked: первые аудио-байты в кольце — сетевая фаза
         * (DNS + редиректы + TLS) завершена, дальше идёт набор PCM. */
        s_radio_locked_us = esp_timer_get_time();
        s_radio_locked = true;
        const unsigned long net_ms = (unsigned long)
            ((s_radio_locked_us - s_net_phase_t0_us) / 1000);
        ESP_LOGI(TAG, "Radio locked: подключение заняло %lu мс", net_ms);
        omnia_diag_event("Radio locked: подключение %lu мс", net_ms);
    }
    if (!compressed_ring_write(data, len, s_worker.generation)) {
        if (stream_active(s_worker.generation) && !s_watchdog_reconnect)
            (void)record_stream_error(s_worker.generation,
                                      "radio compressed ring write failed");
        return false;
    }
    return true;
}

static bool audio_stream_bytes(const uint8_t *data, size_t len)
{
    if (!s_parser.audio_mode || len == 0U) return true;
    if (!data) {
        (void)record_stream_error(s_worker.generation, "radio HTTP data is null");
        return false;
    }
    if (s_parser.icy_interval == 0U) return audio_bytes(data, len);

    size_t offset = 0U;
    while (offset < len && stream_active(s_worker.generation)) {
        size_t consumed = 0U;
        size_t audio_len = 0U;
        if (!omnia_radio_icy_feed(&s_parser, data + offset, len - offset,
                                  &consumed, s_worker.audio_chunk,
                                  sizeof(s_worker.audio_chunk), &audio_len)) {
            (void)record_stream_error(s_worker.generation,
                                      "повреждённые ICY-метаданные");
            return false;
        }
        if (s_parser.title_updated) update_title(s_parser.title);
        if (audio_len > 0U && !audio_bytes(s_worker.audio_chunk, audio_len)) return false;
        if (consumed == 0U) {
            (void)record_stream_error(s_worker.generation,
                                      "ICY-парсер не продвинул поток");
            return false;
        }
        offset += consumed;
    }
    return offset == len || !stream_active(s_worker.generation);
}

static bool http_status_is_redirect(int status)
{
    return status == 301 || status == 302 || status == 303 ||
           status == 307 || status == 308;
}

static bool header_name_is(const char *header, const char *expected)
{
    if (!header || !expected) return false;
    size_t i = 0U;
    while (header[i] != '\0' && expected[i] != '\0' &&
           tolower((unsigned char)header[i]) == tolower((unsigned char)expected[i])) {
        ++i;
    }
    return header[i] == '\0' && expected[i] == '\0';
}

static void capture_redirect_location(const char *value)
{
    if (!value) {
        s_worker.redirect_location_invalid = true;
        return;
    }
    const size_t len = bounded_strlen(value, sizeof(s_worker.next_url));
    if (len == 0U || len >= sizeof(s_worker.next_url)) {
        s_worker.redirect_location_invalid = true;
        return;
    }
    if (s_worker.redirect_location_seen && strcmp(s_worker.next_url, value) != 0) {
        s_worker.redirect_location_invalid = true;
        return;
    }
    copy_text(s_worker.next_url, sizeof(s_worker.next_url), value);
    s_worker.redirect_location_seen = true;
}

static bool append_playlist_data(const uint8_t *data, size_t len)
{
    if (!omnia_radio_playlist_append(s_parser.playlist, sizeof(s_parser.playlist),
                                     &s_parser.playlist_len, data, len)) {
        (void)record_stream_error(s_worker.generation, "плейлист слишком велик");
        return false;
    }
    return true;
}

static void mp4_prog_stream_reset(void)
{
    omnia_mp4_prog_reset(&s_mp4_prog);
    memset(&s_mp4_stream, 0, sizeof(s_mp4_stream));
}

static const char *hls_codec_name(omnia_hls_mp4_codec_t codec);

static void mp4_prog_sync_codec_and_log(uint32_t generation)
{
    const omnia_hls_mp4_codec_t codec = omnia_mp4_prog_codec(&s_mp4_prog);
    switch (codec) {
    case OMNIA_HLS_MP4_AAC:
        s_hls_codec_hint = SESSION_AAC;
        break;
    case OMNIA_HLS_MP4_FLAC:
        s_hls_codec_hint = SESSION_FLAC;
        break;
    case OMNIA_HLS_MP4_OPUS:
        s_hls_codec_hint = SESSION_OPUS;
        break;
    default:
        break;
    }
    if (!s_mp4_stream.logged && codec != OMNIA_HLS_MP4_NONE) {
        s_mp4_stream.logged = true;
        if (codec == OMNIA_HLS_MP4_FLAC && omnia_mp4_prog_has_streaminfo(&s_mp4_prog)) {
            uint32_t hz = 0U;
            uint8_t bits = 0U, ch = 0U;
            if (omnia_mp4_prog_flac_format(&s_mp4_prog, &hz, &bits, &ch)) {
                portENTER_CRITICAL(&s_state_mux);
                s_state.sample_rate_hz = hz;
                s_state.bits_per_sample = bits;
                copy_text(s_state.codec, sizeof(s_state.codec), "FLAC");
                portEXIT_CRITICAL(&s_state_mux);
                web_snapshot_sync_from_state(false);
                ESP_LOGI("radio", "MP4/M4A: кодек FLAC (STREAMINFO %lu Гц, %u бит, %u ch)",
                         (unsigned long)hz, (unsigned)bits, (unsigned)ch);
            } else {
                ESP_LOGI("radio", "MP4/M4A: кодек FLAC (прогрессивный ISO BMFF)");
            }
        } else {
            ESP_LOGI("radio", "MP4/M4A: кодек %s (прогрессивный ISO BMFF)",
                     hls_codec_name(codec));
        }
        if (s_decoder_task) xTaskNotifyGive(s_decoder_task);
    }
    (void)generation;
}

static void mp4_prog_activate(uint32_t generation)
{
    if (s_mp4_stream.active) return;
    omnia_mp4_prog_begin(&s_mp4_prog);
    s_mp4_stream.active = true;
    s_mp4_stream.sniff_decided = true;
    s_mp4_stream.sniff_len = 0U;
    s_mp4_stream.logged = false;
    s_mp4_stream.generation = generation;
}

static bool mp4_prog_sink_write(void *user, const uint8_t *chunk, size_t len)
{
    (void)user;
    if (len == 0U) return true;
    if (!chunk || !stream_active(s_worker.generation)) return false;
    mp4_prog_sync_codec_and_log(s_worker.generation);
    if (!s_radio_locked) {
        s_radio_locked_us = esp_timer_get_time();
        s_radio_locked = true;
        const unsigned long net_ms = (unsigned long)
            ((s_radio_locked_us - s_net_phase_t0_us) / 1000);
        ESP_LOGI(TAG, "Radio locked (MP4/M4A): подключение заняло %lu мс", net_ms);
        omnia_diag_event("Radio locked (MP4/M4A): подключение %lu мс", net_ms);
    }
    if (!compressed_ring_write(chunk, len, s_worker.generation)) {
        if (stream_active(s_worker.generation) && !s_watchdog_reconnect) {
            (void)record_stream_error(s_worker.generation,
                                      "radio compressed ring write failed");
        }
        return false;
    }
    if (!s_worker.audio_started) {
        s_worker.audio_started = true;
        if (!s_paused && stream_active(s_worker.generation)) {
            set_state(OMNIA_RADIO_BUFFERING, "");
        }
    }
    return true;
}

static bool feed_audio_data(const uint8_t *data, size_t len)
{
    if (len == 0U) return true;
    if (!data) {
        (void)record_stream_error(s_worker.generation, "radio HTTP data is null");
        return false;
    }
    if (!s_worker.audio_started) {
        s_worker.audio_started = true;
        if (!s_paused) set_state(OMNIA_RADIO_BUFFERING, "");
    }

    /* Прогрессивные .m4a/.mp4: если MIME/URL указывают на ISO BMFF — сразу
     * в потоковый демуксер omnia_hls_seg.c; иначе sniff первых 8 байт ловит
     * даже application/octet-stream от NAS/DLNA. */
    if (!s_mp4_stream.active && !s_mp4_stream.sniff_decided) {
        if (s_mp4_stream.mime_hint ||
            url_path_has_suffix_ci(s_worker.url, ".m4a") ||
            url_path_has_suffix_ci(s_worker.url, ".mp4")) {
            mp4_prog_activate(s_worker.generation);
        } else {
            const size_t need = sizeof(s_mp4_stream.sniff) - s_mp4_stream.sniff_len;
            const size_t take = (len < need) ? len : need;
            memcpy(s_mp4_stream.sniff + s_mp4_stream.sniff_len, data, take);
            s_mp4_stream.sniff_len += take;
            if (s_mp4_stream.sniff_len < sizeof(s_mp4_stream.sniff)) {
                return true; /* ждём первые 8 байт для распознавания ISO BMFF */
            }
            if (omnia_radio_mp4_sniff_box(s_mp4_stream.sniff,
                                          s_mp4_stream.sniff_len)) {
                mp4_prog_activate(s_worker.generation);
                const bool fed = omnia_mp4_prog_feed(
                    &s_mp4_prog, s_mp4_stream.sniff, s_mp4_stream.sniff_len,
                    mp4_prog_sink_write, NULL);
                s_mp4_stream.sniff_len = 0U;
                if (!fed) return false;
                if (omnia_mp4_prog_unsupported(&s_mp4_prog)) {
                    (void)record_stream_error(s_worker.generation,
                        "Кодек MP4/M4A не поддерживается (нужны AAC/FLAC/Opus)");
                    return false;
                }
                mp4_prog_sync_codec_and_log(s_worker.generation);
                return (take < len)
                    ? feed_audio_data(data + take, len - take) : true;
            }
            s_mp4_stream.sniff_decided = true;
            const bool ok = audio_stream_bytes(s_mp4_stream.sniff,
                                               s_mp4_stream.sniff_len);
            s_mp4_stream.sniff_len = 0U;
            if (!ok) return false;
            return (take < len) ? audio_stream_bytes(data + take, len - take) : true;
        }
    }

    if (s_mp4_stream.active) {
        const bool fed = omnia_mp4_prog_feed(&s_mp4_prog, data, len,
                                             mp4_prog_sink_write, NULL);
        if (!fed) return false;
        mp4_prog_sync_codec_and_log(s_worker.generation);
        if (omnia_mp4_prog_unsupported(&s_mp4_prog)) {
            (void)record_stream_error(s_worker.generation,
                "Кодек MP4/M4A не поддерживается (нужны AAC/FLAC/Opus)");
            return false;
        }
        return true;
    }

    return audio_stream_bytes(data, len);
}

static bool process_response_body(const uint8_t *data, size_t len)
{
    if (s_parser.text_plain_pending) {
        size_t consumed = 0U;
        if (!omnia_radio_parser_probe_text_plain(&s_parser, data, len, &consumed)) {
            (void)record_stream_error(s_worker.generation,
                                      "не удалось определить text/plain поток");
            return false;
        }
        if (s_parser.text_plain_pending) return true; /* retain the split prefix */

        const size_t probe_len = s_parser.body_probe_len;
        bool ok;
        if (s_parser.playlist_mode) {
            ok = append_playlist_data(s_parser.body_probe, probe_len);
            if (ok && consumed < len) ok = append_playlist_data(data + consumed, len - consumed);
        } else {
            ok = feed_audio_data(s_parser.body_probe, probe_len);
            if (ok && consumed < len) ok = feed_audio_data(data + consumed, len - consumed);
        }
        s_parser.body_probe_len = 0U;
        return ok;
    }

    if (s_parser.playlist_mode || !s_parser.audio_mode) {
        return append_playlist_data(data, len);
    }
    return feed_audio_data(data, len);
}

static bool finish_text_plain_probe(void)
{
    if (!s_parser.text_plain_pending) return true;
    omnia_radio_parser_finish_body(&s_parser);
    if (!s_parser.audio_mode || s_parser.body_probe_len == 0U) return true;
    const bool ok = feed_audio_data(s_parser.body_probe, s_parser.body_probe_len);
    s_parser.body_probe_len = 0U;
    return ok;
}

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    if (!evt) {
        ESP_LOGE(TAG, "HTTP client delivered a null event");
        return ESP_ERR_INVALID_ARG;
    }
    /* A replaced/stopped station must not let late response headers mutate the
     * new station's parser or status. ON_FINISH only marks EOF for its epoch. */
    if (evt->event_id != HTTP_EVENT_ON_FINISH &&
        !stream_active(s_worker.generation)) {
        return ESP_FAIL;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA &&
        (evt->data_len < 0 || (evt->data_len > 0 && !evt->data))) {
        ESP_LOGE(TAG, "HTTP client delivered invalid data event (len=%d)", evt->data_len);
        return ESP_ERR_INVALID_ARG;
    }

    if (evt->client) {
        const int status = esp_http_client_get_status_code(evt->client);
        if (status > 0) s_worker.http_status = status;
        if (http_status_is_redirect(status)) s_worker.redirect_response = true;
    }

    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (evt->header_key && evt->header_value) {
            if (header_name_is(evt->header_key, "Location")) {
                /* Capture Location even if the status accessor is not populated
                 * until perform() returns; the final status decides whether it
                 * is followed. */
                capture_redirect_location(evt->header_value);
            }
            if (s_worker.redirect_response) {
                break; /* A redirect response must not pollute the stream parser. */
            }
            if (!omnia_radio_parser_header(&s_parser, evt->header_key, evt->header_value)) {
                ESP_LOGW(TAG, "invalid HTTP radio header: %s", evt->header_key);
                (void)record_stream_error(s_worker.generation,
                                          "некорректный HTTP/ICY-заголовок");
                return ESP_ERR_INVALID_ARG;
            }
            if (header_name_is(evt->header_key, "Content-Type")) {
                update_content_type(s_parser.content_type);
                if (!s_worker.content_type_logged) {
                    s_worker.content_type_logged = true;
                    ESP_LOGI(TAG, "HTTP Content-Type: %s",
                             s_parser.content_type[0] ? s_parser.content_type : "unspecified");
                }
                if (content_type_is_unsupported(s_parser.content_type, s_worker.url)) {
                    (void)record_stream_error(s_worker.generation,
                                              "Кодек станции не поддерживается (MP3/AAC/FLAC/Opus/Vorbis/MP4)");
                    return ESP_ERR_NOT_SUPPORTED;
                }
                if (content_type_is_mp4(s_parser.content_type, s_worker.url)) {
                    s_mp4_stream.mime_hint = true;
                }
            }
            /* Этап 2.1: заявленный станцией битрейт из заголовка icy-br —
             * подсказка для бейджа, пока поток не измерен скользящим окном
             * (сжатые кодеки) и не пришёл из MP3-кадра. */
            if (s_parser.bitrate_kbps > 0U) {
                s_icy_bitrate_kbps = s_parser.bitrate_kbps;
                portENTER_CRITICAL(&s_state_mux);
                if (s_state.bitrate_kbps == 0U)
                    s_state.bitrate_kbps = s_parser.bitrate_kbps;
                portEXIT_CRITICAL(&s_state_mux);
                web_snapshot_sync_from_state(false);
            }
            /* ICY-имя заполняет пустое/неавторитетное имя: человекочитаемое
             * имя из запроса Play (name/title) не перезаписываем — иначе в
             * «Сейчас играет» вылезает внутренний station_id («Radio <uuid>»). */
            if (s_parser.station[0] != '\0' && !s_station_name_authoritative) {
                portENTER_CRITICAL(&s_state_mux);
                copy_text(s_state.station, sizeof(s_state.station), s_parser.station);
                portEXIT_CRITICAL(&s_state_mux);
            }
        }
        break;
    case HTTP_EVENT_ON_DATA:
        if (!stream_active(s_worker.generation)) return ESP_FAIL;
        if (s_worker.redirect_response ||
            (s_worker.http_status != 0 &&
             (s_worker.http_status < 200 || s_worker.http_status >= 300))) {
            break; /* Never feed redirect/error pages to the MP3 decoder. */
        }
        if (!process_response_body((const uint8_t *)evt->data,
                                   (size_t)evt->data_len)) return ESP_FAIL;
        break;
    case HTTP_EVENT_ON_FINISH:
        if (!s_worker.redirect_response) {
            if (stream_active(s_worker.generation) && !finish_text_plain_probe()) {
                return ESP_FAIL;
            }
            compressed_ring_mark_eof(s_worker.generation);
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

static bool extract_playlist_url(const char *body, char *out, size_t cap)
{
    if (!body) return false;
    const size_t len = bounded_strlen(body, OMNIA_RADIO_PLAYLIST_CAP);
    if (len == OMNIA_RADIO_PLAYLIST_CAP) return false;
    return omnia_radio_playlist_extract_url((const uint8_t *)body, len, out, cap);
}

static void store_error(uint32_t generation, const char *message)
{
    (void)record_stream_error(generation, message);
}

/* HLS Live: Content-Type mpegurl, URL .m3u8 или тело с #EXT-X-. */
static bool hls_response_detected(void)
{
    const char *ct = s_parser.content_type;
    if (ct && ct[0] != '\0' &&
        (text_contains_ci(ct, "mpegurl") || has_suffix_ci(ct, "m3u8"))) {
        return true;
    }
    if (has_suffix_ci(s_worker.url, ".m3u8")) return true;
    return omnia_hls_is_manifest(s_parser.playlist, s_parser.playlist_len);
}

/* Диагностика buffering-watchdog: занято сжатых байт в PSRAM-кольце. */
static size_t compressed_ring_used(void)
{
    if (!s_compressed_lock) return 0U;
    if (xSemaphoreTake(s_compressed_lock, pdMS_TO_TICKS(50)) != pdTRUE) return 0U;
    const size_t used = omnia_byte_ring_size(&s_compressed_ring);
    xSemaphoreGive(s_compressed_lock);
    return used;
}

static bool compressed_ring_stats(uint32_t generation, size_t *free_bytes,
                                  uint64_t *written_total,
                                  uint64_t *consumed_total,
                                  size_t *used_bytes)
{
    if (!s_compressed_lock) return false;
    if (xSemaphoreTake(s_compressed_lock, pdMS_TO_TICKS(50)) != pdTRUE) return false;
    const bool same = (s_compressed_generation == generation);
    if (free_bytes) *free_bytes = same ? omnia_byte_ring_free(&s_compressed_ring) : 0U;
    if (written_total) *written_total = same ? s_compressed_written_bytes : 0U;
    if (consumed_total) *consumed_total = same ? s_compressed_consumed_bytes : 0U;
    if (used_bytes) *used_bytes = same ? omnia_byte_ring_size(&s_compressed_ring) : 0U;
    xSemaphoreGive(s_compressed_lock);
    return same;
}

/* Целевое заполнение сжатого кольца по формату: MP3/AAC и ещё не
 * распознанный поток — ceiling 1 МиБ с гистерезисом 992 КиБ (socket read
 * pauses at the ceiling and resumes only after the decoder frees 32 KiB);
 * FLAC/Opus/Vorbis — 0 = без лимита (полные 1.5 МиБ). Декодер и PCM-gated
 * startup не ждут полного кольца: чтение идёт в фоне с 16 КиБ пачками. */
static size_t compressed_ring_target_bytes(void)
{
    switch (s_session_codec) {
    case SESSION_MP3:
    case SESSION_AAC:
    case SESSION_UNKNOWN:
        return OMNIA_RADIO_PACE_MP3_TARGET_BYTES;
    default:
        return 0U;
    }
}

/* ---- Телеметрия [DIAG] (см. omnia_diag.c): NET-счётчики HTTP-задачи ----
 * s_diag_net_bytes накапливает прочитанные байты, diag_net_push() раз в
 * ~250 мс сбрасывает снапшот (занятость кольца, КБ/с, состояние сокета)
 * в общий модуль диагностики. Состояния: READ — вычитка сокета идёт,
 * WAIT — кольцо заполнено или сервер молчит, RECONN — Auto-Heal. */
static uint32_t s_diag_net_bytes;
static int64_t  s_diag_net_last_us;
static const char *s_diag_sock_state = "READ";

/* Сброс телеметрии [DIAG] при ошибке/остановке потока: скорость NET и
 * состояние сокета не должны переживать прошлую сессию. */
static void diag_net_reset(void);

static void diag_net_push(size_t ring_used)
{
    const int64_t now = esp_timer_get_time();
    if (s_diag_net_last_us == 0) {
        s_diag_net_last_us = now;
        return;
    }
    if (now - s_diag_net_last_us < 250000) return;
    const uint32_t rate = (uint32_t)((uint64_t)s_diag_net_bytes * 1000000ULL /
                                     (uint64_t)(now - s_diag_net_last_us));
    omnia_diag_net_update((uint32_t)ring_used,
                          (uint32_t)OMNIA_COMPRESSED_RING_BYTES,
                          rate, s_diag_sock_state);
    s_diag_net_bytes = 0U;
    s_diag_net_last_us = now;
}

static void diag_net_reset(void)
{
    s_diag_net_bytes = 0U;
    s_diag_net_last_us = 0U;
    s_diag_sock_state = "READ";
    omnia_diag_net_update(0U, (uint32_t)OMNIA_COMPRESSED_RING_BYTES,
                          0U, "READ");
    /* Ошибка подключения/остановка станции: сбрасываем и имя кодека —
     * [DIAG] не должен показывать устаревший DEC из прошлой сессии. */
    omnia_diag_dec_reset();
}

/* Аудит §3.6 (P1): здоровое воспроизведение = сессия активна, не на паузе и
 * PCM прошёл порог старта (prebuffer вышел из buffering). */
static bool playback_healthy(void)
{
    return radio_active() && !s_paused && !omnia_audio_pcm_is_buffering();
}

/* Хотфикс gapless (Этап 2.1): PCM-подушка готового звука, которой хватает на
 * тихое переподключение без слышимого обрыва. Порог 2 с — типичный
 * TLS-реконнект укладывается с большим запасом (полное кольцо 2.5 МиБ
 * несёт ~7 с). Пока подушка цела, обрыв играющего эфира НЕ сбрасывает
 * PCM-кольцо и не глушит I2S: сеть переподключается в фоне. */
#define RADIO_GAPLESS_PCM_SECONDS 2U

static bool gapless_pcm_ready(void)
{
    if (s_paused || s_fs_hz == 0U) return false;
    if (omnia_audio_pcm_is_buffering()) return false;   /* звук реально идёт */
    return omnia_audio_pcm_filled_frames() >=
           (size_t)s_fs_hz * RADIO_GAPLESS_PCM_SECONDS;
}

/* Причина — закрытие сокета сервером во время PLAYING (FIN/RST), а не старт
 * станции: стартовые правила (динамический кап, 1 быстрый реконнект)
 * не трогаем. */
static bool gapless_socket_reason(const char *reason)
{
    return reason && (strcmp(reason, "поток завершился") == 0 ||
                      strcmp(reason, "разрыв TCP") == 0);
}

/* Мгновенный (0 мс) фоновый реконнект при закрытии сокета сервером во время
 * PLAYING; защитный интервал 1 с предотвращает плотный цикл, если сервер
 * мгновенно рвёт соединение подряд (или отвалился интернет). */
static unsigned gapless_reconnect_delay(void)
{
    const int64_t now_us = esp_timer_get_time();
    unsigned delay_ms = RADIO_GAPLESS_RECONNECT_DELAY_MS;
    if (s_last_gapless_reconnect_us != 0 &&
        (now_us - s_last_gapless_reconnect_us) < RADIO_GAPLESS_SPIN_GUARD_US) {
        delay_ms = RADIO_AUTO_HEAL_DELAY_MS;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
    s_last_gapless_reconnect_us = esp_timer_get_time();
    return delay_ms;
}

/* Непрерывное здоровье длиной RADIO_AUTO_HEAL_HEALTHY_RESET_US (3 с)
 * гарантированно сбрасывает счётчик Auto-Heal в 0/5: лимит 5 попыток
 * действует только на подряд идущие ошибки, а плановые переподключения
 * Icecast за много часов работы никогда не останавливают эфир (24/7). */
static bool note_playback_health(int64_t *healthy_since_us, unsigned *retries)
{
    const int64_t now = esp_timer_get_time();
    if (!playback_healthy()) {
        *healthy_since_us = 0;
        return false;
    }
    if (*healthy_since_us == 0) {
        *healthy_since_us = now;
        return false;
    }
    if (now - *healthy_since_us >= RADIO_AUTO_HEAL_HEALTHY_RESET_US) {
        if (*retries != 0U) {
            ESP_LOGI(TAG, "Radio Auto-Heal: %ld с здорового воспроизведения — "
                     "счётчик переподключений сброшен (%u -> 0/%u)",
                     (long)((now - *healthy_since_us) / 1000000LL),
                     *retries, RADIO_AUTO_HEAL_MAX_RETRIES);
        }
        *retries = 0U;
        *healthy_since_us = now;
        return true;
    }
    return false;
}

/* Дополнительно к 3-секундному окну здоровья: как только декодер потребил
 * байты строго нового HTTP-соединения и выдал валидные декодированные
 * аудиофреймы (уже после первичного старта), сразу сбрасываем счётчик
 * Auto-Heal в 0/5 и redirect_hops — потоки с короткими сегментами (например,
 * SECTOR/GGRN 24-bit) могут переподключаться бесконечно без остановки на 5/5. */
static void check_new_connection_frames(uint32_t generation,
                                        omnia_radio_conn_confirm_t *confirm,
                                        unsigned *retries,
                                        unsigned *redirect_hops)
{
    if (!confirm || confirm->confirmed || !s_start_wd.start_completed) return;
    uint64_t consumed = 0U;
    if (!compressed_ring_stats(generation, NULL, NULL, &consumed, NULL)) return;
    const bool active = radio_active() && !s_paused;
    if (omnia_radio_conn_confirm_step(confirm, consumed,
                                      current_decoded_frame_seq(), active)) {
        if (*retries != 0U) {
            ESP_LOGI(TAG, "Radio Auto-Heal: получены валидные аудиофреймы нового "
                     "соединения — счётчик сброшен (%u -> 0/%u)",
                     *retries, RADIO_AUTO_HEAL_MAX_RETRIES);
        }
        *retries = 0U;
        *redirect_hops = 0U;
        s_worker.prev_redirect_url[0] = '\0';
    }
}

static bool autoheal_wait(uint32_t generation, unsigned *retries,
                          const char *reason)
{
    if (!retries || !stream_active(generation)) return false;
    /* Конечный трек (DLNA / локальный файл) не переподключается через Auto-Heal. */
    if (s_finite_track) return false;
    s_diag_sock_state = "RECONN";  /* телеметрия [DIAG]: идёт Auto-Heal */
    omnia_diag_event("Auto-Heal: %s (ретрай %u/%u)", reason,
                     *retries, RADIO_AUTO_HEAL_MAX_RETRIES);
    /* Флаг быстрого реконнекта стартового watchdog'а: если его выставил
     * декодер (STALL окна 6 с), бюджет «1 из 1» уже израсходован — здесь
     * только закрываем цикл переподключения, второй раз бюджет не берём. */
    const bool decoder_fast_reconnect = s_watchdog_reconnect;
    s_watchdog_reconnect = false;

    /* Этап 2.1: пока эфир не вышел в устойчивый PLAYING, 5-попыточный
     * Auto-Heal НЕ включается — стартом владеет только единый стартовый
     * watchdog (динамический общий кап + максимум 1 быстрый реконнект). Ошибки
     * сети на старте не копят 5 × ~7 с: либо один быстрый реконнект, либо
     * понятный STOP/ERROR. Пять ретраев — только для обрыва уже играющего
     * (PLAYING) эфира. */
    if (!s_start_wd.start_completed) {
        const bool allowed = decoder_fast_reconnect ||
            omnia_start_wd_take_fast_reconnect(&s_start_wd);
        if (!allowed) {
            char fail_msg[OMNIA_RADIO_STATION_CAP];
            snprintf(fail_msg, sizeof(fail_msg),
                     "Старт эфира не удался: %s — поток остановлен", reason);
            store_error(generation, fail_msg);
            return false;
        }
        if (!decoder_fast_reconnect) {
            /* Сетевая ошибка на старте: свежее окно 6 с, кап живёт. */
            omnia_start_wd_reconnect(&s_start_wd);
            ESP_LOGW(TAG, "Старт: ошибка сети — быстрое переподключение (1 из 1): %s",
                     reason);
        } else {
            ESP_LOGW(TAG, "Старт: выполняем быстрое переподключение по watchdog'у");
        }
        vTaskDelay(pdMS_TO_TICKS(RADIO_AUTO_HEAL_DELAY_MS));
        if (!stream_active(generation)) return false;
        compressed_ring_reopen(generation);
        return true;
    }

    if (*retries >= RADIO_AUTO_HEAL_MAX_RETRIES) {
        /* Хотфикс gapless: закрытие сокета играющего эфира при целой
         * PCM-подушке не должно уходить в ERROR — record_stream_error()
         * смыл бы кольцо (7 с звука) и остановил бы тракт. Фоновое
         * переподключение продолжается, пока хватает подушки; когда она
         * иссякнет (станция реально мертва) — штатный ERROR ниже. */
        if (gapless_socket_reason(reason) && gapless_pcm_ready()) {
            const unsigned delay_ms = gapless_reconnect_delay();
            ESP_LOGW(TAG,
                     "Gapless Auto-Heal: подушка PCM цела — фоновое "
                     "переподключение (%u мс, %s)", delay_ms, reason);
            if (!stream_active(generation)) return false;
            compressed_ring_reopen(generation);
            return true;
        }
        store_error(generation, "сетевая ошибка, автопереподключение исчерпано");
        return false;
    }
    ++*retries;
    if (s_worker.audio_started && gapless_socket_reason(reason) && !s_paused) {
        const unsigned delay_ms = gapless_reconnect_delay();
        ESP_LOGW(TAG, "Radio Auto-Heal %u/%u: %s, фоновый реконнект (%u мс)",
                 *retries, RADIO_AUTO_HEAL_MAX_RETRIES, reason, delay_ms);
        if (!stream_active(generation)) return false;
        compressed_ring_reopen(generation);
        return true;
    }
    ESP_LOGW(TAG, "Radio Auto-Heal %u/%u: %s, повтор через %u мс",
             *retries, RADIO_AUTO_HEAL_MAX_RETRIES, reason,
             RADIO_AUTO_HEAL_DELAY_MS);
    vTaskDelay(pdMS_TO_TICKS(RADIO_AUTO_HEAL_DELAY_MS));
    if (!stream_active(generation)) return false;
    compressed_ring_reopen(generation);
    return true;
}

/* ================= HLS Live (.m3u8) =================
 * Потоковый HLS-клиент: master-манифест (выбор лучшего потока), media
 * (TARGETDURATION/MEDIA-SEQUENCE/EXT-X-MAP), последовательная докачка
 * сегментов без повторов, извлечение аудио из ADTS/fMP4/raw FLAC.
 * ВСЕ буферы манифеста/состояния — в EXT_RAM_BSS_ATTR (нет роста
 * .dram0.bss; бюджет .ext_ram.bss 2.2 МБ). */
#define RADIO_HLS_MANIFEST_CAP   8192U
#define RADIO_HLS_RETRIES_MAX    3U
#define RADIO_HLS_POLL_MIN_MS    1000U
#define RADIO_HLS_REDIRECT_MAX   4U

EXT_RAM_BSS_ATTR static uint8_t s_hls_manifest[RADIO_HLS_MANIFEST_CAP];
static size_t s_hls_manifest_len;
EXT_RAM_BSS_ATTR static omnia_hls_media_t s_hls_media;
static uint32_t s_hls_next_seq;
static bool s_hls_seq_valid;
static bool s_hls_init_pending;
/* Локация редиректа: перехватчик HTTP-событий HLS-сессии.
 * Буферы1 КиБ — в Octal PSRAM: возврат ~2 КБ внутреннего SRAM
 * (INTERNAL ≥ 75 КБ / DMA ≥ 68 КБ на старте, контракт памяти). */
EXT_RAM_BSS_ATTR static char s_hls_location[OMNIA_RADIO_URL_CAP];
static bool s_hls_location_seen;

typedef bool (*hls_sink_t)(const uint8_t *data, size_t len, void *ctx);

static esp_err_t hls_http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key &&
        evt->header_value && header_name_is(evt->header_key, "Location")) {
        copy_text(s_hls_location, sizeof(s_hls_location), evt->header_value);
        s_hls_location_seen = true;
    }
    return ESP_OK;
}

/* ---- Keep-alive HLS: одно HTTP/TLS-соединение на несколько сегментов ----
 * Между последовательными GET одного хоста соединение переиспользуется
 * через esp_http_client_set_url (без полного cleanup + нового handshake);
 * закрытие — только при ошибке подключения, смене origin или выходе. */
static esp_http_client_handle_t s_hls_client;
EXT_RAM_BSS_ATTR static char s_hls_origin[OMNIA_RADIO_URL_CAP];

/* origin = "scheme://authority" (URL без пути) для сравнения хостов. */
static bool hls_url_origin(const char *url, char *out, size_t cap)
{
    const char *sch = strstr(url, "://");
    if (!sch || sch == url) return false;
    const char *auth = sch + 3;
    const char *end = strchr(auth, '/');
    if (!end) end = url + strlen(url);
    const size_t n = (size_t)(end - url);
    if (n == 0U || n >= cap) return false;
    memcpy(out, url, n);
    out[n] = '\0';
    return true;
}

static void hls_client_close(void)
{
    if (s_hls_client) {
        esp_http_client_cleanup(s_hls_client);
        s_hls_client = NULL;
    }
    s_hls_origin[0] = '\0';
}

/* Тот же origin → set_url (соединение живёт); иной/первый — свежий init. */
static esp_http_client_handle_t hls_client_acquire(const char *url)
{
    char origin[OMNIA_RADIO_URL_CAP];
    if (!hls_url_origin(url, origin, sizeof(origin))) return NULL;
    if (s_hls_client && strcmp(s_hls_origin, origin) == 0) {
        esp_http_client_set_url(s_hls_client, url);
        return s_hls_client;
    }
    hls_client_close();
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = hls_http_event,
        .timeout_ms = (int)RADIO_HTTP_SOCKET_RCVTIMEO_MS,
        .buffer_size = RADIO_HTTP_BUFFER_BYTES,
        .buffer_size_tx = 512,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "Lavf/60.16.100",
        .disable_auto_redirect = true,
        .keep_alive_enable = true,
        .keep_alive_idle = RADIO_HTTP_KEEPALIVE_IDLE_S,
        .keep_alive_interval = RADIO_HTTP_KEEPALIVE_INTVL_S,
        .keep_alive_count = RADIO_HTTP_KEEPALIVE_CNT,
    };
    s_hls_client = esp_http_client_init(&config);
    if (!s_hls_client) return NULL;
    copy_text(s_hls_origin, sizeof(s_hls_origin), origin);
    (void)esp_http_client_set_method(s_hls_client, HTTP_METHOD_GET);
    (void)esp_http_client_set_header(s_hls_client, "Accept", "*/*");
    (void)esp_http_client_set_header(s_hls_client, "Cache-Control", "no-cache");
    return s_hls_client;
}

/* GET с ограничением редиректов (≤4), чтение тела чанками → sink.
 * Отдаёт true, если тело прочитано до конца (FIN) без ошибок. */
static bool hls_http_get(const char *url, uint32_t generation,
                         hls_sink_t sink, void *sink_ctx)
{
    char target[OMNIA_RADIO_URL_CAP];
    copy_text(target, sizeof(target), url);
    for (unsigned hop = 0U; hop <= RADIO_HLS_REDIRECT_MAX; ++hop) {
        if (!stream_active(generation)) return false;
        s_hls_location[0] = '\0';
        s_hls_location_seen = false;
        esp_http_client_handle_t client = hls_client_acquire(target);
        if (!client) return false;
        bool done = false;
        if (esp_http_client_open(client, 0) == ESP_OK) {
            (void)esp_http_client_set_timeout_ms(client,
                                                 (int)RADIO_HTTP_READ_TIMEOUT_MS);
            (void)esp_http_client_fetch_headers(client);
            const int status = esp_http_client_get_status_code(client);
            if (status >= 200 && status < 300) {
                int64_t last_data = esp_timer_get_time();
                bool rebuf_stuck = false;
                omnia_radio_rebuf_wd_t rebuf_wd;
                omnia_radio_rebuf_wd_init(&rebuf_wd, last_data);
                for (;;) {
                    if (!stream_active(generation)) break;
                    if (s_paused) {
                        s_diag_sock_state = "WAIT";
                        last_data = esp_timer_get_time();
                        omnia_radio_rebuf_wd_note_bytes(&rebuf_wd, last_data);
                        vTaskDelay(pdMS_TO_TICKS(20));
                        continue;
                    }
                    const bool finite = s_finite_track || s_mp4_stream.active;
                    const size_t pcm_frames = omnia_audio_pcm_filled_frames();
                    const bool pcm_buf = omnia_audio_pcm_is_buffering();
                    const int64_t now_us = esp_timer_get_time();
                    if (omnia_radio_rebuf_wd_step(&rebuf_wd, s_paused, finite,
                                                  s_start_wd.start_completed,
                                                  pcm_buf, pcm_frames,
                                                  false, now_us)) {
                        ESP_LOGW(TAG, "Radio HLS: живой эфир в REBUF (PCM=0) и 0 байт "
                                 "из сокета > 10 с — закрытие соединения");
                        omnia_diag_event("REBUF (PCM=0) + NET 0 Б/с > 10 с — обрыв HLS");
                        rebuf_stuck = true;
                        break;
                    }
                    s_diag_sock_state = "READ";
                    errno = 0;
                    const int n = esp_http_client_read(
                        client, (char *)s_worker.http_read_scratch,
                        (int)sizeof(s_worker.http_read_scratch));
                    const int read_errno = errno;
                    if (n == -ESP_ERR_HTTP_EAGAIN ||
                        omnia_radio_read_would_block(n, read_errno)) {
                        /* read-timeout 1 с: сервер молчит — ждём дальше,
                         * но не дольше stall-таймаута потока (на паузе или
                         * конечном треке при бэкпрешере/буфере таймер паузируется). */
                        s_diag_sock_state = "WAIT";
                        const int64_t now_eagain = esp_timer_get_time();
                        size_t ring_free = 0U;
                        size_t ring_used = 0U;
                        (void)compressed_ring_stats(generation, &ring_free, NULL, NULL, &ring_used);
                        const bool ring_full_or_wait =
                            (ring_free < OMNIA_RADIO_PACE_MIN_BYTES) ||
                            (finite && ring_used > 0U);
                        if (omnia_radio_stall_timer_should_pause(
                                s_paused, finite, ring_full_or_wait,
                                omnia_audio_pcm_filled_frames())) {
                            last_data = now_eagain;
                            continue;
                        }
                        if (omnia_radio_rebuf_wd_step(&rebuf_wd, s_paused, finite,
                                                      s_start_wd.start_completed,
                                                      omnia_audio_pcm_is_buffering(),
                                                      omnia_audio_pcm_filled_frames(),
                                                      false, now_eagain)) {
                            ESP_LOGW(TAG, "Radio HLS: живой эфир в REBUF (PCM=0) и 0 байт "
                                     "из сокета > 10 с — закрытие соединения");
                            omnia_diag_event("REBUF (PCM=0) + NET 0 Б/с > 10 с — обрыв HLS");
                            rebuf_stuck = true;
                            break;
                        }
                        if (now_eagain - last_data >=
                            RADIO_HTTP_STALL_TIMEOUT_US) {
                            break;
                        }
                        continue;
                    }
                    if (n > 0) {
                        last_data = esp_timer_get_time();
                        omnia_radio_rebuf_wd_note_bytes(&rebuf_wd, last_data);
                        s_diag_net_bytes += (uint32_t)n;
                        diag_net_push(compressed_ring_used());
                        if (!sink(s_worker.http_read_scratch, (size_t)n,
                                  sink_ctx)) {
                            break;  /* ошибка снкса (generation и т.п.) */
                        }
                        continue;
                    }
                    done = true;   /* FIN: тело прочитано полностью */
                    break;
                }
                if (rebuf_stuck) {
                    hls_client_close();
                    return false;
                }
            } else if (status >= 300 && status < 400 && s_hls_location_seen &&
                       hop < RADIO_HLS_REDIRECT_MAX) {
                char resolved[OMNIA_RADIO_URL_CAP];
                if (omnia_radio_url_resolve(target, s_hls_location,
                                            resolved, sizeof(resolved))) {
                    copy_text(target, sizeof(target), resolved);
                    vTaskDelay(pdMS_TO_TICKS(100));
                    goto next_hop;  /* redirect: acquire сам сменит origin */
                }
                hls_client_close();
                diag_net_reset();   /* редирект без Location — ошибка */
                return false;
            } else {
                /* Ошибка подключения/статус: закрываем сокет (следующий
                 * запрос сделает свежий handshake) и сбрасываем [DIAG]. */
                hls_client_close();
                diag_net_reset();
                vTaskDelay(pdMS_TO_TICKS(100));
                return false;
            }
        } else {
            hls_client_close();
            diag_net_reset();
            vTaskDelay(pdMS_TO_TICKS(100));
            return false;
        }
        if (!done) {
            /* Stall/обрыв/остановка: соединение грязное — не храним. */
            hls_client_close();
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        return done;
next_hop:
        continue;
    }
    return false;
}

typedef struct { size_t len; bool failed; } hls_manifest_ctx_t;

static bool hls_manifest_sink(const uint8_t *data, size_t len, void *ctxv)
{
    hls_manifest_ctx_t *m = ctxv;
    if (m->len + len >= RADIO_HLS_MANIFEST_CAP) {
        m->failed = true;
        return false;              /* манифест больше буфера — не наш формат */
    }
    memcpy(s_hls_manifest + m->len, data, len);
    m->len += len;
    s_hls_manifest_len = m->len;
    return true;
}

/* ---- fMP4/HLS: разбор mp4-боксов и извлечение аудио ----
 * На стенде SomaFM 320K AAC HLS автодетект по телу сегмента ошибочно
 * выбирал MP3 (в fMP4 нет сигнатур) и давал n=0. Кодек назначается по
 * init-сегменту (mp4a/esds → AAC, fLaC → FLAC, Opus → OPUS); вся
 * механика боксов/ADTS живёт в omnia_hls_seg.c и покрыта хост-тестами
 * (tests/test_hls_seg.c), здесь — только связка с HTTP-транспортом. */
/* Состояние init-сегмента (stsz[] ~4 КиБ) — в PSRAM, как прежние
 * s_hls_stsz_var/s_hls_trun_sizes: нет роста .dram0.bss. */
EXT_RAM_BSS_ATTR static omnia_hls_mp4_session_t s_hls_mp4;
EXT_RAM_BSS_ATTR static omnia_hls_seg_ctx_t s_hls_seg;
/* One-shot логи и поколение сессии — тоже Octal PSRAM (нулевой рост
 * внутреннего SRAM после PR #66, см. контракт INTERNAL ≥ 75 КБ). */
EXT_RAM_BSS_ATTR static bool s_hls_logged_init;   /* лог init-сегмента */
EXT_RAM_BSS_ATTR static bool s_hls_logged_media;  /* лог первого media */
EXT_RAM_BSS_ATTR static uint32_t s_hls_gen;       /* поколение (в кольцо) */

static void hls_mp4_reset(void)
{
    memset(&s_hls_mp4, 0, sizeof(s_hls_mp4));
    s_hls_mp4.codec = OMNIA_HLS_MP4_NONE;
    s_hls_mp4.adts_profile = 1U;
    s_hls_mp4.adts_freq = 4U;
    s_hls_mp4.adts_ch = 2U;
    s_hls_codec_hint = SESSION_UNKNOWN;
}

static const char *hls_codec_name(omnia_hls_mp4_codec_t codec)
{
    switch (codec) {
    case OMNIA_HLS_MP4_AAC:   return "AAC";
    case OMNIA_HLS_MP4_FLAC:  return "FLAC";
    case OMNIA_HLS_MP4_OPUS:  return "OPUS";
    default:                  return "неизвестен";
    }
}

static void hls_log_boxes(uint32_t boxes, const char *phase)
{
    char list[64] = "";
    static const struct { uint32_t bit; const char *name; } names[] = {
        { OMNIA_HLS_BOX_FTYP, "ftyp" },
        { OMNIA_HLS_BOX_MOOV, "moov" },
        { OMNIA_HLS_BOX_MOOF, "moof" },
        { OMNIA_HLS_BOX_MDAT, "mdat" },
        { OMNIA_HLS_BOX_RAW,  "RAW" },
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if ((boxes & names[i].bit) == 0U) continue;
        if (list[0] != '\0') strncat(list, ",", sizeof(list) - strlen(list) - 1U);
        strncat(list, names[i].name, sizeof(list) - strlen(list) - 1U);
    }
    ESP_LOGI("radio", "HLS: %s, кодек %s, боксы [%s]",
             phase, hls_codec_name(s_hls_mp4.codec), list);
}

/* fMP4 FLAC: первые 8 байт префикса и формат из dfLa — один раз на сессию.
 * Эталон: 66 4C 61 43 80 00 00 22 и осмысленные Гц/бит/ch; мусорный формат
 * означает сдвиг внутри dfLa. */
static void hls_log_flac_prefix(void)
{
    uint8_t hdr[OMNIA_HLS_FLAC_PREFIX_BYTES];
    uint32_t hz = 0U;
    uint8_t bits = 0U, channels = 0U;
    if (!omnia_hls_flac_prefix(&s_hls_mp4, hdr) ||
        !omnia_hls_flac_format(&s_hls_mp4, &hz, &bits, &channels)) {
        ESP_LOGW("radio", "HLS FLAC: STREAMINFO в dfLa не найден — "
                 "префикс не сформирован");
        return;
    }
    ESP_LOGI("radio", "HLS FLAC: префикс %02X %02X %02X %02X %02X %02X %02X %02X, "
             "%lu Гц, %u бит, %u ch",
             hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7],
             (unsigned long)hz, (unsigned)bits, (unsigned)channels);
}

/* init-сегмент: кодек/ADTS-параметры + один лог на сессию. */
static void hls_parse_init(const uint8_t *p, size_t n)
{
    omnia_hls_mp4_parse_init(&s_hls_mp4, p, n);
    switch (s_hls_mp4.codec) {
    case OMNIA_HLS_MP4_AAC:   s_hls_codec_hint = SESSION_AAC;  break;
    case OMNIA_HLS_MP4_FLAC:  s_hls_codec_hint = SESSION_FLAC; break;
    case OMNIA_HLS_MP4_OPUS:  s_hls_codec_hint = SESSION_OPUS; break;
    default:                  break;
    }
    if (!s_hls_logged_init) {
        s_hls_logged_init = true;
        hls_log_boxes(OMNIA_HLS_BOX_FTYP | OMNIA_HLS_BOX_MOOV, "init");
        if (s_hls_mp4.codec == OMNIA_HLS_MP4_FLAC) hls_log_flac_prefix();
    }
}

/* Адаптер записи в сжатое кольцо (подпись omnia_hls_seg_feed). */
static bool hls_seg_sink_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    if (!compressed_ring_write(data, len, s_hls_gen)) return false;
    /* Прямой поток переводит CONNECTING → BUFFERING в feed_audio_data(); у
     * HLS свой путь записи, и без этого перехода статус всю сессию оставался
     * «connecting» (PLAYING/BUFFERING уточняет omnia_radio_get_status()). */
    if (!s_worker.audio_started) {
        s_worker.audio_started = true;
        if (!s_paused && stream_active(s_hls_gen))
            set_state(OMNIA_RADIO_BUFFERING, "");
    }
    return true;
}

/* Приёмник hls_http_get: байты сегмента → omnia_hls_seg_feed. */
static bool hls_seg_sink(const uint8_t *data, size_t len, void *ctxv)
{
    (void)ctxv;
    const bool ok = omnia_hls_seg_feed(&s_hls_seg, data, len, &s_hls_mp4,
                                       hls_seg_sink_write, NULL);
    if (ok && !s_hls_logged_media && !s_hls_seg.init_segment &&
        s_hls_seg.bytes_to_ring > 0U) {
        s_hls_logged_media = true;
        hls_log_boxes(s_hls_seg.boxes_seen, "media");
        ESP_LOGI("radio", "HLS: в кольцо отправлено %u байт",
                 (unsigned)s_hls_seg.bytes_to_ring);
    }
    return ok;
}

/* Загрузка одного сегмента (init или медиа) → сжатое кольцо.
 * init (EXT-X-MAP): накопленные байты (ftyp+moov, ≤8 КиБ) разбираем на
 * выходе — кодек/ADTS-параметры сессии + один лог. */
static bool hls_fetch_segment(const char *url, uint32_t generation,
                              bool mp4, bool is_init)
{
    omnia_hls_seg_ctx_t *ctx = &s_hls_seg;
    /* Омнивородный HLS: .ts (в т.ч. с query-токеном) → свой демуксер
     * в omnia_hls_seg.c; остальное — прежние BMFF/raw-ветки. */
    const bool ts = has_suffix_ci(url, ".ts") || strstr(url, ".ts?") != NULL;
    if (!is_init && ts) {
        omnia_hls_seg_begin_ts(ctx);
    } else {
        omnia_hls_seg_begin(ctx, mp4, is_init);
    }
    s_hls_gen = generation;
    const bool ok = hls_http_get(url, generation, hls_seg_sink, NULL);
    if (ok && mp4 && is_init && ctx->pre_len > 0U) {
        hls_parse_init(ctx->pre, ctx->pre_len);
    }
    return ok && stream_active(generation);
}

/* Разбирает накопленный манифест: master (true) или media (false + парс). */
static bool hls_parse_accumulated(bool *is_master, uint32_t *bandwidth_out)
{
    *is_master = false;
    *bandwidth_out = 0U;
    if (s_hls_manifest_len == 0U) return false;
    omnia_hls_variant_t best;
    memset(&best, 0, sizeof(best));
    if (omnia_hls_parse_master(s_hls_manifest, s_hls_manifest_len, &best)) {
        *is_master = true;
        *bandwidth_out = best.bandwidth;
        return best.uri[0] != '\0';
    }
    memset(&s_hls_media, 0, sizeof(s_hls_media));
    if (!omnia_hls_parse_media(s_hls_manifest, s_hls_manifest_len,
                               &s_hls_media)) {
        return false;
    }
    return true;
}


/* Основной цикл HLS-сессии: master → лучший поток → media → сегменты →
 * опрос targetduration/2 без повторной докачки уже загруженных. */
static bool radio_hls_run(const char *url, uint32_t generation,
                          const uint8_t *initial_body, size_t initial_len)
{
    char media_url[OMNIA_RADIO_URL_CAP];
    char base[OMNIA_RADIO_URL_CAP];
    copy_text(media_url, sizeof(media_url), url);
    unsigned retries = 0U;

    s_hls_manifest_len = 0U;
    memset(&s_hls_media, 0, sizeof(s_hls_media));
    s_hls_next_seq = 0U;
    s_hls_seq_valid = false;
    s_hls_init_pending = false;
    hls_mp4_reset();          /* кодек/ADTS-состояние свежей сессии */
    s_hls_logged_init = false;   /* one-shot логи — заново на сессию */
    s_hls_logged_media = false;
    diag_net_reset();

    if (initial_body && initial_len > 0U &&
        initial_len < RADIO_HLS_MANIFEST_CAP) {
        memcpy(s_hls_manifest, initial_body, initial_len);
        s_hls_manifest_len = initial_len;
    }

    for (;;) {
        if (!stream_active(generation)) return false;
        /* 1) Разбор накопленного манифеста: master или media. */
        bool is_master = false;
        uint32_t bandwidth = 0U;
        if (!hls_parse_accumulated(&is_master, &bandwidth)) {
            if (!autoheal_wait(generation, &retries,
                               "HLS: манифест не разобран")) {
                return false;
            }
            hls_manifest_ctx_t m = { 0 };
            s_hls_manifest_len = 0U;
            if (!hls_http_get(media_url, generation, hls_manifest_sink, &m) ||
                m.failed) {
                continue;
            }
            continue;   /* свежий манифест — заново в начало цикла */
        }
        /* 2) master → выбор лучшего потока → свежий media-манифест. */
        if (is_master) {
            omnia_hls_variant_t best;
            memset(&best, 0, sizeof(best));
            if (!omnia_hls_parse_master(s_hls_manifest, s_hls_manifest_len,
                                        &best) || best.uri[0] == '\0') {
                store_error(generation, "HLS: master без потоков");
                return false;
            }
            copy_text(base, sizeof(base), media_url);
            if (!omnia_radio_url_resolve(base, best.uri, media_url,
                                         sizeof(media_url))) {
                store_error(generation, "HLS: bad variant URI");
                return false;
            }
            omnia_diag_event("HLS: variant %lu бит/с",
                             (unsigned long)best.bandwidth);
            hls_manifest_ctx_t m = { 0 };
            s_hls_manifest_len = 0U;
            if (!hls_http_get(media_url, generation, hls_manifest_sink, &m) ||
                m.failed) {
                if (!autoheal_wait(generation, &retries,
                                   "HLS: media-манифест")) {
                    return false;
                }
                continue;
            }
            continue;   /* разобрать свежий media в начале цикла */
        }
        /* 3) media-манифест: сегменты от media_sequence до последнего. */
        if (!s_hls_seq_valid) {
            s_hls_next_seq = s_hls_media.media_sequence;
            s_hls_seq_valid = true;
            s_hls_init_pending = s_hls_media.has_map;
            omnia_diag_event("HLS: TARGETDURATION=%u с, сегментов=%u%s",
                             (unsigned)s_hls_media.target_duration_s,
                             (unsigned)s_hls_media.segment_count,
                             s_hls_media.has_map ? ", init есть" : "");
        }
        const bool map_is_mp4 =
            s_hls_media.map_uri[0] != '\0' &&
            (has_suffix_ci(s_hls_media.map_uri, ".mp4") ||
             has_suffix_ci(s_hls_media.map_uri, ".m4s"));
        /* init-сегмент (EXT-X-MAP) — однократно перед первым сегментом. */
        if (s_hls_init_pending && s_hls_media.map_uri[0] != '\0') {
            char init_url[OMNIA_RADIO_URL_CAP];
            copy_text(base, sizeof(base), media_url);
            if (!omnia_radio_url_resolve(base, s_hls_media.map_uri,
                                         init_url, sizeof(init_url))) {
                store_error(generation, "HLS: bad init URI");
                return false;
            }
            if (!hls_fetch_segment(init_url, generation, map_is_mp4, true)) {
                store_error(generation, "HLS: init segment failed");
                diag_net_reset();
                return false;
            }
            s_hls_init_pending = false;
        }
        bool new_segments = false;
        for (uint32_t i = 0; i < s_hls_media.segment_count; ++i) {
            if (!stream_active(generation)) return false;
            const omnia_hls_segment_t *seg = &s_hls_media.segments[i];
            /* Номер сегмента = MEDIA-SEQUENCE + позиция в плейлисте. */
            const uint32_t seg_seq = s_hls_media.media_sequence + i;
            if (seg_seq < s_hls_next_seq) continue;   /* без повторов */
            if (seg->discontinuity && s_hls_media.has_map) {
                /* после разрыва потока фрагмент может смениться: init
                 * перезапускается перед следующим сегментом. */
                s_hls_init_pending = true;
            }
            if (s_hls_init_pending && s_hls_media.map_uri[0] != '\0') {
                char init_url[OMNIA_RADIO_URL_CAP];
                copy_text(base, sizeof(base), media_url);
                if (!omnia_radio_url_resolve(base, s_hls_media.map_uri,
                                             init_url, sizeof(init_url))) {
                    continue;
                }
                if (!hls_fetch_segment(init_url, generation, map_is_mp4,
                                       true)) {
                    store_error(generation, "HLS: init after DISCONTINUITY");
                    return false;
                }
                s_hls_init_pending = false;
            }
            char seg_url[OMNIA_RADIO_URL_CAP];
            copy_text(base, sizeof(base), media_url);
            if (!omnia_radio_url_resolve(base, seg->uri, seg_url,
                                         sizeof(seg_url))) {
                s_hls_next_seq = seg_seq + 1U;
                continue;
            }
            const bool mp4 = has_suffix_ci(seg->uri, ".mp4") ||
                             has_suffix_ci(seg->uri, ".m4s");
            if (!hls_fetch_segment(seg_url, generation, mp4, false)) {
                store_error(generation, "HLS: сегмент не получен");
                diag_net_reset();
                return false;
            }
            s_hls_next_seq = seg_seq + 1U;
            s_hls_seq_valid = true;
            new_segments = true;
        }
        if (s_hls_media.end_list) {
            diag_net_reset();
            return true;             /* VOD-закончился: EOF наружу */
        }
        if (!stream_active(generation)) return false;
        /* 4) Опрос media-манифеста: targetduration/2, но не чаще 1/с. */
        uint32_t poll_ms = (uint32_t)s_hls_media.target_duration_s * 500U;
        if (poll_ms < RADIO_HLS_POLL_MIN_MS) poll_ms = RADIO_HLS_POLL_MIN_MS;
        if (!new_segments && poll_ms < 4000U) {
            /* Новых сегментов не было — не мельтим опросами. */
            poll_ms = 4000U;
        }
        const int64_t deadline =
            esp_timer_get_time() + (int64_t)poll_ms * 1000;
        while (stream_active(generation) && esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (!stream_active(generation)) return false;
        hls_manifest_ctx_t m = { 0 };
        s_hls_manifest_len = 0U;
        if (!hls_http_get(media_url, generation, hls_manifest_sink, &m) ||
            m.failed) {
            if (!autoheal_wait(generation, &retries,
                               "HLS: обновление манифеста")) {
                return false;
            }
            continue;
        }
        bool master_again = false;
        uint32_t bw_again = 0U;
        if (!hls_parse_accumulated(&master_again, &bw_again)) {
            if (!autoheal_wait(generation, &retries,
                               "HLS: обновление не разобрано")) {
                return false;
            }
            continue;
        }
        if (master_again) {
            /* плейлист вернулся к master — заново с выбором потока. */
            s_hls_seq_valid = false;
            continue;
        }
        /* Свежий media: обновить инициализацию, не опуская next_seq. */
        s_hls_init_pending = s_hls_media.has_map && s_hls_init_pending;
        if (s_hls_seq_valid &&
            s_hls_media.media_sequence > s_hls_next_seq) {
            /* Сегменты ушли из плейлиста — продолжаем с нового края. */
            s_hls_next_seq = s_hls_media.media_sequence;
        }
    }
}

/* Ожидание естественного EOF конечного трека (локальный файл .m4a/.mp4 с NAS):
 * ждём, пока декодер разберёт остаток сжатого кольца и I2S-фидер доиграет
 * PCM-подушку до нуля, затем даём ограниченное окно на доигрывание хвоста I2S
 * DMA и переводим радио в STOPPED с флагом s_natural_eof=true (без ERROR/Auto-Heal). */
static void wait_and_finish_finite_eof(uint32_t generation)
{
    if (!stream_active(generation)) return;
    const int64_t t0_us = esp_timer_get_time();
    const int64_t max_total_us = 120000000LL; /* жёсткий потолок 120 с */
    int64_t last_progress_us = t0_us;
    size_t prev_pcm = omnia_audio_pcm_filled_frames();
    size_t prev_comp = compressed_ring_used();
    bool decoder_done = false;
    bool pcm_drained = false;

    while (stream_active(generation) && (esp_timer_get_time() - t0_us) < max_total_us) {
        if (!s_decoder_eof_reached && s_decoder_task) {
            xTaskNotifyGive(s_decoder_task);
        }
        const bool dec_eof = s_decoder_eof_reached;
        const size_t pcm_frames = omnia_audio_pcm_filled_frames();
        const size_t comp_used = compressed_ring_used();
        if (dec_eof && comp_used == 0U) {
            omnia_audio_pcm_mark_eof();
        }
        if (pcm_frames != prev_pcm || comp_used != prev_comp || dec_eof) {
            if (pcm_frames != prev_pcm || comp_used != prev_comp) {
                last_progress_us = esp_timer_get_time();
                prev_pcm = pcm_frames;
                prev_comp = comp_used;
            }
        }
        if (dec_eof && pcm_frames == 0U) {
            decoder_done = true;
            pcm_drained = true;
            break;
        }
        if ((esp_timer_get_time() - last_progress_us) >= 4000000LL) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!stream_active(generation)) return;

    /* Гарантированно открываем PCM EOF-гейт перед завершением трека. */
    omnia_audio_pcm_release_eof_gate();
    if (decoder_done && pcm_drained) {
        /* Ждём физического доигрывания DMA-остатка I2S (ограниченно, ≤400 мс). */
        const int64_t tail_until_us = esp_timer_get_time() + 400000LL;
        while (stream_active(generation) && esp_timer_get_time() < tail_until_us) {
            if (omnia_audio_i2s_fill_ms() == 0U && esp_timer_get_time() >= last_progress_us + 40000LL) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    } else {
        ESP_LOGW(TAG, "Finite EOF: ожидание хвоста остановлено по лимиту "
                 "(decoder_eof=%d, pcm_drained=%d) — чистый STOPPED",
                 decoder_done ? 1 : 0, pcm_drained ? 1 : 0);
    }
    if (!stream_active(generation)) return;
    s_finite_track = false;
    s_natural_eof = true;
    set_state(OMNIA_RADIO_STOPPED, "");
    /* Хук DLNA (раздел 5.4a.2): задача DLNA сама вызывает
     * omnia_radio_consume_natural_eof() и решает, играть ли следующий трек.
     * Здесь только неблокирующий сигнал — без мьютексов и сокетов. */
    omnia_dlna_notify_natural_eof();
    ESP_LOGI(TAG, "Track EOF: естественное завершение трека → STOPPED (natural_eof=1)");
}

static void run_station(const radio_cmd_t *cmd)
{
    if (!cmd || !s_queue || !s_compressed_lock || !s_pcm_block ||
        !s_pools || s_pools->compressed_size < OMNIA_COMPRESSED_RING_BYTES ||
        s_pools->pcm_size < OMNIA_PCM_RING_BYTES) {
        store_error(cmd->generation, "радио требует PSRAM-кольца 1.5/2.5 МиБ");
        return;
    }
    /* Hysteresis is per radio session, not per HTTP connection. A reconnect
     * keeps the ring occupancy and therefore cannot bypass the 992 KiB resume
     * threshold; a new run_station() starts with a fresh gate. */
    omnia_radio_pace_gate_t pace_gate;
    omnia_radio_pace_gate_init(&pace_gate);
    s_worker.generation = cmd->generation;
    s_finite_track = cmd->finite_track;
    s_decoder_eof_reached = false;
    s_decoded_any = false;
    s_natural_eof = false;
    mp4_prog_stream_reset();
    s_hls_codec_hint = SESSION_UNKNOWN;
    copy_text(s_worker.url, sizeof(s_worker.url), cmd->url);
    copy_text(s_worker.station, sizeof(s_worker.station), cmd->station);
    s_worker.prev_redirect_url[0] = '\0';
    s_worker.audio_started = false;
    s_worker.content_type_logged = false;
    s_last_gapless_reconnect_us = 0;
    /* Сетевая фаза старта: отсчёт 8 с до Radio locked (фоновый реконнект
     * играющей сессии сюда не возвращается — autoheal продолжается внутри
     * этой же функции, lock уже выставлен). */
    s_radio_locked = false;
    s_radio_locked_us = 0;
    s_net_phase_t0_us = esp_timer_get_time();
    ESP_LOGI(TAG, "Starting radio: %s", s_worker.station[0]
             ? s_worker.station : "Internet Radio");

    unsigned playlist_depth = 0U;
    unsigned redirect_hops = 0U;
    unsigned reconnect_retries = 0U;
    while (playlist_depth < 3U && stream_active(cmd->generation)) {
        /* Playlist bodies are never decoded, so start each resolved playlist
         * hop with a clean compressed FIFO. Auto-Heal retries below only reopen
         * the FIFO and deliberately preserve the already-buffered PCM ring. */
        compressed_ring_reset(cmd->generation);
        bool followed_playlist = false;

        while (stream_active(cmd->generation)) {
            const bool playlist_url = has_suffix_ci(s_worker.url, ".m3u") ||
                                      has_suffix_ci(s_worker.url, ".m3u8") ||
                                      has_suffix_ci(s_worker.url, ".pls");
            omnia_radio_parser_init(&s_parser, playlist_url);
            s_worker.http_status = 0;
            s_worker.redirect_response = false;
            s_worker.redirect_location_seen = false;
            s_worker.redirect_location_invalid = false;
            s_worker.next_url[0] = '\0';

            esp_http_client_config_t config = {
                .url = s_worker.url,
                .event_handler = http_event,
                .user_data = NULL,
                .timeout_ms = (int)RADIO_HTTP_SOCKET_RCVTIMEO_MS,
                .buffer_size = RADIO_HTTP_BUFFER_BYTES,
                .buffer_size_tx = 512,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .user_agent = "Lavf/60.16.100",
                .disable_auto_redirect = true,
                .keep_alive_enable = true,
                .keep_alive_idle = RADIO_HTTP_KEEPALIVE_IDLE_S,
                .keep_alive_interval = RADIO_HTTP_KEEPALIVE_INTVL_S,
                .keep_alive_count = RADIO_HTTP_KEEPALIVE_CNT,
            };
            esp_http_client_handle_t client = esp_http_client_init(&config);
            if (!client) {
                compressed_ring_mark_eof(cmd->generation);
                if (s_finite_track) {
                    store_error(cmd->generation, "не удалось создать HTTP-клиент");
                    return;
                }
                if (!autoheal_wait(cmd->generation, &reconnect_retries,
                                   "не удалось создать HTTP-клиент")) return;
                continue;
            }
            (void)esp_http_client_set_method(client, HTTP_METHOD_GET);
            (void)esp_http_client_set_header(client, "Icy-MetaData", "1");
            (void)esp_http_client_set_header(client, "Accept-Encoding", "identity;q=1,*;q=0");
            (void)esp_http_client_set_header(client, "Cache-Control", "no-cache");
            (void)esp_http_client_set_header(client, "Pragma", "no-cache");
            /* Заголовок Accept ("любой MIME-тип") вместе с Icy-MetaData: 1
             * обязателен на каждом запросе и после каждого редиректа:
             * AzuraCast/reverse-proxy (например Mother Earth Radio) при
             * приоритетном web/списочном Accept уводит поток в цикл 301 https <-> http. */
            (void)esp_http_client_set_header(client, "Accept", "*/*");

            /* Non-blocking session: esp_http_client_open() +
             * fetch_headers() + read() instead of a blocking perform().
             * Every blocking call is bounded by RADIO_HTTP_READ_TIMEOUT_MS
             * (connect keeps RADIO_HTTP_TIMEOUT_MS) and each loop turn
             * re-checks stream_active(), so Play/Stop and station switches
             * are honored within one read timeout. This task is the only
             * owner of the handle and the only caller of cleanup() — foreign
             * cancel/close calls raced TLS teardown and caused
             * tlsf_free: block already marked as free. */
            esp_err_t err = ESP_ERR_TIMEOUT;
            bool headers_done = false;
            int body_result = 0;  /* 0: поток завершился (FIN), < 0: разрыв TCP;
                                   * -ESP_ERR_HTTP_EAGAIN: молчание сервера > 8 с */
            bool watchdog_reconnect = false; /* BUFFERING-watchdog запросил Auto-Heal */
            /* Сетевой бюджет старта: DNS + редиректы + TLS до Radio locked. */
            if (omnia_start_wd_net_expired(s_radio_locked, s_start_wd.start_completed,
                                           s_net_phase_t0_us, esp_timer_get_time())) {
                fail_stream(cmd->generation, RADIO_START_NET_FAIL_MSG);
            }
            if (stream_active(cmd->generation)) {
                err = esp_http_client_open(client, 0);
                if (err == ESP_OK) {
                    (void)esp_http_client_set_timeout_ms(
                        client, (int)RADIO_HTTP_READ_TIMEOUT_MS);
                    int header_waited_ms = 0;
                    while (stream_active(cmd->generation) &&
                           !s_watchdog_reconnect) {
                        const int64_t content_length =
                            esp_http_client_fetch_headers(client);
                        if (content_length != -ESP_ERR_HTTP_EAGAIN) {
                            headers_done = content_length >= 0;
                            if (!headers_done) err = ESP_FAIL;
                            break;
                        }
                        header_waited_ms += (int)RADIO_HTTP_READ_TIMEOUT_MS;
                        if (header_waited_ms >= (int)RADIO_HTTP_TIMEOUT_MS) {
                            err = ESP_ERR_TIMEOUT;
                            break;
                        }
                    }
                }
            }
            /* Тот же бюджет после open/fetch_headers: соединение есть, но
             * аудио-байты так и не пришли (не-audio ответ, молчание). */
            if (omnia_start_wd_net_expired(s_radio_locked, s_start_wd.start_completed,
                                           s_net_phase_t0_us, esp_timer_get_time())) {
                fail_stream(cmd->generation, RADIO_START_NET_FAIL_MSG);
            }
            int status = esp_http_client_get_status_code(client);
            bool rebuf_stuck_reconnect = false;
            if (headers_done) {
                const bool ok_status = (status >= 200 && status < 300) ||
                    (status == 0 && s_worker.http_status >= 200 && s_worker.http_status < 300);
                bool received_data = false;
                bool wait_notified = false;
                bool in_backpressure_wait = false;
                int64_t last_data_us = esp_timer_get_time();
                int64_t healthy_since_us = 0;
                uint64_t connect_written = 0U;
                (void)compressed_ring_stats(cmd->generation, NULL, &connect_written,
                                           NULL, NULL);
                omnia_radio_conn_confirm_t conn_confirm;
                omnia_radio_conn_confirm_init(&conn_confirm, connect_written);
                omnia_radio_rebuf_wd_t rebuf_wd;
                omnia_radio_rebuf_wd_init(&rebuf_wd, last_data_us);
                for (;;) {
                    if (!stream_active(cmd->generation)) break;
                    /* Пользовательская пауза: не крутим 8-с таймер простоя,
                     * сбрасываем отсчёт и не дёргаем сокет вхолостую. */
                    if (s_paused) {
                        s_diag_sock_state = "WAIT";
                        last_data_us = esp_timer_get_time();
                        omnia_radio_rebuf_wd_note_bytes(&rebuf_wd, last_data_us);
                        vTaskDelay(pdMS_TO_TICKS(20));
                        continue;
                    }
                    /* Сетевой бюджет живёт до первого аудио-байта в кольце. */
                    if (omnia_start_wd_net_expired(s_radio_locked,
                                                   s_start_wd.start_completed,
                                                   s_net_phase_t0_us,
                                                   esp_timer_get_time())) {
                        fail_stream(cmd->generation, RADIO_START_NET_FAIL_MSG);
                        break;
                    }
                    if (s_watchdog_reconnect) {
                        /* Сработал BUFFERING-watchdog после успешного старта:
                         * уходим на Auto-Heal (переподключение), не дожидаясь
                         * сетевого таймаута. Флаг гаснет в autoheal_wait(). */
                        watchdog_reconnect = true;
                        break;
                    }
                    /* 10-секундный watchdog зависания живого эфира в REBUF
                     * (PCM == 0 и 0 новых байт из сокета подряд). */
                    const bool finite_track = s_finite_track || s_mp4_stream.active;
                    const int64_t now_check_us = esp_timer_get_time();
                    if (omnia_radio_rebuf_wd_step(&rebuf_wd, s_paused, finite_track,
                                                  s_start_wd.start_completed,
                                                  omnia_audio_pcm_is_buffering(),
                                                  omnia_audio_pcm_filled_frames(),
                                                  false, now_check_us)) {
                        ESP_LOGW(TAG, "Radio: живой эфир завис в REBUF (PCM=0) и 0 байт "
                                 "из сокета > 10 с — принудительное закрытие соединения и Auto-Heal");
                        omnia_diag_event("REBUF (PCM=0) + NET 0 Б/с > 10 с — закрытие сокета → Auto-Heal");
                        rebuf_stuck_reconnect = true;
                        break;
                    }
                    /* Читаем полными пачками RADIO_HTTP_READ_BYTES (16384 Б)
                     * без дробления на 4 КБ. Для MP3/AAC ceiling — 1 МиБ:
                     * gate приостанавливает socket read на нём и разрешает
                     * продолжение только при occupancy <= 992 КиБ. FLAC/Opus/
                     * Vorbis (target_fill == 0) заполняют всё кольцо 1.5 МиБ.
                     * В хвосте (< 16384 Б) читаем ровно ring_free; при
                     * < 1024 Б отдаём 1 мс декодеру. PCM-gated startup и
                     * фоновое заполнение кольца от этого гейта не зависят. */
                    size_t read_len = sizeof(s_worker.http_read_scratch);
                    size_t cur_ring_free = 0U;
                    size_t cur_ring_used = 0U;
                    if (ok_status && s_parser.audio_mode &&
                        !s_parser.playlist_mode && !s_parser.text_plain_pending) {
                        if (!compressed_ring_stats(cmd->generation, &cur_ring_free,
                                                   NULL, NULL, &cur_ring_used)) {
                            vTaskDelay(pdMS_TO_TICKS(OMNIA_RADIO_PACE_DELAY_MS));
                            continue;
                        }
                        diag_net_push(cur_ring_used);  /* телеметрия [DIAG], ~4 Гц */
                        const size_t target_fill = compressed_ring_target_bytes();
                        const bool socket_read_open =
                            omnia_radio_pace_gate_step(&pace_gate, cur_ring_used,
                                                       target_fill);
                        read_len = socket_read_open
                            ? omnia_radio_pace_read_len(
                                omnia_radio_pace_ring_free(
                                    cur_ring_free, cur_ring_used, target_fill),
                                sizeof(s_worker.http_read_scratch))
                            : 0U;
                        if (read_len == 0U) {
                            /* Кольцо заполнено (в т.ч. по цели MP3/AAC): отдаём
                             * тик 1 мс декодеру и не засчитываем это как тишину
                             * сервера. */
                            in_backpressure_wait = true;
                            s_diag_sock_state = "WAIT";
                            last_data_us = esp_timer_get_time();
                            if (received_data) {
                                if (note_playback_health(&healthy_since_us,
                                                         &reconnect_retries)) {
                                    redirect_hops = 0U;
                                    s_worker.prev_redirect_url[0] = '\0';
                                    s_last_gapless_reconnect_us = 0;
                                }
                                check_new_connection_frames(
                                    cmd->generation, &conn_confirm,
                                    &reconnect_retries, &redirect_hops);
                            }
                            if (!wait_notified && s_decoder_task) {
                                xTaskNotifyGive(s_decoder_task);
                                wait_notified = true;
                            }
                            vTaskDelay(pdMS_TO_TICKS(OMNIA_RADIO_PACE_DELAY_MS));
                            continue;
                        }
                        in_backpressure_wait = false;
                        wait_notified = false;
                    }
                    s_diag_sock_state = "READ";
                    errno = 0;
                    const int n = esp_http_client_read(
                        client, (char *)s_worker.http_read_scratch,
                        (int)read_len);
                    const int read_errno = errno;
                    if (n == -ESP_ERR_HTTP_EAGAIN ||
                        omnia_radio_read_would_block(n, read_errno)) {
                        /* Аудит §3.6 (P1): таймаут чтения 1000 мс (пауза
                         * сервера/TLS-фрагментация) — рабочее состояние чтения,
                         * НЕ сетевая ошибка. Фатально только молчание дольше
                         * 8 с подряд (и стартовый кап до первого звука);
                         * для конечных треков (DLNA/.m4a/.mp4) при бэкпрешере
                         * кольца, WAIT или уже накопленном PCM таймер паузируется;
                         * в это окно считается здоровье, только если новое
                         * 2xx-соединение уже отдало байты. */
                        s_diag_sock_state = "WAIT";
                        const int64_t now_eagain_us = esp_timer_get_time();
                        size_t eagain_ring_free = cur_ring_free;
                        size_t eagain_ring_used = cur_ring_used;
                        if (ok_status && s_parser.audio_mode &&
                            !s_parser.playlist_mode && !s_parser.text_plain_pending) {
                            (void)compressed_ring_stats(cmd->generation, &eagain_ring_free,
                                                        NULL, NULL, &eagain_ring_used);
                        }
                        const bool finite_eagain = s_finite_track || s_mp4_stream.active;
                        const bool ring_full_or_wait =
                            (eagain_ring_free < OMNIA_RADIO_PACE_MIN_BYTES) ||
                            ((finite_eagain || in_backpressure_wait || wait_notified) &&
                             eagain_ring_used > 0U) ||
                            (eagain_ring_used >= compressed_ring_target_bytes() &&
                             compressed_ring_target_bytes() > 0U);
                        if (omnia_radio_stall_timer_should_pause(
                                s_paused, finite_eagain, ring_full_or_wait,
                                omnia_audio_pcm_filled_frames())) {
                            last_data_us = now_eagain_us;
                            continue;
                        }
                        if (omnia_radio_rebuf_wd_step(&rebuf_wd, s_paused, finite_eagain,
                                                      s_start_wd.start_completed,
                                                      omnia_audio_pcm_is_buffering(),
                                                      omnia_audio_pcm_filled_frames(),
                                                      false, now_eagain_us)) {
                            ESP_LOGW(TAG, "Radio: живой эфир завис в REBUF (PCM=0) и 0 байт "
                                     "из сокета > 10 с — принудительное закрытие соединения и Auto-Heal");
                            omnia_diag_event("REBUF (PCM=0) + NET 0 Б/с > 10 с — закрытие сокета → Auto-Heal");
                            rebuf_stuck_reconnect = true;
                            break;
                        }
                        if (ok_status && received_data) {
                            if (note_playback_health(&healthy_since_us, &reconnect_retries)) {
                                redirect_hops = 0U;
                                s_worker.prev_redirect_url[0] = '\0';
                                s_last_gapless_reconnect_us = 0;
                            }
                            check_new_connection_frames(
                                cmd->generation, &conn_confirm,
                                &reconnect_retries, &redirect_hops);
                        }
                        if (now_eagain_us - last_data_us >=
                            RADIO_HTTP_STALL_TIMEOUT_US) {
                            body_result = -ESP_ERR_HTTP_EAGAIN;
                            ESP_LOGW(TAG, "Radio: нет входных данных дольше 8 с — "
                                     "обрыв сессии (autoheal)");
                            break;
                        }
                        continue;
                    }
                    if (n > 0) {
                        received_data = true;
                        in_backpressure_wait = false;
                        last_data_us = esp_timer_get_time();
                        omnia_radio_rebuf_wd_note_bytes(&rebuf_wd, last_data_us);
                        s_diag_net_bytes += (uint32_t)n;
                        if (ok_status) {
                            if (note_playback_health(&healthy_since_us, &reconnect_retries)) {
                                redirect_hops = 0U;
                                s_worker.prev_redirect_url[0] = '\0';
                                s_last_gapless_reconnect_us = 0;
                            }
                            check_new_connection_frames(
                                cmd->generation, &conn_confirm,
                                &reconnect_retries, &redirect_hops);
                        }
                        continue;
                    }
                    /* Перед выходом по FIN/разрыву засчитываем накопленные ≥3 с
                     * стабильного звука или подтверждённые новые аудиофреймы,
                     * чтобы счётчик обнулился в 0/5 до autoheal_wait. */
                    if (ok_status && received_data) {
                        if (note_playback_health(&healthy_since_us, &reconnect_retries)) {
                            redirect_hops = 0U;
                            s_worker.prev_redirect_url[0] = '\0';
                            s_last_gapless_reconnect_us = 0;
                        }
                        check_new_connection_frames(
                            cmd->generation, &conn_confirm,
                            &reconnect_retries, &redirect_hops);
                    }
                    /* n == 0: реальное закрытие сокета сервером (FIN). */
                    if (n < 0) body_result = n;
                    break;
                }
            }
            /* A redirect is followed only after this handle (including TLS
             * state) has been fully cleaned up. The next iteration creates a
             * fresh client/TLS session for the Location target. */
            if (rebuf_stuck_reconnect) {
                /* Принудительный разрыв зависшего сокета ДО cleanup(),
                 * чтобы TCP/TLS не ушёл в keep-alive полуоткрытым. */
                (void)esp_http_client_close(client);
            }
            esp_http_client_cleanup(client);
            /* §Часть1.2b (мгновенный ресинк + пауза TLS): mbedTLS освобождает
             * сокеты/сессию асинхронно — без паузы следующий handshake может
             * стартовать на ещё занятых ресурсах. 100 мс дают стеку TLS
             * довести освобождение до конца перед новым подключением. */
            vTaskDelay(pdMS_TO_TICKS(100));
            if (status == 0) status = s_worker.http_status;
            if (!stream_active(cmd->generation)) return;

            if (rebuf_stuck_reconnect) {
                compressed_ring_mark_eof(cmd->generation);
                if (!autoheal_wait(cmd->generation, &reconnect_retries,
                                   "REBUF (PCM=0) + NET 0 Б/с > 10 с")) {
                    mp4_prog_stream_reset();
                    return;
                }
                continue;
            }

            if (watchdog_reconnect || s_watchdog_reconnect) {
                /* Эфир шёл, но PCM-порог не набирался 6 с — Auto-Heal
                 * (переподключение) вместо ERROR: кольцо PCM продолжит
                 * наполняться после reopen, буферная подушка сохраняется. */
                compressed_ring_mark_eof(cmd->generation);
                if (!autoheal_wait(cmd->generation, &reconnect_retries,
                                   "buffering-watchdog: переподключение")) return;
                continue;
            }

            if (http_status_is_redirect(status)) {
                if (s_worker.redirect_location_invalid ||
                    !s_worker.redirect_location_seen) {
                    store_error(cmd->generation, "HTTP-перенаправление без корректного Location");
                    return;
                }
                if (redirect_hops >= RADIO_MAX_REDIRECT_HOPS) {
                    store_error(cmd->generation, "слишком много HTTP-перенаправлений");
                    return;
                }
                char resolved_url[OMNIA_RADIO_URL_CAP];
                if (!omnia_radio_url_resolve(s_worker.url, s_worker.next_url,
                                             resolved_url, sizeof(resolved_url))) {
                    store_error(cmd->generation, "некорректный URL HTTP-перенаправления");
                    return;
                }
                if (omnia_radio_is_redirect_loop(s_worker.prev_redirect_url,
                                                 s_worker.url, resolved_url)) {
                    ESP_LOGW(TAG, "Radio HTTP %d redirect loop detected: %s -> %s",
                             status, s_worker.url, resolved_url);
                    store_error(cmd->generation, "цикл HTTP-перенаправлений");
                    return;
                }
                copy_text(s_worker.prev_redirect_url,
                          sizeof(s_worker.prev_redirect_url), s_worker.url);
                copy_text(s_worker.url, sizeof(s_worker.url), resolved_url);
                ++redirect_hops;
                ESP_LOGI(TAG, "Radio HTTP %d redirect (%u/%u) -> %s",
                         status, redirect_hops, (unsigned)RADIO_MAX_REDIRECT_HOPS,
                         resolved_url);
                compressed_ring_reopen(cmd->generation);
                continue;
            }

            /* Досылаем короткий хвост (< 8 Б), если файл оказался крошечным. */
            if (!s_mp4_stream.active && !s_mp4_stream.sniff_decided &&
                s_mp4_stream.sniff_len > 0U && s_parser.audio_mode) {
                s_mp4_stream.sniff_decided = true;
                (void)audio_stream_bytes(s_mp4_stream.sniff, s_mp4_stream.sniff_len);
                s_mp4_stream.sniff_len = 0U;
            }

            /* ON_FINISH is not guaranteed on every socket error/cancellation. */
            compressed_ring_mark_eof(cmd->generation);
            if (!stream_active(cmd->generation)) return;

            /* Ошибки разбора прогрессивного ISO BMFF (.m4a/.mp4) до автохила. */
            if (s_mp4_stream.active) {
                if (omnia_mp4_prog_unsupported(&s_mp4_prog)) {
                    store_error(cmd->generation,
                                "Кодек MP4/M4A не поддерживается (нужны AAC/FLAC/Opus)");
                    mp4_prog_stream_reset();
                    return;
                }
                if (err == ESP_OK && status >= 200 && status < 300 && body_result == 0 &&
                    !omnia_mp4_prog_saw_mdat(&s_mp4_prog) && omnia_mp4_prog_saw_ftyp(&s_mp4_prog)) {
                    store_error(cmd->generation,
                                "В MP4/M4A не найдено аудиоданных (нужны AAC/FLAC/Opus)");
                    mp4_prog_stream_reset();
                    return;
                }
            }

            const bool finite_or_mp4 = s_finite_track || s_mp4_stream.active;
            const bool natural_eof = omnia_radio_is_natural_http_eof(
                finite_or_mp4, status, body_result, s_decoded_any);
            if (natural_eof) {
                if (!s_decoded_any && s_decoder_task) {
                    /* Короткий локальный файл: даём декодеру до 300 мс выдать первые PCM. */
                    const int64_t wait_dec_us = esp_timer_get_time() + 300000LL;
                    while (stream_active(cmd->generation) &&
                           !s_decoded_any &&
                           esp_timer_get_time() < wait_dec_us) {
                        xTaskNotifyGive(s_decoder_task);
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                }
                if (!stream_active(cmd->generation)) {
                    mp4_prog_stream_reset();
                    return;
                }
                if (!s_decoded_any) {
                    store_error(cmd->generation,
                                s_mp4_stream.active
                                    ? "В MP4/M4A не найдено декодируемого аудио (AAC/FLAC/Opus)"
                                    : "Пустой или неподдерживаемый аудиофайл");
                    mp4_prog_stream_reset();
                    return;
                }
                ESP_LOGI(TAG, "HTTP EOF (%s): тело прочитано полностью (status=%d) — "
                         "ждём доигрывание PCM без Auto-Heal",
                         s_mp4_stream.active ? "MP4/M4A" : "конечный трек",
                         status);
                wait_and_finish_finite_eof(cmd->generation);
                mp4_prog_stream_reset();
                return;
            }

            if (err != ESP_OK || status == 0 || status >= 500) {
                if (s_finite_track) {
                    store_error(cmd->generation, "ошибка сети при воспроизведении трека");
                    mp4_prog_stream_reset();
                    return;
                }
                if (!autoheal_wait(cmd->generation, &reconnect_retries,
                                   "ошибка TCP/HTTP потока")) {
                    mp4_prog_stream_reset();
                    return;
                }
                continue;
            }
            if (status < 200 || status >= 300) {
                store_error(cmd->generation, "радиостанция вернула HTTP ошибку");
                mp4_prog_stream_reset();
                return;
            }
            if (!finish_text_plain_probe()) {
                mp4_prog_stream_reset();
                return;
            }
            /* HLS Live/VOD (.m3u8): собственная сессия вместо прямого потока. */
            if (hls_response_detected()) {
                const bool hls_ok = radio_hls_run(s_worker.url, cmd->generation,
                                                  s_parser.playlist,
                                                  s_parser.playlist_len);
                hls_client_close();   /* keep-alive закрыть на выходе */
                compressed_ring_mark_eof(cmd->generation);
                if (hls_ok && stream_active(cmd->generation) && s_decoded_any &&
                    (s_finite_track || s_mp4_stream.active)) {
                    wait_and_finish_finite_eof(cmd->generation);
                }
                mp4_prog_stream_reset();
                return;
            }
            if (s_parser.playlist_mode ||
                (!s_parser.audio_mode && s_parser.playlist_len > 0U)) {
                if (!extract_playlist_url((const char *)s_parser.playlist,
                                          s_worker.next_url, sizeof(s_worker.next_url))) {
                    store_error(cmd->generation, "в плейлисте нет URL потока");
                    mp4_prog_stream_reset();
                    return;
                }
                copy_text(s_worker.url, sizeof(s_worker.url), s_worker.next_url);
                s_worker.prev_redirect_url[0] = '\0';
                redirect_hops = 0U;
                reconnect_retries = 0U;
                ++playlist_depth;
                followed_playlist = true;
                mp4_prog_stream_reset();
                break;
            }

            portENTER_CRITICAL(&s_state_mux);
            copy_text(s_state.station, sizeof(s_state.station),
                      (s_station_name_authoritative || !s_parser.station[0])
                          ? s_worker.station : s_parser.station);
            portEXIT_CRITICAL(&s_state_mux);

            /* A live response ending (cleanly or via TCP error) is a stream
             * interruption. Keep the PCM PSRAM ring running and reconnect in
             * the background instead of changing the station to ERROR. */
            const char *end_reason = body_result == -ESP_ERR_HTTP_EAGAIN
                ? "нет входных данных дольше 8 с"
                : (body_result == 0 ? "поток завершился" : "разрыв TCP");
            if (s_finite_track) {
                store_error(cmd->generation, "разрыв соединения при воспроизведении трека");
                mp4_prog_stream_reset();
                return;
            }
            if (!autoheal_wait(cmd->generation, &reconnect_retries,
                               end_reason)) {
                mp4_prog_stream_reset();
                return;
            }
        }

        if (!stream_active(cmd->generation)) return;
        if (!followed_playlist) return;
    }
    if (stream_active(cmd->generation))
        store_error(cmd->generation, "слишком много уровней плейлиста");
}

static void radio_task(void *arg)
{
    (void)arg;
    while (1) {
        if (xQueueReceive(s_queue, &s_worker.command, portMAX_DELAY) != pdTRUE) continue;
        if (xSemaphoreTake(s_submit_lock, portMAX_DELAY) != pdTRUE) continue;
        if (s_worker.command.generation != s_submit_generation) {
            /* A newer Play/Stop replaced this item while it was being received. */
            xSemaphoreGive(s_submit_lock);
            continue;
        }
        const uint32_t generation = s_worker.command.generation;
        xSemaphoreGive(s_submit_lock);

        /* The decoder owns minimp3 and flushes old PCM only after it has left
         * any backpressured write loop for the previous station. */
        if (!wait_for_decoder_reset(generation)) continue;
        if (xSemaphoreTake(s_submit_lock, portMAX_DELAY) != pdTRUE) continue;
        if (generation != s_submit_generation ||
            generation != current_stream_generation()) {
            xSemaphoreGive(s_submit_lock);
            continue;
        }
        if (s_worker.command.kind == RADIO_CMD_STOP) {
            s_stop_requested = true;
            s_paused = false;
            s_pause_muted = false;
            s_finite_track = false;
            s_decoder_eof_reached = false;
            s_decoded_any = false;
            mp4_prog_stream_reset();
            xSemaphoreGive(s_submit_lock);
            lufs_deactivate(); /* явный стоп: поправка станции не переживает эфир */
            continue;
        }

        /* Keep PCM writes disabled while connecting and probing headers. The
         * decoder enables the ring only after a valid MP3 frame and Fs sync. */
        s_paused = false;
        s_stop_requested = false;
        xSemaphoreGive(s_submit_lock);
        run_station(&s_worker.command);

    }
}

esp_err_t omnia_radio_init(omnia_static_pools_t *pools)
{
    if (!pools || !pools->compressed_ring || !pools->pcm_ring) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pools->compressed_size < OMNIA_COMPRESSED_RING_BYTES ||
        pools->pcm_size < OMNIA_PCM_RING_BYTES) {
        ESP_LOGE(TAG, "radio requires the full 1.5 MiB compressed and 2.5 MiB PCM PSRAM rings");
        return ESP_ERR_NO_MEM;
    }
    if (s_queue) return s_pools == pools ? ESP_OK : ESP_ERR_INVALID_STATE;

    /* NVS-флаг авто-уровня — RAM-копия; дальше к Flash за ним не ходим
     * (декодер/радио-задачи к Flash не обращаются — см. комментарий стеков). */
    lufs_load_enabled();

    QueueHandle_t queue = xQueueCreate(1U, sizeof(radio_cmd_t));
    SemaphoreHandle_t submit_lock = xSemaphoreCreateMutex();
    SemaphoreHandle_t compressed_lock = xSemaphoreCreateMutex();
    SemaphoreHandle_t reset_ack = xSemaphoreCreateBinary();
    SemaphoreHandle_t lufs_lock = xSemaphoreCreateMutex();
    if (!queue || !submit_lock || !compressed_lock || !reset_ack || !lufs_lock) {
        if (queue) vQueueDelete(queue);
        if (submit_lock) vSemaphoreDelete(submit_lock);
        if (compressed_lock) vSemaphoreDelete(compressed_lock);
        if (reset_ack) vSemaphoreDelete(reset_ack);
        if (lufs_lock) vSemaphoreDelete(lufs_lock);
        return ESP_ERR_NO_MEM;
    }

    /* Publish dependencies before either worker becomes runnable. The 1.5 MiB
     * compressed ring is the caller-owned PSRAM pool; decoder windows and
     * non-DMA scratch arrays are placed in EXT_RAM_BSS_ATTR sections. */
    s_pools = pools;
    s_queue = queue;
    s_submit_lock = submit_lock;
    s_compressed_lock = compressed_lock;
    s_decoder_reset_ack = reset_ack;
    s_lufs_pending_lock = lufs_lock;
    s_decoder_task = NULL;
    omnia_byte_ring_init(&s_compressed_ring, pools->compressed_ring,
                         pools->compressed_size);
    s_compressed_generation = 0U;
    s_compressed_eof = false;
    s_stop_requested = true;
    s_paused = false;
    s_pause_muted = false;
    portENTER_CRITICAL(&s_stream_mux);
    s_stream_generation = 0U;
    s_decoder_ack_generation = 0U;
    portEXIT_CRITICAL(&s_stream_mux);
    s_submit_generation = 0U;
    memset(&s_worker, 0, sizeof(s_worker));
    memset(&s_parser, 0, sizeof(s_parser));
    memset(&s_submit_command, 0, sizeof(s_submit_command));
    memset(&s_state, 0, sizeof(s_state));
    s_state.state = OMNIA_RADIO_STOPPED;
    omnia_web_radio_snapshot_init(&s_web_snapshot);
    omnia_start_wd_init(&s_start_wd);

    /* Стабилизация 24/7 (живой стенд: IDLE0 TWDT на Core 0): декодер
     * возвращён на Core 1 рядом с I2S-feeder'ом (prio 22 > 7 — feeder
     * всегда главнее, decode уступает ему ядро). Core 0 остаётся под
     * radio_task (prio 6) и Wi-Fi/TLS; IDLE0 получает свой тик, а
     * декодер больше не душит IDLE0 своим 7-м приоритетом. Тяжёлые
     * потоки MP3 320k / FLAC 44.1-192 кГц делят Core 1 с фидером, но
     * уступают ему по приоритету и раз в 250 мс уступают yield'ом. */
    /* Стеки omnia_decode (16 КБ) и omnia_radio (24 КБ) вынесены в Octal PSRAM
     * (обе задачи не обращаются к Flash/NVS — запись last_station идёт из
     * задачи вызывающего httpd/autoplay_task), TCB остаются во внутренней SRAM. */
    static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t
        s_decoder_stack[RADIO_DECODER_TASK_STACK_BYTES];
    static StaticTask_t s_decoder_tcb;
    static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t
        s_radio_stack[RADIO_NETWORK_TASK_STACK_BYTES];
    static StaticTask_t s_radio_tcb;
    /* Приоритет декодера ≤ tskIDLE_PRIORITY + 4: строго ниже фидера I2S
     * (configMAX_PRIORITIES - 2 на Core 1) и httpd — при быстрых
     * переключениях станций Core 1 всегда выдаёт PCM в DMA. */
    s_decoder_task = xTaskCreateStaticPinnedToCore(
        radio_decoder_task, "omnia_decode",
        sizeof(s_decoder_stack) / sizeof(StackType_t), NULL,
        tskIDLE_PRIORITY + 4,
        s_decoder_stack, &s_decoder_tcb, 1);
    if (!s_decoder_task) {
        goto task_create_failed;
    }
    /* TLS remains isolated on the larger network task; decode drains compressed
     * bytes concurrently and backpressures only on full rings. */
    if (!xTaskCreateStaticPinnedToCore(
            radio_task, "omnia_radio",
            sizeof(s_radio_stack) / sizeof(StackType_t), NULL, 6U,
            s_radio_stack, &s_radio_tcb, 0)) {
        vTaskDelete(s_decoder_task);
        s_decoder_task = NULL;
        goto task_create_failed;
    }

    ESP_LOGI(TAG, "Radio workers ready (compressed=%u KiB, PCM=%u KiB, "
             "prebuffer=%u-%u ms, tick=%u Hz)",
             (unsigned)(pools->compressed_size / 1024U),
             (unsigned)(pools->pcm_size / 1024U),
             (unsigned)OMNIA_PCM_PREBUFFER_MIN_MS,
             (unsigned)OMNIA_PCM_PREBUFFER_GATE_MAX_MS,
             (unsigned)configTICK_RATE_HZ);
    return ESP_OK;

task_create_failed:
    s_queue = NULL;
    s_submit_lock = NULL;
    s_compressed_lock = NULL;
    s_decoder_reset_ack = NULL;
    s_lufs_pending_lock = NULL;
    s_decoder_task = NULL;
    s_pools = NULL;
    vQueueDelete(queue);
    vSemaphoreDelete(submit_lock);
    vSemaphoreDelete(compressed_lock);
    vSemaphoreDelete(reset_ack);
    vSemaphoreDelete(lufs_lock);
    return ESP_ERR_NO_MEM;
}

esp_err_t omnia_radio_play(const char *url, const char *station)
{
    return omnia_radio_play_with_opts(url, station, NULL);
}

esp_err_t omnia_radio_play_with_opts(const char *url, const char *station,
                                     const omnia_radio_play_opts_t *opts)
{
    /* Stage-2 §5.4: новый запуск — новый стартовый кап (12–20 с по цели)
     * и свежий токен единственного быстрого reconnect'а (Auto-Heal их
     * не трогает). */
    omnia_start_wd_init(&s_start_wd);

    if (!s_queue || !s_compressed_lock || !s_decoder_task || !s_pcm_block)
        return ESP_ERR_INVALID_STATE;
    if (!url) return ESP_ERR_INVALID_ARG;
    const size_t url_len = bounded_strlen(url, OMNIA_RADIO_URL_CAP);
    if (url_len >= OMNIA_RADIO_URL_CAP) return ESP_ERR_INVALID_SIZE;
    if (!omnia_radio_url_is_http((const uint8_t *)url, url_len)) return ESP_ERR_INVALID_ARG;
    /* Флагманская логика Play: звук должен начаться сразу. Если тракт AT32
     * замьючен — кнопкой MUTE или паузой радио — снимаем MUTE до старта
     * потока, чтобы не требовать отдельного нажатия «Снять MUTE». */
    omnia_at32_status_t at32;
    omnia_at32_get_latest_status(&at32);
    if (s_pause_muted || at32.muted) {
        const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
        (void)omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, &unmute, sizeof(unmute), 400U);
        s_pause_muted = false;
    }
    const bool save_last = opts ? opts->save_last : true;
    const bool finite_track = opts ? opts->finite_track : false;
    const esp_err_t err =
        queue_command_ex(RADIO_CMD_PLAY, url, station && *station ? station : url,
                         finite_track);
    /* Этап 2.1 (автозапуск): запоминаем последнюю запущенную станцию радио —
     * конечные треки и запросы с save_last=false НЕ перезаписывают NVS last_station. */
    if (err == ESP_OK && save_last && !finite_track) {
        radio_save_last_station(url, station && *station ? station : url);
    }
    return err;
}

esp_err_t omnia_radio_set_paused(bool paused)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    /* Читаем только поле state под спинлоком — не кладём ~2.5 КБ
     * omnia_radio_status_t на 8-КБ стек вызывающей задачи httpd. */
    portENTER_CRITICAL(&s_state_mux);
    const omnia_radio_state_t cur_state = s_paused ? OMNIA_RADIO_PAUSED : s_state.state;
    portEXIT_CRITICAL(&s_state_mux);
    if (cur_state == OMNIA_RADIO_STOPPED || cur_state == OMNIA_RADIO_ERROR) return ESP_ERR_INVALID_STATE;
    if (paused && !s_paused) {
        omnia_at32_status_t before;
        omnia_at32_get_latest_status(&before);
        if (!before.muted) {
            const omnia_cmd_mute_t mute = { .ramp_ms = 50U, .hard_xsmt = 0U };
            const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute), 400U);
            if (err != ESP_OK) return err;
            s_pause_muted = true;
        }
    } else if (!paused && s_paused && s_pause_muted) {
        const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
        const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, &unmute, sizeof(unmute), 400U);
        if (err != ESP_OK) return err;
        s_pause_muted = false;
    }
    s_paused = paused;
    set_state(paused ? OMNIA_RADIO_PAUSED : OMNIA_RADIO_PLAYING, "");
    return ESP_OK;
}

void omnia_radio_stop(void)
{
    const esp_err_t err = queue_command(RADIO_CMD_STOP, NULL, NULL);
    if (err != ESP_OK) {
        /* Очередь занята: STOP не поставлен, эфир продолжается — повторите команду. */
        ESP_LOGW(TAG, "STOP не поставлен: %s", esp_err_to_name(err));
    }
}

void omnia_radio_soft_stop(uint32_t fade_ms)
{
    if (!s_queue) return;
    if (fade_ms == 0U) fade_ms = 60U;
    if (fade_ms > 150U) fade_ms = 150U;

    portENTER_CRITICAL(&s_state_mux);
    const omnia_radio_state_t cur_state = s_paused ? OMNIA_RADIO_PAUSED : s_state.state;
    portEXIT_CRITICAL(&s_state_mux);

    if (cur_state != OMNIA_RADIO_STOPPED && cur_state != OMNIA_RADIO_ERROR) {
        omnia_at32_status_t at32;
        omnia_at32_get_latest_status(&at32);
        const bool esp32_i2s_active =
            at32.active_i2s_src == (uint8_t)OMNIA_SRC_ESP32_I2S ||
            at32.active_i2s_src == (uint8_t)OMNIA_SRC_NONE_SILENCE;
        if (!at32.muted && esp32_i2s_active) {
            const omnia_cmd_mute_t mute = {
                .ramp_ms = (uint16_t)fade_ms,
                .hard_xsmt = 0U,
            };
            (void)omnia_at32_send_cmd_sync(OMNIA_CMD_MUTE, &mute, sizeof(mute), 400U);
            s_pause_muted = true;
            vTaskDelay(pdMS_TO_TICKS(fade_ms));
        }
    }
    omnia_audio_pcm_clear();
    const esp_err_t err = queue_command(RADIO_CMD_STOP, NULL, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "soft STOP не поставлен: %s", esp_err_to_name(err));
    }
}

bool omnia_radio_is_active(void)
{
    if (!s_queue || s_stop_requested) return false;
    portENTER_CRITICAL(&s_state_mux);
    const omnia_radio_state_t st = s_paused ? OMNIA_RADIO_PAUSED : s_state.state;
    portEXIT_CRITICAL(&s_state_mux);
    return st == OMNIA_RADIO_CONNECTING ||
           st == OMNIA_RADIO_BUFFERING ||
           st == OMNIA_RADIO_PLAYING ||
           st == OMNIA_RADIO_PAUSED;
}

bool omnia_radio_consume_natural_eof(void)
{
    const bool v = s_natural_eof;
    s_natural_eof = false;
    return v;
}

void omnia_radio_get_status(omnia_radio_status_t *out)
{
    if (!out) return;
    bool paused;
    portENTER_CRITICAL(&s_state_mux);
    *out = s_state;
    paused = s_paused;
    portEXIT_CRITICAL(&s_state_mux);

    if (paused) {
        out->state = OMNIA_RADIO_PAUSED;
    } else if (out->state == OMNIA_RADIO_PLAYING ||
               out->state == OMNIA_RADIO_BUFFERING) {
        bool buffering = true;
        if (omnia_audio_pcm_is_buffering_try(&buffering)) {
            s_last_pcm_buffering = buffering;
        } else {
            buffering = s_last_pcm_buffering;
        }
        out->state = buffering ? OMNIA_RADIO_BUFFERING : OMNIA_RADIO_PLAYING;
    }
}

void omnia_radio_get_web_snapshot(omnia_web_radio_snapshot_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_snapshot_mux);
    *out = s_web_snapshot;
    const bool paused = s_paused;
    portEXIT_CRITICAL(&s_snapshot_mux);

    if (paused) {
        copy_text(out->state_name, sizeof(out->state_name), "paused");
    } else if (strcmp(out->state_name, "playing") == 0 ||
               strcmp(out->state_name, "buffering") == 0) {
        bool buffering = true;
        if (omnia_audio_pcm_is_buffering_try(&buffering)) {
            s_last_pcm_buffering = buffering;
        } else {
            buffering = s_last_pcm_buffering;
        }
        copy_text(out->state_name, sizeof(out->state_name),
                  buffering ? "buffering" : "playing");
    }
}

void omnia_radio_get_identity(char *requested_url, size_t url_cap,
                              char *station_id, size_t id_cap)
{
    if (requested_url && url_cap) requested_url[0] = '\0';
    if (station_id && id_cap) station_id[0] = '\0';
    /* Копируемые поля только под мьютексом состояния; буферы вызывающего
     * (static в веб-слое) не растут стек httpd в размер структуры. */
    portENTER_CRITICAL(&s_state_mux);
    if (requested_url && url_cap)
        copy_text(requested_url, url_cap, s_state.requested_url);
    if (station_id && id_cap)
        copy_text(station_id, id_cap, s_state.station_id);
    portEXIT_CRITICAL(&s_state_mux);
}

void omnia_radio_sync_fs(uint32_t hz)
{
    if (hz != 44100U && hz != 48000U) return;
    /* Аудит §5.3 (P1): единый контроллер частоты — set_audio_rate() в декодере
     * остаётся ЕДИНСТВЕННЫМ писателем Fs-транзакции. Здесь только синхронизируем
     * локальное знание радио о ручном SET_FS из веба: если Play успел стартовать
     * между проверкой h_fs() и командой, декодер увидит рассинхрон и пройдёт
     * полную транзакцию MUTE → drain/reset → SET_FS → UNMUTE, а не будет тихо
     * писать 44,1k-кадры в 48k-тракт. */
    s_fs_hz = hz;
}

esp_err_t omnia_radio_save_custom(const char *url, const char *station)
{
    if (!url) return ESP_ERR_INVALID_ARG;
    const size_t url_len = bounded_strlen(url, OMNIA_RADIO_URL_CAP);
    if (url_len >= OMNIA_RADIO_URL_CAP) return ESP_ERR_INVALID_SIZE;
    if (!omnia_radio_url_is_http((const uint8_t *)url, url_len)) return ESP_ERR_INVALID_ARG;
    if (station && bounded_strlen(station, OMNIA_RADIO_STATION_CAP) >= OMNIA_RADIO_STATION_CAP)
        return ESP_ERR_INVALID_SIZE;
    nvs_handle_t h;
    esp_err_t err = nvs_open(RADIO_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, RADIO_NVS_URL, url);
    if (err == ESP_OK) err = nvs_set_str(h, RADIO_NVS_NAME, station ? station : "My Radio");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void omnia_radio_get_custom(char *url, size_t url_cap, char *station, size_t station_cap)
{
    if (url && url_cap) url[0] = '\0';
    if (station && station_cap) station[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(RADIO_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    if (url && url_cap) (void)nvs_get_str(h, RADIO_NVS_URL, url, &url_cap);
    if (station && station_cap) (void)nvs_get_str(h, RADIO_NVS_NAME, station, &station_cap);
    nvs_close(h);
}

/* Последняя запущенная станция (Этап 2.1): пишется на каждый Play, читается
 * задачей автозапуска при подаче питания. Ошибки NVS не фатальны — просто
 * остаётся пустая строка (возобновления не будет). */
static void radio_save_last_station(const char *url, const char *name)
{
    if (!url || !*url) return;
    nvs_handle_t h;
    if (nvs_open(RADIO_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    esp_err_t err = nvs_set_str(h, RADIO_NVS_LAST_URL, url);
    if (err == ESP_OK)
        err = nvs_set_str(h, RADIO_NVS_LAST_NAME, name && *name ? name : "Internet Radio");
    if (err == ESP_OK) (void)nvs_commit(h);
    nvs_close(h);
}

void omnia_radio_get_last(char *url, size_t url_cap, char *station, size_t station_cap)
{
    if (url && url_cap) url[0] = '\0';
    if (station && station_cap) station[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(RADIO_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    if (url && url_cap) (void)nvs_get_str(h, RADIO_NVS_LAST_URL, url, &url_cap);
    if (station && station_cap) (void)nvs_get_str(h, RADIO_NVS_LAST_NAME, station, &station_cap);
    nvs_close(h);
    /* Битая/чужая запись без схемы — не автозапуск, а ошибка в логе позже:
     * валидацию URL делает omnia_radio_play(). */
}
