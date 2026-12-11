/**
 * @file    omnia_web_api.c
 * @brief   Разбор JSON и валидация команд Web-API. Без ESP-IDF: собирается на хосте.
 */

#include "omnia_web_api.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 *  Коды ошибок
 * ========================================================================== */

int omnia_web_http_status(omnia_web_err_t err)
{
    switch (err) {
    case OMNIA_WEB_OK:              return 200;
    case OMNIA_WEB_ERR_SYNTAX:      return 400;
    case OMNIA_WEB_ERR_RANGE:       return 422;
    case OMNIA_WEB_ERR_NOT_MUTED:   return 409;
    case OMNIA_WEB_ERR_UNSUPPORTED: return 501;
    case OMNIA_WEB_ERR_TIMEOUT:     return 504;
    case OMNIA_WEB_ERR_AT32:        return 502;
    }
    return 500;
}

const char *omnia_web_err_name(omnia_web_err_t err)
{
    switch (err) {
    case OMNIA_WEB_OK:              return "OK";
    case OMNIA_WEB_ERR_SYNTAX:      return "BAD_JSON";
    case OMNIA_WEB_ERR_RANGE:       return "OUT_OF_RANGE";
    case OMNIA_WEB_ERR_NOT_MUTED:   return "NOT_MUTED";
    case OMNIA_WEB_ERR_UNSUPPORTED: return "UNSUPPORTED";
    case OMNIA_WEB_ERR_TIMEOUT:     return "AT32_TIMEOUT";
    case OMNIA_WEB_ERR_AT32:        return "AT32_REJECTED";
    }
    return "UNKNOWN";
}

omnia_web_err_t omnia_web_err_from_protocol(uint8_t status_code)
{
    switch (status_code) {
    case OMNIA_STATUS_OK:            return OMNIA_WEB_OK;
    case OMNIA_STATUS_ERR_INVALID_ARG: return OMNIA_WEB_ERR_RANGE;
    case OMNIA_STATUS_ERR_NOT_MUTED:   return OMNIA_WEB_ERR_NOT_MUTED;
    case OMNIA_STATUS_ERR_UNSUPPORTED: return OMNIA_WEB_ERR_UNSUPPORTED;
    default:                           return OMNIA_WEB_ERR_AT32;
    }
}

/* Значения esp_err_t из ESP-IDF. Дублируем числа, чтобы файл не зависел от IDF;
 * в web-слое есть статическая проверка соответствия. */
#define OMNIA_ESP_OK           0
#define OMNIA_ESP_ERR_TIMEOUT  0x107
#define OMNIA_ESP_ERR_NOT_SUPPORTED 0x106

omnia_web_err_t omnia_web_err_from_esp(int esp_err)
{
    if (esp_err == OMNIA_ESP_OK) return OMNIA_WEB_OK;
    if (esp_err == OMNIA_ESP_ERR_TIMEOUT) return OMNIA_WEB_ERR_TIMEOUT;
    if (esp_err == OMNIA_ESP_ERR_NOT_SUPPORTED) return OMNIA_WEB_ERR_UNSUPPORTED;
    return OMNIA_WEB_ERR_AT32;
}

/* ==========================================================================
 *  Плоский JSON
 * ========================================================================== */

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char *skip_space(const char *p, const char *end)
{
    while (p < end && is_space(*p)) ++p;
    return p;
}

/* Находит значение по ключу. Возвращает указатель на первый символ значения. */
static const char *find_value(const char *body, size_t len, const char *key)
{
    if (!body || !key) return NULL;
    const char *p = body;
    const char *end = body + len;
    const size_t key_len = strlen(key);

    p = skip_space(p, end);
    if (p >= end || *p != '{') return NULL;
    ++p;

    while (p < end) {
        p = skip_space(p, end);
        if (p < end && *p == '}') return NULL;
        if (p >= end || *p != '"') return NULL;
        const char *name = ++p;
        while (p < end && *p != '"') ++p;
        if (p >= end) return NULL;
        const size_t name_len = (size_t)(p - name);
        ++p;
        p = skip_space(p, end);
        if (p >= end || *p != ':') return NULL;
        ++p;
        p = skip_space(p, end);

        const bool match = (name_len == key_len) && (memcmp(name, key, key_len) == 0);
        if (match) return p;

        /* Пропустить значение: строка в кавычках, число/литерал до , или } */
        if (p < end && *p == '"') {
            ++p;
            while (p < end && *p != '"') ++p;
            if (p < end) ++p;
        } else {
            while (p < end && *p != ',' && *p != '}') ++p;
        }
        p = skip_space(p, end);
        if (p < end && *p == ',') { ++p; continue; }
        if (p < end && *p == '}') return NULL;
        return NULL;
    }
    return NULL;
}

