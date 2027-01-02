/* DLNA DMR «OMNIA V-CORE» — ESP-часть (раздел 5.4a). См. omnia_dlna.h. */

#include "omnia_dlna.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "omnia_esp32.h"
#include "omnia_lufs.h"
#include "omnia_protocol.h"
#include "omnia_radio.h"
#include "omnia_station_id.h"
#include "omnia_web.h"
#include "omnia_web_api.h"
#include "omnia_ws.h"

#define DLNA_TAG          "omnia_dlna"
#define DLNA_NVS_NS       "dlna_cfg"
#define DLNA_SSDP_PORT    1900
#define DLNA_SSDP_GROUP   "239.255.255.250"
#define DLNA_UUID_FMT     "4f6d6e69-6100-4000-8000-%02x%02x%02x%02x%02x%02x"
#define DLNA_TASK_STACK   4608
#define DLNA_TASK_PRIO    4
#define DLNA_CMD_TMO_MS   200
#define DLNA_NOTIFY_US    (300LL * 1000000LL)  /* ssdp:alive раз в 5 мин */
#define DLNA_POLL_US      (500LL * 1000LL)     /* кэш статуса раз в 0.5 с */
#define DLNA_GRACE_US     (3LL * 1000000LL)    /* старт радио не сразу виден */
#define DLNA_VOL_HOLD_US  (800LL * 1000LL)     /* окно оптимистичной громкости */

#define BIT_CFG      (1UL << 0)
#define BIT_IP_UP    (1UL << 1)
#define BIT_IP_DOWN  (1UL << 2)
#define BIT_EOF      (1UL << 3)
#define BIT_MBOX     (1UL << 4)

/* Флаги и «источник DLNA» читаются из SOAP без ожидания: короткая критическая секция. */
static portMUX_TYPE s_flag_mux = portMUX_INITIALIZER_UNLOCKED;
static omnia_dlna_flags_t s_flags;   /* под s_flag_mux */
static bool s_source_dlna;           /* под s_flag_mux */
static bool s_radio_stop_req;        /* под s_flag_mux: выбран источник DLNA — остановить радио */

static SemaphoreHandle_t s_mtx;      /* очередь и кэш статуса; SOAP берёт с таймаутом 0 */
static SemaphoreHandle_t s_life;     /* жизненный цикл задачи */
static volatile TaskHandle_t s_task; /* NULL — задача не запущена */
static bool s_running;               /* под s_life */
static bool s_inited;
static char s_uuid[40];

