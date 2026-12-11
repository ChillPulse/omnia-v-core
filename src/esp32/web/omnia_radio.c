/* Minimal Internet radio pipeline: HTTP(S) -> ICY/M3U/PLS -> MP3 -> PSRAM PCM ring -> I2S. */
#include "omnia_radio.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "omnia_protocol.h"
#define MINIMP3_IMPLEMENTATION
#include "../third_party/minimp3.h"

static const char *TAG = "omnia_radio";
#define RADIO_COMPRESSED_WORK_BYTES (64U * 1024U)
#define RADIO_HTTP_CHUNK_BYTES     2048
#define RADIO_TASK_STACK_BYTES     20480U
#define RADIO_NVS_NS               "radio_cfg"
#define RADIO_NVS_URL              "user_url"
#define RADIO_NVS_NAME             "user_name"

typedef enum { RADIO_CMD_PLAY, RADIO_CMD_STOP } radio_cmd_kind_t;
typedef struct { radio_cmd_kind_t kind; char url[384]; char station[96]; } radio_cmd_t;

static omnia_static_pools_t *s_pools;
static QueueHandle_t s_queue;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static omnia_radio_status_t s_state;
static volatile bool s_paused;
static volatile bool s_stop_requested;
static bool s_pause_muted;
static char *s_decode_buffer;
static size_t s_decode_capacity;
static int32_t *s_pcm_block;
static mp3dec_t s_mp3;
/* Keep a full MP3 frame out of the radio task stack: HTTPS parsing and decode
 * share this task while esp_http_client_perform() dispatches data callbacks. */
static int16_t s_decoded[MINIMP3_MAX_SAMPLES_PER_FRAME];
static uint8_t s_playlist[4096];
static size_t s_playlist_len;
static size_t s_compressed_len;
static bool s_playlist_mode;
static bool s_audio_mode;
static uint32_t s_icy_interval;
static uint32_t s_icy_audio_left;
static uint32_t s_icy_meta_left;
static bool s_icy_length_next;
static char s_icy_meta[1024];
static size_t s_icy_meta_len;
static char s_content_type[64];
static char s_icy_name[96];
static uint32_t s_fs_hz = 48000U;