bool omnia_web_json_valid(const char *body, size_t len)
{
    if (!body || len < 2 || len > OMNIA_WEB_BODY_MAX) return false;
    const char *p = skip_space(body, body + len);
    const char *end = body + len;
    if (p >= end || *p != '{') return false;
    ++p;
    int depth = 1;
    while (p < end) {
        if (*p == '"') {
            ++p;
            while (p < end && *p != '"') ++p;
            if (p >= end) return false;
            ++p;
            continue;
        }
        if (*p == '{') ++depth;
        else if (*p == '}') --depth;
        ++p;
        if (depth == 0) {
            /* После закрывающей скобки допускаем только пробелы. */
            while (p < end && is_space(*p)) ++p;
            return p == end;
        }
    }
    return false;
}

bool omnia_web_json_number(const char *body, size_t len, const char *key, float *out)
{
    const char *v = find_value(body, len, key);
    if (!v || !out) return false;
    char buf[32];
    size_t n = 0;
    while (v + n < body + len && n < sizeof(buf) - 1U && v[n] != ',' && v[n] != '}' &&
           !is_space(v[n])) {
        buf[n] = v[n];
        ++n;
    }
    buf[n] = '\0';
    if (n == 0 || buf[0] == '"' || buf[0] == '{') return false;
    /* strtof вернёт end == buf при полном провале; проверяем, что съедено всё. */
    char *endp = NULL;
    const float val = strtof(buf, &endp);
    if (endp == buf || *endp != '\0') return false;
    *out = val;
    return true;
}

bool omnia_web_json_bool(const char *body, size_t len, const char *key, bool *out)
{
    const char *v = find_value(body, len, key);
    if (!v || !out) return false;
    if ((size_t)(body + len - v) >= 4U && memcmp(v, "true", 4) == 0)  { *out = true;  return true; }
    if ((size_t)(body + len - v) >= 5U && memcmp(v, "false", 5) == 0) { *out = false; return true; }
    if (*v == '1') { *out = true;  return true; }
    if (*v == '0') { *out = false; return true; }
    return false;
}

bool omnia_web_json_string(const char *body, size_t len, const char *key,
                           char *out, size_t out_cap)
{
    const char *v = find_value(body, len, key);
    if (!v || !out || out_cap == 0U) return false;
    const char *end = body + len;
    if (v >= end || *v != '"') return false;
    ++v;
    size_t n = 0;
    while (v < end && *v != '"') {
        /* Экранирование не поддерживаем: в UI таких строк нет (SSID/пароль — ASCII). */
        if (*v == '\\') return false;
        if (n + 1U >= out_cap) return false;
        out[n++] = *v++;
    }
    if (v >= end) return false;
    out[n] = '\0';
    return true;
}