/* Крупные буферы — только в .ext_ram.bss (бюджет CI, раздел 5.4a.1). */
static EXT_RAM_BSS_ATTR omnia_dlna_mailbox_t s_dlna_mailbox;   /* под s_mtx */
static EXT_RAM_BSS_ATTR omnia_dlna_status_t  s_dlna_status;    /* под s_mtx */
static EXT_RAM_BSS_ATTR omnia_dlna_mailbox_t s_dlna_mbox_local; /* только задача */
static EXT_RAM_BSS_ATTR omnia_dlna_status_t  s_dlna_work;       /* только задача */
static EXT_RAM_BSS_ATTR omnia_radio_status_t s_dlna_radio;      /* только задача */
static EXT_RAM_BSS_ATTR omnia_web_radio_snapshot_t s_dlna_snap; /* только задача */
static EXT_RAM_BSS_ATTR char s_dlna_playing_uri[OMNIA_DLNA_URI_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_req_url[OMNIA_DLNA_URI_CAP];
static char s_dlna_sid[OMNIA_STATION_ID_CAP];
static EXT_RAM_BSS_ATTR char s_dlna_ssdp_rx[512];
static EXT_RAM_BSS_ATTR char s_dlna_ssdp_tx[1024];

/* Подтверждённая громкость/mute и дедлайны оптимистичного окна (под s_mtx):
 * SetVolume с телефона сразу виден в GetVolume, задача DLNA подтверждает
 * значение после ответа AT32, по истечении окна без подтверждения —
 * откат к подтверждённому (refresh_status). */
typedef struct {
    int     confirmed_volume;
    bool    confirmed_mute;
    int64_t vol_hold_until_us;   /* 0 — удержания нет */
    int64_t mute_hold_until_us;
} dlna_vol_cache_t;

static EXT_RAM_BSS_ATTR dlna_vol_cache_t s_vol_cache;

/* Состояние задачи (только задача). */
static bool    s_ip_up;
static bool    s_playing_dlna;
static bool    s_dlna_diag_logged;   /* строка диагностики формата уже напечатана */
static int64_t s_play_started_us;

/* ------------------------------------------------------------------ */
/* Служебные                                                          */
/* ------------------------------------------------------------------ */

static void read_flags(omnia_dlna_flags_t *f)
{
    portENTER_CRITICAL(&s_flag_mux);
    *f = s_flags;
    portEXIT_CRITICAL(&s_flag_mux);
}

static void notify_task(uint32_t bits)
{
    const TaskHandle_t t = s_task;
    if (t != NULL) {
        xTaskNotify(t, bits, eSetBits);
    }
}

static bool lock_mtx(TickType_t timeout)
{
    return s_mtx != NULL && xSemaphoreTake(s_mtx, timeout) == pdTRUE;
}

static void unlock_mtx(void)
{
    xSemaphoreGive(s_mtx);
}

static esp_netif_t *sta_netif(void)
{
    return esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
}

static bool sta_ip(esp_ip4_addr_t *ip)
{
    esp_netif_ip_info_t info;
    esp_netif_t *n = sta_netif();
    if (n == NULL || esp_netif_get_ip_info(n, &info) != ESP_OK || info.ip.addr == 0U) {
        return false;
    }
    *ip = info.ip;
    return true;
}

static const char *radio_state_name(omnia_radio_state_t st)
{
    switch (st) {
    case OMNIA_RADIO_CONNECTING: return "connecting";
    case OMNIA_RADIO_BUFFERING:  return "buffering";
    case OMNIA_RADIO_PLAYING:    return "playing";
    case OMNIA_RADIO_PAUSED:     return "paused";
    case OMNIA_RADIO_ERROR:      return "error";
    default:                     return "stopped";
    }
}

/* Wi-Fi: только сигналы задаче, сокеты здесь не открываются. */
static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base != IP_EVENT) return;
    if (id == IP_EVENT_STA_GOT_IP) {
        notify_task(BIT_IP_UP);
    } else if (id == IP_EVENT_STA_LOST_IP) {
        notify_task(BIT_IP_DOWN);
    }
}

/* ------------------------------------------------------------------ */
/* SSDP                                                               */
/* ------------------------------------------------------------------ */

static int open_ssdp(void)
{
    esp_ip4_addr_t ip;
    if (!sta_ip(&ip)) return -1;

    const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return -1;

    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(DLNA_SSDP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(s);
        return -1;
    }

    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(DLNA_SSDP_GROUP);
    mreq.imr_interface.s_addr = ip.addr;
    if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        close(s);
        return -1;
    }
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &ip.addr, sizeof(ip.addr));
    const int ttl = 4;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    const int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    ESP_LOGI(DLNA_TAG, "SSDP: слушаем 1900 на " IPSTR, IP2STR(&ip));
    return s;
}

static void close_ssdp(int *s)
{
    if (*s < 0) return;
    close(*s);
    *s = -1;
    ESP_LOGI(DLNA_TAG, "SSDP: сокет 1900 закрыт");
}

static void identity_location(char *loc, size_t cap)
{
    esp_ip4_addr_t ip;
    if (sta_ip(&ip)) {
        snprintf(loc, cap, "http://" IPSTR "/dlna/description.xml", IP2STR(&ip));
    } else {
        snprintf(loc, cap, "http://0.0.0.0/dlna/description.xml");
    }
}

static void send_alive(int s)
{
    char loc[64];
    identity_location(loc, sizeof(loc));
    const int n = omnia_dlna_ssdp_build_notify("ssdp:alive", s_uuid, loc,
                                               s_dlna_ssdp_tx, sizeof(s_dlna_ssdp_tx));
    if (n <= 0) return;
    struct sockaddr_in g;
    memset(&g, 0, sizeof(g));
    g.sin_family = AF_INET;
    g.sin_port = htons(DLNA_SSDP_PORT);
    g.sin_addr.s_addr = inet_addr(DLNA_SSDP_GROUP);
    sendto(s, s_dlna_ssdp_tx, (size_t)n, 0, (struct sockaddr *)&g, sizeof(g));
}