static const char *find_ci(const char *text, const char *needle)
{
    if (!text || !needle || !*needle) return text;
    for (const char *p = text; *p; ++p) {
        size_t i = 0U;
        while (needle[i] && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (needle[i] == '\0') return p;
    }
    return NULL;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (cap == 0U) return;
    if (!src) src = "";
    snprintf(dst, cap, "%s", src);
}

static bool radio_active(void)
{
    return !s_stop_requested;
}

static bool has_suffix_ci(const char *text, const char *suffix)
{
    const size_t n = strlen(text), m = strlen(suffix);
    if (n < m) return false;
    for (size_t i = 0; i < m; ++i)
        if (tolower((unsigned char)text[n - m + i]) != tolower((unsigned char)suffix[i])) return false;
    return true;
}

static void set_state(omnia_radio_state_t state, const char *error)
{
    portENTER_CRITICAL(&s_state_mux);
    s_state.state = state;
    copy_text(s_state.error, sizeof(s_state.error), error);
    portEXIT_CRITICAL(&s_state_mux);
}

static void update_title(const char *title)
{
    while (*title == ' ' || *title == '\'' || *title == '"') ++title;
    char clean[sizeof(s_state.title)];
    size_t n = 0;
    while (title[n] && title[n] != '\'' && title[n] != '"' && n + 1U < sizeof(clean)) {
        const unsigned char c = (unsigned char)title[n];
        clean[n] = (c >= 0x20U || c >= 0x80U) ? (char)c : ' ';
        ++n;
    }
    clean[n] = '\0';
    if (n == 0U) return;
    portENTER_CRITICAL(&s_state_mux);
    copy_text(s_state.title, sizeof(s_state.title), clean);
    portEXIT_CRITICAL(&s_state_mux);
}

static void parse_icy_title(void)
{
    const char *p = find_ci(s_icy_meta, "StreamTitle=");
    if (!p) return;
    p += strlen("StreamTitle=");
    update_title(p);
}

static esp_err_t set_audio_rate(uint32_t hz)
{
    if (hz != 44100U && hz != 48000U) return ESP_ERR_NOT_SUPPORTED;

    /* Reconcile against the actual DSP status first (the web UI may have changed Fs). */
    omnia_at32_status_t before = {0};
    omnia_at32_get_latest_status(&before);
    if (before.sample_rate_hz == 44100U || before.sample_rate_hz == 48000U)
        s_fs_hz = before.sample_rate_hz;
    if (hz == s_fs_hz) return omnia_audio_set_sample_rate(hz);

    /* Change the DSP clock only at a quiet boundary; leave a settling window in I2S. */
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

static void write_decoded_pcm(const int16_t *pcm, int samples, int channels, uint32_t hz)
{
    if (!pcm || !s_pcm_block || samples <= 0 ||
        samples > 1152 || (channels != 1 && channels != 2) || !radio_active()) return;
    if (hz != 44100U && hz != 48000U) {
        set_state(OMNIA_RADIO_ERROR, "поток MP3 не 44.1/48 кГц");
        s_stop_requested = true;
        return;
    }
    if (hz != s_fs_hz && set_audio_rate(hz) != ESP_OK) {
        set_state(OMNIA_RADIO_ERROR, "AT32 не принял смену Fs");
        s_stop_requested = true;
        return;
    }
    if (s_paused) return;
    for (int i = 0; i < samples; ++i) {
        const int16_t l = pcm[i * channels];
        const int16_t r = (channels == 1) ? l : pcm[i * channels + 1];
        s_pcm_block[i * 2] = (int32_t)l * 65536;
        s_pcm_block[i * 2 + 1] = (int32_t)r * 65536;
    }
    int offset = 0;
    while (offset < samples && radio_active()) {
        const size_t written = omnia_audio_pcm_write(&s_pcm_block[offset * 2], (size_t)(samples - offset));
        offset += (int)written;
        if (offset < samples) vTaskDelay(pdMS_TO_TICKS(3));
    }
}

static void decode_available(void)
{
    if (!s_decode_buffer || s_decode_capacity < RADIO_HTTP_CHUNK_BYTES ||
        s_compressed_len > s_decode_capacity) {
        set_state(OMNIA_RADIO_ERROR, "MP3 ring buffer is not initialized");
        s_stop_requested = true;
        return;
    }
    size_t used = 0U;
    while (used < s_compressed_len && radio_active()) {
        mp3dec_frame_info_t info;
        const int samples = mp3dec_decode_frame(&s_mp3,
            (const uint8_t *)s_decode_buffer + used, (int)(s_compressed_len - used),
            s_decoded, &info);
        if (info.frame_bytes <= 0) break;
        if (samples > 0) write_decoded_pcm(s_decoded, samples, info.channels, (uint32_t)info.hz);
        used += (size_t)info.frame_bytes;
    }
    if (used > 0U) {
        memmove(s_decode_buffer, s_decode_buffer + used, s_compressed_len - used);
        s_compressed_len -= used;
    }
    if (s_compressed_len > s_decode_capacity - RADIO_HTTP_CHUNK_BYTES) {
        /* Corrupt/no-sync stream: discard to the next possible MPEG sync area. */
        memmove(s_decode_buffer, s_decode_buffer + s_compressed_len - 4U, 4U);
        s_compressed_len = 4U;
    }
}

static void audio_bytes(const uint8_t *data, size_t len)
{
    if (!s_audio_mode || len == 0U) return;
    if (!data || !s_decode_buffer || s_decode_capacity < RADIO_HTTP_CHUNK_BYTES ||
        s_compressed_len > s_decode_capacity) {
        set_state(OMNIA_RADIO_ERROR, "radio input buffer is not initialized");
        s_stop_requested = true;
        return;
    }
    size_t i = 0U;
    while (i < len && radio_active()) {
        if (s_icy_interval > 0U) {
            if (s_icy_length_next) {
                s_icy_meta_left = (uint32_t)data[i++] * 16U;
                s_icy_meta_len = 0U;
                s_icy_length_next = false;
                if (s_icy_meta_left == 0U) s_icy_audio_left = s_icy_interval;
                continue;
            }
            if (s_icy_meta_left > 0U) {
                const uint8_t c = data[i++];
                if (s_icy_meta_len + 1U < sizeof(s_icy_meta)) s_icy_meta[s_icy_meta_len++] = (char)c;
                if (--s_icy_meta_left == 0U) {
                    s_icy_meta[s_icy_meta_len] = '\0';
                    parse_icy_title();
                    s_icy_audio_left = s_icy_interval;
                }
                continue;
            }
        }
        size_t take = len - i;
        if (s_icy_interval > 0U && take > s_icy_audio_left) take = s_icy_audio_left;
        if (take > s_decode_capacity - s_compressed_len) take = s_decode_capacity - s_compressed_len;
        if (take == 0U) { decode_available(); continue; }
        memcpy(s_decode_buffer + s_compressed_len, data + i, take);
        s_compressed_len += take;
        i += take;
        if (s_icy_interval > 0U) {
            s_icy_audio_left -= (uint32_t)take;
            if (s_icy_audio_left == 0U) s_icy_length_next = true;
        }
        decode_available();
    }
}

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    if (!evt) {
        ESP_LOGE(TAG, "HTTP client delivered a null event");
        return ESP_ERR_INVALID_ARG;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA &&
        (evt->data_len < 0 || (evt->data_len > 0 && !evt->data))) {
        ESP_LOGE(TAG, "HTTP client delivered invalid data event (len=%d)", evt->data_len);
        return ESP_ERR_INVALID_ARG;
    }
    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (evt->header_key && evt->header_value) {
            if (strcasecmp(evt->header_key, "icy-metaint") == 0) {
                s_icy_interval = (uint32_t)strtoul(evt->header_value, NULL, 10);
                s_icy_audio_left = s_icy_interval;
            } else if (strcasecmp(evt->header_key, "icy-name") == 0) {
                copy_text(s_icy_name, sizeof(s_icy_name), evt->header_value);
                portENTER_CRITICAL(&s_state_mux);
                copy_text(s_state.station, sizeof(s_state.station), s_icy_name);
                portEXIT_CRITICAL(&s_state_mux);
            } else if (strcasecmp(evt->header_key, "Content-Type") == 0) {
                copy_text(s_content_type, sizeof(s_content_type), evt->header_value);
                if (find_ci(s_content_type, "mpegurl") || find_ci(s_content_type, "scpls") ||
                    find_ci(s_content_type, "application/pls+xml") || find_ci(s_content_type, "text/plain")) {
                    s_playlist_mode = true;
                    s_audio_mode = false;
                } else if (find_ci(s_content_type, "audio/") ||
                           find_ci(s_content_type, "application/octet-stream")) {
                    s_playlist_mode = false; /* final redirect may have reached the MP3 stream */
                    s_audio_mode = true;
                }
            }
        }
        break;
    case HTTP_EVENT_ON_DATA:
        if (!radio_active()) return ESP_FAIL;
        if (s_playlist_mode || !s_audio_mode) {
            if (s_playlist_len >= sizeof(s_playlist)) return ESP_ERR_INVALID_SIZE;
            size_t n = (size_t)evt->data_len;
            if (n > sizeof(s_playlist) - 1U - s_playlist_len) n = sizeof(s_playlist) - 1U - s_playlist_len;
            if (n > 0U) memcpy(s_playlist + s_playlist_len, evt->data, n);
            s_playlist_len += n;
            s_playlist[s_playlist_len] = '\0';
        } else {
            if (!s_paused) set_state(OMNIA_RADIO_PLAYING, "");
            audio_bytes((const uint8_t *)evt->data, (size_t)evt->data_len);
        }
        break;
    case HTTP_EVENT_ON_FINISH:
        decode_available();
        break;
    default:
        break;
    }
    return ESP_OK;
}