void omnia_web_json_escape(const char *in, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789abcdef";
    if (!out || out_cap == 0U) return;
    if (!in) {
        out[0] = '\0';
        return;
    }

    size_t o = 0U;
    for (size_t i = 0U; in[i] != '\0'; ++i) {
        const unsigned char c = (unsigned char)in[i];
        const size_t remaining = out_cap - o;
        if (c == '"' || c == '\\') {
            if (remaining < 3U) break; /* two escaped bytes + NUL */
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20U) {
            if (remaining < 7U) break; /* \\u00XX + NUL */
            out[o++] = '\\';
            out[o++] = 'u';
            out[o++] = '0';
            out[o++] = '0';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 0x0fU];
        } else {
            if (remaining < 2U) break; /* byte + NUL */
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

/* ==========================================================================
 *  Разборчики команд
 * ========================================================================== */

static bool finite_float(float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof bits);
    return (bits & 0x7F800000U) != 0x7F800000U;   /* как в политике AT32 */
}

float omnia_web_round_volume_db(float db)
{
    const float scaled = db * 2.0f;
    const float rounded = (scaled >= 0.0f) ? floorf(scaled + 0.5f) : ceilf(scaled - 0.5f);
    return rounded / 2.0f;
}

bool omnia_web_parse_volume(const char *body, size_t len, omnia_cmd_volume_t *out)
{
    if (!out) return false;
    float db = 0.0f;
    if (!omnia_web_json_number(body, len, "db", &db)) return false;
    if (!finite_float(db)) return false;
    if (db < OMNIA_WEB_VOLUME_MIN_DB || db > OMNIA_WEB_VOLUME_MAX_DB) return false;
    *out = (omnia_cmd_volume_t){
        .volume_db     = omnia_web_round_volume_db(db),
        .replaygain_db = 0.0f,
        .balance       = 0.0f,
        .ramp_ms       = 40U,
    };
    return true;
}

bool omnia_web_parse_mute(const char *body, size_t len, bool *on, omnia_cmd_mute_t *out)
{
    if (!on || !out) return false;
    bool muted = false;
    bool hard = true;
    if (!omnia_web_json_bool(body, len, "on", &muted)) return false;
    (void)omnia_web_json_bool(body, len, "hard", &hard);
    *on = muted;
    *out = (omnia_cmd_mute_t){
        .ramp_ms   = 50U,
        .hard_xsmt = (muted && hard) ? 1U : 0U,
    };
    return true;
}

bool omnia_web_parse_fs(const char *body, size_t len, omnia_cmd_set_fs_t *out)
{
    if (!out) return false;
    float hz = 0.0f;
    if (!omnia_web_json_number(body, len, "hz", &hz)) return false;
    if (!finite_float(hz) || (hz != 44100.0f && hz != 48000.0f)) return false;

    float bits = 24.0f;
    (void)omnia_web_json_number(body, len, "bits", &bits);
    if (bits != 16.0f && bits != 24.0f && bits != 32.0f) return false;

    *out = (omnia_cmd_set_fs_t){
        .sample_rate_hz = (uint32_t)hz,
        .word_bits      = (uint8_t)bits,
    };
    return true;
}

bool omnia_web_source_from_name(const char *name, omnia_i2s_source_t *out)
{
    if (!name || !out) return false;
    static const struct { const char *name; omnia_i2s_source_t src; } map[] = {
        { "none",  OMNIA_SRC_NONE_SILENCE },
        { "esp32", OMNIA_SRC_ESP32_I2S },
        { "bt",    OMNIA_SRC_BT_I2S3_ASRC },
        { "tone",  OMNIA_SRC_INTERNAL_TONE },
        { "usb",   OMNIA_SRC_USB_DAC_UAC1 },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
        if (strcmp(name, map[i].name) == 0) {
            *out = map[i].src;
            return true;
        }
    }
    return false;
}

const char *omnia_web_source_name(omnia_i2s_source_t src)
{
    switch (src) {
    case OMNIA_SRC_NONE_SILENCE:   return "none";
    case OMNIA_SRC_ESP32_I2S:      return "esp32";
    case OMNIA_SRC_BT_I2S3_ASRC:   return "bt";
    case OMNIA_SRC_INTERNAL_TONE:  return "tone";
    case OMNIA_SRC_USB_DAC_UAC1:   return "usb";
    }
    return "unknown";
}

bool omnia_web_parse_source(const char *body, size_t len, omnia_cmd_source_t *out)
{
    if (!out) return false;
    char name[16];
    if (!omnia_web_json_string(body, len, "src", name, sizeof(name))) return false;
    omnia_i2s_source_t src;
    if (!omnia_web_source_from_name(name, &src)) return false;
    *out = (omnia_cmd_source_t){
        .source          = (uint8_t)src,
        .tone_freq_hz    = 1000.0f,
        .tone_level_dbfs = -12.0f,
    };
    return true;
}

bool omnia_web_parse_mclk(const char *body, size_t len, bool *on)
{
    if (!on) return false;
    return omnia_web_json_bool(body, len, "on", on);
}