/* Неблокирующее чтение M-SEARCH и unicast-ответ отправителю. */
static void ssdp_drain(int s)
{
    for (int i = 0; i < 8; ++i) {
        struct sockaddr_in src;
        socklen_t sl = sizeof(src);
        const int n = recvfrom(s, s_dlna_ssdp_rx, sizeof(s_dlna_ssdp_rx) - 1U, 0,
                               (struct sockaddr *)&src, &sl);
        if (n <= 0) break;
        s_dlna_ssdp_rx[n] = '\0';

        char st[96];
        if (!omnia_dlna_ssdp_parse_msearch(s_dlna_ssdp_rx, st, sizeof(st))) continue;
        if (!omnia_dlna_ssdp_st_matches(st)) continue;

        char loc[64];
        identity_location(loc, sizeof(loc));
        const int m = omnia_dlna_ssdp_build_reply(st, s_uuid, loc,
                                                  s_dlna_ssdp_tx, sizeof(s_dlna_ssdp_tx));
        if (m > 0) {
            sendto(s, s_dlna_ssdp_tx, (size_t)m, 0, (struct sockaddr *)&src, sl);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Команды (только задача: радио и AT32)                              */
/* ------------------------------------------------------------------ */

static void apply_volume(int volume)
{
    const float db = omnia_dlna_volume_to_db(volume);
    omnia_cmd_volume_t v;
    v.volume_db = db;
    v.replaygain_db = omnia_lufs_replaygain_db(db, omnia_radio_lufs_trim_half_db());
    v.balance = 0.0f;
    v.ramp_ms = 40U;
    const esp_err_t err = omnia_at32_send_cmd_sync(OMNIA_CMD_SET_VOLUME, &v,
                                                   (uint16_t)sizeof(v), DLNA_CMD_TMO_MS);
    if (err == ESP_OK) {
        omnia_web_save_volume_db(db);
        if (lock_mtx(pdMS_TO_TICKS(20))) {
            s_dlna_status.volume = volume;
            s_vol_cache.confirmed_volume = volume;
            s_vol_cache.vol_hold_until_us = 0;
            unlock_mtx();
        }
    } else {
        ESP_LOGW(DLNA_TAG, "SetVolume: AT32 не ответил (%s)", esp_err_to_name(err));
    }
}

static void apply_mute(bool mute)
{
    omnia_cmd_mute_t m;
    m.ramp_ms = 25U;
    m.hard_xsmt = 0U;
    const esp_err_t err = omnia_at32_send_cmd_sync(mute ? OMNIA_CMD_MUTE : OMNIA_CMD_UNMUTE,
                                                   &m, (uint16_t)sizeof(m), DLNA_CMD_TMO_MS);
    if (err == ESP_OK && lock_mtx(pdMS_TO_TICKS(20))) {
        s_dlna_status.mute = mute;
        s_vol_cache.confirmed_mute = mute;
        s_vol_cache.mute_hold_until_us = 0;
        unlock_mtx();
    }
}

/* DLNA-трек фактически запущен: источник в UI — DLNA (автоперехват по Play
 * и обычный Play из режима DLNA). Веб-морда переключится по следующему
 * опросу /api/dlna, WS-подталкивание ускоряет обновление карточки. */
static void mark_source_dlna(void)
{
    portENTER_CRITICAL(&s_flag_mux);
    s_source_dlna = true;
    portEXIT_CRITICAL(&s_flag_mux);
    omnia_ws_notify();
}

/* Запуск DLNA-трека: конечный файл, без сохранения в last_station и избранное. */
static void start_track(const char *uri)
{
    if (omnia_radio_is_active()) {
        omnia_radio_soft_stop(300U);
    }
    omnia_radio_play_opts_t opts;
    opts.save_last = false;
    opts.finite_track = true;
    const esp_err_t err = omnia_radio_play_with_opts(uri, "DLNA", &opts);
    ESP_LOGI(DLNA_TAG, "DLNA: omnia_radio_play_with_opts -> %s", esp_err_to_name(err));
    if (err == ESP_OK) {
        s_playing_dlna = true;
        s_dlna_diag_logged = false;
        s_play_started_us = esp_timer_get_time();
        strncpy(s_dlna_playing_uri, uri, sizeof(s_dlna_playing_uri) - 1U);
        s_dlna_playing_uri[sizeof(s_dlna_playing_uri) - 1U] = '\0';
        mark_source_dlna();
    } else {
        s_playing_dlna = false;
        ESP_LOGW(DLNA_TAG, "DLNA: трек не запущен (%s)", esp_err_to_name(err));
    }
}

/* Копия текущего трека из кэша (под s_mtx) в s_dlna_work. */
static bool load_current_uri(void)
{
    if (!lock_mtx(pdMS_TO_TICKS(20))) return false;
    memcpy(&s_dlna_work, &s_dlna_status, sizeof(s_dlna_work));
    unlock_mtx();
    return s_dlna_work.uri[0] != '\0';
}

static void handle_play(const omnia_dlna_flags_t *f)
{
    bool src;
    portENTER_CRITICAL(&s_flag_mux);
    src = s_source_dlna;
    portEXIT_CRITICAL(&s_flag_mux);
    const bool allowed = omnia_dlna_play_allowed(f, src);
    ESP_LOGI(DLNA_TAG, "DLNA: play_allowed=%d (dlna_en=%d, takeover_en=%d, source_dlna=%d)",
             (int)allowed, (int)f->dlna_en, (int)f->takeover_en, (int)src);
    if (!allowed) {
        ESP_LOGI(DLNA_TAG, "Play отклонён: dlna/takeover выключены и источник не DLNA");
        return;
    }
    if (!load_current_uri()) {
        ESP_LOGW(DLNA_TAG, "DLNA: Play без URI в кэше, пропуск");
        return;
    }

    omnia_radio_get_status(&s_dlna_radio);
    if (s_playing_dlna && s_dlna_radio.state == OMNIA_RADIO_PAUSED &&
        strcmp(s_dlna_playing_uri, s_dlna_work.uri) == 0) {
        omnia_radio_set_paused(false);
        mark_source_dlna();   /* возобновлённый DLNA-трек тоже переключает UI */
        return;
    }
    start_track(s_dlna_work.uri);
}

static void drain_mailbox(const omnia_dlna_flags_t *f)
{
    if (!lock_mtx(pdMS_TO_TICKS(20))) return;
    memcpy(&s_dlna_mbox_local, &s_dlna_mailbox, sizeof(s_dlna_mbox_local));
    omnia_dlna_mailbox_init(&s_dlna_mailbox);
    unlock_mtx();

    const omnia_dlna_mailbox_t *m = &s_dlna_mbox_local;
    if (!m->has_uri && !m->has_next && !m->has_volume && !m->has_mute &&
        m->op == OMNIA_DLNA_OP_NONE) {
        return;
    }

    if (lock_mtx(pdMS_TO_TICKS(20))) {
        if (m->has_uri) {
            strncpy(s_dlna_status.uri, m->uri, sizeof(s_dlna_status.uri) - 1U);
            s_dlna_status.uri[sizeof(s_dlna_status.uri) - 1U] = '\0';
            strncpy(s_dlna_status.title, m->uri_title, sizeof(s_dlna_status.title) - 1U);
            s_dlna_status.title[sizeof(s_dlna_status.title) - 1U] = '\0';
            strncpy(s_dlna_status.artist, m->uri_artist, sizeof(s_dlna_status.artist) - 1U);
            s_dlna_status.artist[sizeof(s_dlna_status.artist) - 1U] = '\0';
        }
        if (m->has_next && f->next_en) {
            strncpy(s_dlna_status.next_uri, m->next_uri, sizeof(s_dlna_status.next_uri) - 1U);
            s_dlna_status.next_uri[sizeof(s_dlna_status.next_uri) - 1U] = '\0';
            strncpy(s_dlna_status.next_title, m->next_title,
                    sizeof(s_dlna_status.next_title) - 1U);
            s_dlna_status.next_title[sizeof(s_dlna_status.next_title) - 1U] = '\0';
            strncpy(s_dlna_status.next_artist, m->next_artist,
                    sizeof(s_dlna_status.next_artist) - 1U);
            s_dlna_status.next_artist[sizeof(s_dlna_status.next_artist) - 1U] = '\0';
            s_dlna_status.next_set = (m->next_uri[0] != '\0');   /* пустой NextURI — очистка */
        }
        unlock_mtx();
    }

    if (m->has_uri) ESP_LOGI(DLNA_TAG, "DLNA: получен URI, длина %u", (unsigned)strlen(m->uri));
    if (m->has_next) ESP_LOGI(DLNA_TAG, "DLNA: получен NextURI, длина %u", (unsigned)strlen(m->next_uri));
    if (m->has_volume && f->vol_en) apply_volume(m->volume);
    if (m->has_mute && f->vol_en) apply_mute(m->mute);

    switch (m->op) {
    case OMNIA_DLNA_OP_PLAY:
        ESP_LOGI(DLNA_TAG, "DLNA: получен Play");
        handle_play(f);
        break;
    case OMNIA_DLNA_OP_PAUSE:
        if (s_playing_dlna) (void)omnia_radio_set_paused(true);
        break;
    case OMNIA_DLNA_OP_STOP:
        if (s_playing_dlna) {
            omnia_radio_stop();
            s_playing_dlna = false;
        }
        break;
    default:
        break;
    }
}

/* Естественный EOF конечного трека: флаг потребляется здесь, а не в радио. */
static void handle_eof(const omnia_dlna_flags_t *f)
{
    const bool eof = omnia_radio_consume_natural_eof();
    if (!eof || !s_playing_dlna) return;
    s_playing_dlna = false;
    if (!f->dlna_en || !f->next_en) {
        return;   /* транспорт → STOPPED (радио уже STOPPED) */
    }
    if (!lock_mtx(pdMS_TO_TICKS(20))) return;
    const bool has_next = s_dlna_status.next_set;
    if (has_next) {
        strncpy(s_dlna_status.uri, s_dlna_status.next_uri, sizeof(s_dlna_status.uri) - 1U);
        s_dlna_status.uri[sizeof(s_dlna_status.uri) - 1U] = '\0';
        strncpy(s_dlna_status.title, s_dlna_status.next_title, sizeof(s_dlna_status.title) - 1U);
        s_dlna_status.title[sizeof(s_dlna_status.title) - 1U] = '\0';
        strncpy(s_dlna_status.artist, s_dlna_status.next_artist, sizeof(s_dlna_status.artist) - 1U);
        s_dlna_status.artist[sizeof(s_dlna_status.artist) - 1U] = '\0';
        s_dlna_status.next_set = false;
        s_dlna_status.next_uri[0] = '\0';
        s_dlna_status.next_title[0] = '\0';
        s_dlna_status.next_artist[0] = '\0';
        memcpy(&s_dlna_work, &s_dlna_status, sizeof(s_dlna_work));
    }
    unlock_mtx();
    if (has_next) {
        ESP_LOGI(DLNA_TAG, "Очередь: переход к следующему треку");
        start_track(s_dlna_work.uri);
    }
}

/* Кэш статуса для SOAP: транспорт виден только для DLNA-трека. */
static void refresh_status(void)
{
    const int64_t now = esp_timer_get_time();
    omnia_radio_get_status(&s_dlna_radio);
    omnia_radio_get_web_snapshot(&s_dlna_snap);

    /* Радио ушло на другую станцию или остановлено — DLNA-сессия закончилась. */
    if (s_playing_dlna && now - s_play_started_us > DLNA_GRACE_US) {
        bool other = !omnia_radio_is_active();
        if (!other) {
            omnia_radio_get_identity(s_dlna_req_url, sizeof(s_dlna_req_url),
                                 s_dlna_sid, sizeof(s_dlna_sid));
            other = !omnia_web_url_keys_equal(s_dlna_req_url, s_dlna_playing_uri);
        }
        if (other) s_playing_dlna = false;
    }

    if (lock_mtx(pdMS_TO_TICKS(20))) {
        s_dlna_status.transport = s_playing_dlna
            ? omnia_dlna_transport_from_radio_name(radio_state_name(s_dlna_radio.state))
            : OMNIA_DLNA_TS_STOPPED;
        /* Окно оптимистичной громкости истекло без подтверждения AT32:
         * откат снимка к подтверждённому значению. */
        if (s_vol_cache.vol_hold_until_us != 0 && now >= s_vol_cache.vol_hold_until_us) {
            s_dlna_status.volume = s_vol_cache.confirmed_volume;
            s_vol_cache.vol_hold_until_us = 0;
        }
        if (s_vol_cache.mute_hold_until_us != 0 && now >= s_vol_cache.mute_hold_until_us) {
            s_dlna_status.mute = s_vol_cache.confirmed_mute;
            s_vol_cache.mute_hold_until_us = 0;
        }
        unlock_mtx();
    }

    /* Диагностика формата ровно один раз на старт DLNA-трека: как только
     * радиодвижок принёс Content-Type или распознанный кодек (стартовый
     * sniff движок делает сам; классификация — общий parser, включая
     * URL без расширения вида /content/12345). */
    if (s_playing_dlna && !s_dlna_diag_logged) {
        const bool have_ct = s_dlna_radio.content_type[0] != '\0';
        const bool have_codec = s_dlna_radio.codec[0] != '\0';
        if (have_ct || have_codec || now - s_play_started_us > DLNA_GRACE_US) {
            const omnia_audio_format_t fmt = omnia_radio_sniff_format(
                s_dlna_radio.content_type, s_dlna_playing_uri, NULL, 0U);
            const char *fmt_name = (fmt != OMNIA_AUDIO_FMT_UNKNOWN)
                ? omnia_radio_format_name(fmt)
                : (have_codec ? s_dlna_radio.codec : omnia_radio_format_name(fmt));
            ESP_LOGI(DLNA_TAG, "DLNA track: uri=%.256s content_type=%s format=%s",
                     s_dlna_playing_uri,
                     have_ct ? s_dlna_radio.content_type : "-", fmt_name);
            if (fmt == OMNIA_AUDIO_FMT_ALAC) {
                ESP_LOGW(DLNA_TAG,
                         "DLNA track: кодек ALAC (Apple Lossless) не поддерживается, "
                         "воспроизведение может не начаться: uri=%.128s",
                         s_dlna_playing_uri);
            }
            s_dlna_diag_logged = true;
        }
    }
}

/* Выход из задачи только если DLNA всё ещё выключен (под s_life). */
static bool try_exit(void)
{
    if (xSemaphoreTake(s_life, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    omnia_dlna_flags_t f;
    read_flags(&f);
    bool exiting = false;
    if (!f.dlna_en) {
        s_running = false;
        s_task = NULL;
        exiting = true;
    }
    xSemaphoreGive(s_life);
    return exiting;
}

static void dlna_task(void *arg)
{
    (void)arg;
    int sock = -1;
    int64_t next_notify = 0;
    int64_t next_poll = 0;
    esp_ip4_addr_t ip;
    s_ip_up = sta_ip(&ip);

    for (;;) {
        uint32_t bits = 0U;
        xTaskNotifyWait(0U, UINT32_MAX, &bits, pdMS_TO_TICKS(50));

        omnia_dlna_flags_t f;
        read_flags(&f);
        if (!f.dlna_en) {
            if (try_exit()) break;
            continue;
        }

        if (bits & BIT_IP_UP) {
            s_ip_up = true;
            close_ssdp(&sock);            /* переподписка на новом адресе */
        }
        if (bits & BIT_IP_DOWN) {
            s_ip_up = false;
            close_ssdp(&sock);
        }

        if (sock < 0 && s_ip_up) {
            sock = open_ssdp();
            if (sock >= 0) {
                send_alive(sock);
                next_notify = esp_timer_get_time() + DLNA_NOTIFY_US;
            }
        }
        if (sock >= 0) {
            ssdp_drain(sock);
            if (esp_timer_get_time() >= next_notify) {
                send_alive(sock);
                next_notify = esp_timer_get_time() + DLNA_NOTIFY_US;
            }
        }

        if (bits & BIT_CFG) {
            bool stop_req;
            portENTER_CRITICAL(&s_flag_mux);
            stop_req = s_radio_stop_req;
            s_radio_stop_req = false;
            portEXIT_CRITICAL(&s_flag_mux);
            /* Веб-радио играет, а DLNA-трек — нет: мягко глушим радио (~60 мс). */
            if (stop_req && omnia_dlna_source_active() && !s_playing_dlna && omnia_radio_is_active()) {
                ESP_LOGI(DLNA_TAG, "DLNA: выбран источник DLNA, мягкая остановка веб-радио");
                omnia_radio_soft_stop(60U);
            }
        }

        if (bits & BIT_EOF) handle_eof(&f);
        drain_mailbox(&f);

        if (bits & BIT_CFG) {
            /* Источник сменился на радио — DLNA-трек останавливается. */
            if (!omnia_dlna_source_active() && s_playing_dlna) {
                omnia_radio_stop();
                s_playing_dlna = false;
            }
        }

        if (esp_timer_get_time() >= next_poll) {
            refresh_status();
            next_poll = esp_timer_get_time() + DLNA_POLL_US;
        }
    }

    close_ssdp(&sock);
    if (s_playing_dlna) {
        omnia_radio_stop();
        s_playing_dlna = false;
    }
    vTaskDelete(NULL);
}

static esp_err_t ensure_task(void)
{
    if (s_life == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_life, pdMS_TO_TICKS(500)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_OK;
    if (!s_running) {
        TaskHandle_t h = NULL;
        if (xTaskCreate(dlna_task, "dlna", DLNA_TASK_STACK, NULL, DLNA_TASK_PRIO, &h) == pdPASS) {
            s_running = true;
            s_task = h;
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreGive(s_life);
    return err;
}

/* ------------------------------------------------------------------ */
/* Публичный API                                                      */
/* ------------------------------------------------------------------ */

esp_err_t omnia_dlna_init(void)
{
    if (s_inited) return ESP_OK;
    s_mtx = xSemaphoreCreateMutex();
    s_life = xSemaphoreCreateMutex();
    if (s_mtx == NULL || s_life == NULL) return ESP_ERR_NO_MEM;

    omnia_dlna_mailbox_init(&s_dlna_mailbox);
    memset(&s_dlna_status, 0, sizeof(s_dlna_status));
    memset(&s_vol_cache, 0, sizeof(s_vol_cache));   /* подтверждённые 0/false */

    omnia_dlna_flags_t f = { false, false, false, false };
    nvs_handle_t h;
    if (nvs_open(DLNA_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        static const char *const keys[] = { "dlna_en", "next_en", "takeover_en", "vol_en" };
        for (size_t i = 0U; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            uint8_t v = 0U;
            if (nvs_get_u8(h, keys[i], &v) == ESP_OK) {
                omnia_dlna_flag_set_by_key(&f, keys[i], v != 0U);
            }
        }
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_flag_mux);
    s_flags = f;
    portEXIT_CRITICAL(&s_flag_mux);

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_uuid, sizeof(s_uuid), DLNA_UUID_FMT,
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    esp_err_t err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_ip_event, NULL, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                                  on_ip_event, NULL, NULL);
    }
    if (err != ESP_OK) return err;

    s_inited = true;
    ESP_LOGI(DLNA_TAG, "DLNA: dlna_en=%d next_en=%d takeover_en=%d vol_en=%d",
             f.dlna_en, f.next_en, f.takeover_en, f.vol_en);
    if (f.dlna_en) return ensure_task();
    return ESP_OK;
}

void omnia_dlna_get_flags(omnia_dlna_flags_t *out)
{
    if (out) read_flags(out);
}

esp_err_t omnia_dlna_set_flag(const char *key, bool on)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    omnia_dlna_flags_t f;
    read_flags(&f);
    if (!omnia_dlna_flag_set_by_key(&f, key, on)) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(DLNA_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, key, on ? 1U : 0U);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return err;

    portENTER_CRITICAL(&s_flag_mux);
    s_flags = f;
    if (!f.dlna_en) s_source_dlna = false;
    portEXIT_CRITICAL(&s_flag_mux);

    if (f.dlna_en) {
        err = ensure_task();
        if (err != ESP_OK) return err;
    }
    notify_task(BIT_CFG);
    ESP_LOGI(DLNA_TAG, "DLNA: %s=%d", key, on ? 1 : 0);
    return ESP_OK;
}

bool omnia_dlna_source_active(void)
{
    bool v;
    portENTER_CRITICAL(&s_flag_mux);
    v = s_source_dlna;
    portEXIT_CRITICAL(&s_flag_mux);
    return v;
}

esp_err_t omnia_dlna_set_source_active(bool on)
{
    omnia_dlna_flags_t f;
    read_flags(&f);
    if (on && !f.dlna_en) return ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&s_flag_mux);
    /* Повторный выбор уже активного DLNA — безздействие: запрос мягкой
     * остановки радио взводим только на переходе false→true, иначе клик
     * по DLNA при играющем DLNA-треке мог бы остановить сам трек. */
    if (on && !s_source_dlna) s_radio_stop_req = true;
    s_source_dlna = on;
    portEXIT_CRITICAL(&s_flag_mux);
    notify_task(BIT_CFG);
    return ESP_OK;
}

void omnia_dlna_get_identity(char *uuid, size_t uuid_cap, char *ip, size_t ip_cap)
{
    if (uuid && uuid_cap > 0U) snprintf(uuid, uuid_cap, "%s", s_uuid);
    esp_ip4_addr_t addr;
    if (ip && ip_cap > 0U) {
        if (sta_ip(&addr)) {
            snprintf(ip, ip_cap, IPSTR, IP2STR(&addr));
        } else {
            snprintf(ip, ip_cap, "0.0.0.0");
        }
    }
}

void omnia_dlna_notify_natural_eof(void)
{
    notify_task(BIT_EOF);
}

bool omnia_dlna_post_uri_meta(const char *uri, const char *title,
                              const char *artist, bool next)
{
    if (!lock_mtx(0)) return false;
    const bool ok = omnia_dlna_mailbox_set_uri_meta(&s_dlna_mailbox, uri, title,
                                                    artist, next);
    unlock_mtx();
    if (ok) notify_task(BIT_MBOX);
    return ok;
}

bool omnia_dlna_post_uri(const char *uri, const char *title, bool next)
{
    return omnia_dlna_post_uri_meta(uri, title, NULL, next);
}

bool omnia_dlna_post_op(omnia_dlna_op_t op)
{
    if (!lock_mtx(0)) return false;
    omnia_dlna_mailbox_set_op(&s_dlna_mailbox, op);
    unlock_mtx();
    notify_task(BIT_MBOX);
    return true;
}

bool omnia_dlna_post_volume(int volume)
{
    if (!lock_mtx(0)) return false;
    omnia_dlna_mailbox_set_volume(&s_dlna_mailbox, volume);
    unlock_mtx();
    notify_task(BIT_MBOX);
    return true;
}

bool omnia_dlna_post_mute(bool mute)
{
    if (!lock_mtx(0)) return false;
    omnia_dlna_mailbox_set_mute(&s_dlna_mailbox, mute);
    unlock_mtx();
    notify_task(BIT_MBOX);
    return true;
}

bool omnia_dlna_optimistic_volume(int volume)
{
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    if (!lock_mtx(0)) return false;
    s_dlna_status.volume = volume;
    s_vol_cache.vol_hold_until_us = esp_timer_get_time() + DLNA_VOL_HOLD_US;
    unlock_mtx();
    return true;
}

bool omnia_dlna_optimistic_mute(bool mute)
{
    if (!lock_mtx(0)) return false;
    s_dlna_status.mute = mute;
    s_vol_cache.mute_hold_until_us = esp_timer_get_time() + DLNA_VOL_HOLD_US;
    unlock_mtx();
    return true;
}

bool omnia_dlna_status_copy(omnia_dlna_status_t *out)
{
    if (!out) return false;
    /* Публикуем только целый снимок под s_mtx. При busy не трогаем out:
     * SOAP-обработчик может ответить своей предыдущей копией без ожидания. */
    if (!lock_mtx(0)) return false;
    memcpy(out, &s_dlna_status, sizeof(*out));
    unlock_mtx();
    return true;
}