static bool extract_playlist_url(const char *body, char *out, size_t cap)
{
    const char *p = body;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == '#' || *p == '[')) {
            if (*p == '#') { while (*p && *p != '\n') ++p; }
            else ++p;
        }
        if (!*p) break;
        if (strncasecmp(p, "File1=", 6U) == 0) p += 6;
        if (strncasecmp(p, "File", 4U) == 0) { while (*p && *p != '\n') ++p; continue; }
        const char *end = p;
        while (*end && *end != '\r' && *end != '\n' && *end != ' ' && *end != '\t') ++end;
        const size_t n = (size_t)(end - p);
        if (n > 7U && (strncasecmp(p, "http://", 7U) == 0 || strncasecmp(p, "https://", 8U) == 0) && n < cap) {
            memcpy(out, p, n); out[n] = '\0'; return true;
        }
        p = end;
        while (*p && *p != '\n') ++p;
    }
    return false;
}

static void store_error(const char *message)
{
    set_state(OMNIA_RADIO_ERROR, message);
    ESP_LOGW(TAG, "%s", message);
}

static void run_station(const radio_cmd_t *cmd)
{
    if (!cmd || !s_queue || !s_decode_buffer || !s_pcm_block ||
        s_decode_capacity < RADIO_HTTP_CHUNK_BYTES) {
        store_error("радио не инициализировано");
        return;
    }
    char url[sizeof(cmd->url)];
    char station[sizeof(cmd->station)];
    copy_text(url, sizeof(url), cmd->url);
    copy_text(station, sizeof(station), cmd->station);

    for (int playlist_depth = 0; playlist_depth < 3 && radio_active(); ++playlist_depth) {
        s_playlist_len = 0U;
        s_compressed_len = 0U;
        s_playlist_mode = has_suffix_ci(url, ".m3u") || has_suffix_ci(url, ".m3u8") || has_suffix_ci(url, ".pls");
        s_audio_mode = !s_playlist_mode;
        s_icy_interval = 0U;
        s_icy_audio_left = 0U;
        s_icy_length_next = false;
        s_icy_meta_len = 0U;
        s_content_type[0] = '\0';
        s_icy_name[0] = '\0';
        s_playlist[0] = '\0';
        s_playlist_len = 0U;
        s_playlist_len = 0U;
        mp3dec_init(&s_mp3);

        esp_http_client_config_t config = {
            .url = url,
            .event_handler = http_event,
            .user_data = NULL,
            .timeout_ms = 5000,
            .buffer_size = 8192,
            .buffer_size_tx = 512,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .user_agent = "OMNIA-Streamer/2.0",
            .disable_auto_redirect = false,
            .max_redirection_count = 6,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) { store_error("не удалось открыть HTTP-клиент"); return; }
        (void)esp_http_client_set_header(client, "Icy-MetaData", "1");
        (void)esp_http_client_set_header(client, "Accept", "audio/mpeg,audio/x-mpegurl,audio/scpls,*/*");
        set_state(OMNIA_RADIO_CONNECTING, "");
        const esp_err_t err = esp_http_client_perform(client);
        const int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
        if (!radio_active()) return;
        if (err != ESP_OK || status < 200 || status >= 300) {
            store_error(err == ESP_OK ? "радиостанция вернула HTTP ошибку" : "сетевая ошибка потока");
            return;
        }
        if (s_playlist_mode || (!s_audio_mode && s_playlist_len > 0U)) {
            char next[384];
            s_playlist[s_playlist_len] = '\0';
            if (!extract_playlist_url((const char *)s_playlist, next, sizeof(next))) {
                store_error("в плейлисте нет URL потока"); return;
            }
            copy_text(url, sizeof(url), next);
            continue;
        }
        portENTER_CRITICAL(&s_state_mux);
        copy_text(s_state.station, sizeof(s_state.station), s_icy_name[0] ? s_icy_name : station);
        portEXIT_CRITICAL(&s_state_mux);
        return; /* live response normally ends only on Stop/network error */
    }
    if (radio_active()) store_error("слишком много уровней плейлиста");
}

static void radio_task(void *arg)
{
    (void)arg;
    radio_cmd_t cmd;
    while (1) {
        if (xQueueReceive(s_queue, &cmd, portMAX_DELAY) != pdTRUE) continue;
        if (cmd.kind == RADIO_CMD_STOP) {
            s_stop_requested = true;
            s_paused = false;
            s_pause_muted = false;
            omnia_audio_pcm_clear();
            set_state(OMNIA_RADIO_STOPPED, "");
            continue;
        }
        s_stop_requested = false;
        s_paused = false;
        portENTER_CRITICAL(&s_state_mux);
        copy_text(s_state.url, sizeof(s_state.url), cmd.url);
        copy_text(s_state.station, sizeof(s_state.station), cmd.station);
        s_state.title[0] = '\0';
        portEXIT_CRITICAL(&s_state_mux);
        run_station(&cmd);
    }
}

esp_err_t omnia_radio_init(omnia_static_pools_t *pools)
{
    if (!pools || !pools->compressed_ring || !pools->pcm_ring ||
        pools->compressed_size < 8192U || pools->pcm_size < 2U * sizeof(int32_t)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_queue) return s_pools == pools ? ESP_OK : ESP_ERR_INVALID_STATE;

    const size_t decode_capacity = pools->compressed_size < RADIO_COMPRESSED_WORK_BYTES
        ? pools->compressed_size : RADIO_COMPRESSED_WORK_BYTES;
    if (decode_capacity < 8192U) return ESP_ERR_NO_MEM;

    int32_t *pcm_block = heap_caps_malloc(1152U * 2U * sizeof(int32_t),
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!pcm_block) return ESP_ERR_NO_MEM;
    QueueHandle_t queue = xQueueCreate(1U, sizeof(radio_cmd_t));
    if (!queue) {
        heap_caps_free(pcm_block);
        return ESP_ERR_NO_MEM;
    }

    /* Publish all worker dependencies before making the task runnable. */
    s_pools = pools;
    s_decode_buffer = (char *)pools->compressed_ring;
    s_decode_capacity = decode_capacity;
    s_pcm_block = pcm_block;
    s_queue = queue;
    memset(&s_state, 0, sizeof(s_state));
    s_state.state = OMNIA_RADIO_STOPPED;
    /* HTTPS TLS plus the synchronous MP3 data callback needs a generous stack. */
    if (xTaskCreate(radio_task, "omnia_radio", RADIO_TASK_STACK_BYTES, NULL, 6U, NULL) != pdPASS) {
        s_queue = NULL;
        s_pcm_block = NULL;
        s_decode_buffer = NULL;
        s_decode_capacity = 0U;
        s_pools = NULL;
        vQueueDelete(queue);
        heap_caps_free(pcm_block);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "MP3 Internet radio worker initialized; compressed buffer is in PSRAM");
    return ESP_OK;
}

esp_err_t omnia_radio_play(const char *url, const char *station)
{
    if (!s_queue || !s_decode_buffer || !s_pcm_block || !url) return ESP_ERR_INVALID_STATE;
    if (strncasecmp(url, "http://", 7U) != 0 && strncasecmp(url, "https://", 8U) != 0) return ESP_ERR_INVALID_ARG;
    if (strlen(url) >= sizeof(((radio_cmd_t *)0)->url)) return ESP_ERR_INVALID_SIZE;
    radio_cmd_t cmd = { .kind = RADIO_CMD_PLAY };
    copy_text(cmd.url, sizeof(cmd.url), url);
    copy_text(cmd.station, sizeof(cmd.station), station && *station ? station : url);
    if (s_pause_muted) {
        const omnia_cmd_mute_t unmute = { .ramp_ms = 50U, .hard_xsmt = 0U };
        (void)omnia_at32_send_cmd_sync(OMNIA_CMD_UNMUTE, &unmute, sizeof(unmute), 400U);
    }
    s_stop_requested = true;
    s_paused = false;
    s_pause_muted = false;
    omnia_audio_pcm_clear();
    portENTER_CRITICAL(&s_state_mux);
    s_state.state = OMNIA_RADIO_CONNECTING;
    s_state.error[0] = '\0';
    s_state.title[0] = '\0';
    copy_text(s_state.url, sizeof(s_state.url), cmd.url);
    copy_text(s_state.station, sizeof(s_state.station), cmd.station);
    portEXIT_CRITICAL(&s_state_mux);
    (void)xQueueOverwrite(s_queue, &cmd);
    return ESP_OK;
}

esp_err_t omnia_radio_set_paused(bool paused)
{
    if (!s_queue) return ESP_ERR_INVALID_STATE;
    omnia_radio_status_t current;
    omnia_radio_get_status(&current);
    if (current.state == OMNIA_RADIO_STOPPED || current.state == OMNIA_RADIO_ERROR) return ESP_ERR_INVALID_STATE;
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
    if (!s_queue) return;
    s_stop_requested = true;
    s_paused = false;
    omnia_audio_pcm_clear();
    set_state(OMNIA_RADIO_STOPPED, "");
    radio_cmd_t cmd = { .kind = RADIO_CMD_STOP };
    (void)xQueueOverwrite(s_queue, &cmd);
}

void omnia_radio_get_status(omnia_radio_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_state_mux);
    *out = s_state;
    if (s_paused) out->state = OMNIA_RADIO_PAUSED;
    portEXIT_CRITICAL(&s_state_mux);
}

esp_err_t omnia_radio_save_custom(const char *url, const char *station)
{
    if (!url || (strncasecmp(url, "http://", 7U) != 0 && strncasecmp(url, "https://", 8U) != 0) ||
        strlen(url) >= 384U || (station && strlen(station) >= 96U)) return ESP_ERR_INVALID_ARG;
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
