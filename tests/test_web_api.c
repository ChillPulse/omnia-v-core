/* Host-тесты чистой логики Web-API: без ESP-IDF, как остальные host-тесты. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "omnia_web_api.h"

/* Те же пределы, что в omnia_wifi.h. Заголовок Wi-Fi тянет esp_err.h (IDF),
 * а этот тест собирается голым gcc — поэтому дублируем числа. */
#define OMNIA_WIFI_SSID_MAX 32
#define OMNIA_WIFI_PASS_MAX 64

static void test_json_flat_object(void)
{
    const char *body = "{\"db\":-24.5}";
    float v = 0.0f;
    assert(omnia_web_json_valid(body, strlen(body)));
    assert(omnia_web_json_number(body, strlen(body), "db", &v));
    assert(fabsf(v + 24.5f) < 1e-5f);

    /* ключа нет */
    assert(!omnia_web_json_number(body, strlen(body), "nope", &v));

    /* не объект */
    assert(!omnia_web_json_valid("[]", 2));
    assert(!omnia_web_json_valid("{\"a\":1", 6));
    assert(!omnia_web_json_valid("{\"a\":1}junk", 11));
    /* тело больше лимита */
    char big[OMNIA_WEB_BODY_MAX + 8];
    memset(big, ' ', sizeof(big));
    big[0] = '{'; big[1] = '}';
    big[sizeof(big) - 1] = '\0';
    assert(!omnia_web_json_valid(big, sizeof(big) - 1));

    bool b = false;
    assert(omnia_web_json_bool("{\"on\":true}", 10, "on", &b) && b);
    assert(omnia_web_json_bool("{\"on\":false}", 11, "on", &b) && !b);
    assert(omnia_web_json_bool("{\"on\":1}", 8, "on", &b) && b);
    assert(!omnia_web_json_bool("{\"on\":\"yes\"}", 12, "on", &b));

    char s[16];
    assert(omnia_web_json_string("{\"src\":\"usb\"}", 13, "src", s, sizeof(s)));
    assert(strcmp(s, "usb") == 0);
    /* слишком длинная строка не должна переполнить буфер */
    assert(!omnia_web_json_string("{\"src\":\"0123456789abcdef\"}", 27, "src", s, sizeof(s)));
    printf("[OK] JSON: плоский объект, типы, лимиты\n");
}

static void test_json_escape_bounds(void)
{
    char escaped[64];
    omnia_web_json_escape("stopped", escaped, sizeof(escaped));
    assert(strcmp(escaped, "stopped") == 0);
    omnia_web_json_escape("skipped", escaped, sizeof(escaped));
    assert(strcmp(escaped, "skipped") == 0);
    omnia_web_json_escape("quote:\" slash:\\ control:\n", escaped, sizeof(escaped));
    assert(strcmp(escaped, "quote:\\\" slash:\\\\ control:\\u000a") == 0);

    char long_status[2048];
    memset(long_status, '\\', sizeof(long_status) - 1U);
    long_status[sizeof(long_status) - 1U] = '\0';
    struct {
        uint32_t before;
        char text[17];
        uint32_t after;
    } guarded = { .before = 0x11223344U, .after = 0x55667788U };
    omnia_web_json_escape(long_status, guarded.text, sizeof(guarded.text));
    assert(strlen(guarded.text) <= sizeof(guarded.text) - 1U);
    assert(guarded.text[sizeof(guarded.text) - 1U] == '\0');
    assert(guarded.before == 0x11223344U && guarded.after == 0x55667788U);

    char one[1] = {'X'};
    omnia_web_json_escape(long_status, one, sizeof(one));
    assert(one[0] == '\0');
    char zero_cap[2] = {'L', 'R'};
    omnia_web_json_escape(long_status, &zero_cap[1], 0U);
    assert(zero_cap[0] == 'L' && zero_cap[1] == 'R');
    omnia_web_json_escape(NULL, escaped, sizeof(escaped));
    assert(escaped[0] == '\0');
    puts("[OK] JSON escaping: long status strings and exact output boundaries");
}

static void test_volume_policy(void)
{
    omnia_cmd_volume_t v;
    const char *ok1 = "{\"db\":-24}";
    assert(omnia_web_parse_volume(ok1, strlen(ok1), &v));
    assert(v.volume_db == -24.0f && v.ramp_ms == 40U);

    /* округление к 0.5 дБ */
    const char *ok2 = "{\"db\":-23.7}";
    assert(omnia_web_parse_volume(ok2, strlen(ok2), &v));
    assert(fabsf(v.volume_db + 23.5f) < 1e-5f);

    const char *too_loud = "{\"db\":1}";
    assert(!omnia_web_parse_volume(too_loud, strlen(too_loud), &v));
    const char *too_quiet = "{\"db\":-97}";
    assert(!omnia_web_parse_volume(too_quiet, strlen(too_quiet), &v));
    const char *nan = "{\"db\":\"nan\"}";
    assert(!omnia_web_parse_volume(nan, strlen(nan), &v));
    const char *missing = "{\"vol\":-10}";
    assert(!omnia_web_parse_volume(missing, strlen(missing), &v));

    /* -96 и 0 — границы включительно */
    assert(omnia_web_parse_volume("{\"db\":-96}", 10, &v) && v.volume_db == -96.0f);
    assert(omnia_web_parse_volume("{\"db\":0}", 8, &v) && v.volume_db == 0.0f);
    printf("[OK] Громкость: -96..0, шаг 0.5 дБ, отказ вне диапазона\n");
}

static void test_mute_and_fs(void)
{
    bool on = false;
    omnia_cmd_mute_t m;
    assert(omnia_web_parse_mute("{\"on\":true,\"hard\":true}", 24, &on, &m));
    assert(on && m.ramp_ms == 50U && m.hard_xsmt == 1U);
    assert(omnia_web_parse_mute("{\"on\":false}", 11, &on, &m));
    assert(!on && m.ramp_ms == 50U && m.hard_xsmt == 0U);
    /* hard по умолчанию = true */
    assert(omnia_web_parse_mute("{\"on\":true}", 10, &on, &m) && m.hard_xsmt == 1U);

    omnia_cmd_set_fs_t f;
    assert(omnia_web_parse_fs("{\"hz\":44100}", 12, &f));
    assert(f.sample_rate_hz == 44100U && f.word_bits == 24U);   /* 24 бита по умолчанию */
    assert(omnia_web_parse_fs("{\"hz\":48000,\"bits\":32}", 21, &f));
    assert(f.sample_rate_hz == 48000U && f.word_bits == 32U);
    assert(!omnia_web_parse_fs("{\"hz\":96000}", 12, &f));       /* не подтверждено на железе */
    assert(!omnia_web_parse_fs("{\"hz\":48000,\"bits\":8}", 20, &f));
    printf("[OK] MUTE и Fs: рампы, 44.1/48 кГц, 16/24/32 бита\n");
}

static void test_source_and_tone(void)
{
    omnia_cmd_source_t s;
    assert(omnia_web_parse_source("{\"src\":\"usb\"}", 13, &s));
    assert(s.source == OMNIA_SRC_USB_DAC_UAC1);
    assert(omnia_web_parse_source("{\"src\":\"bt\"}", 12, &s) && s.source == OMNIA_SRC_BT_I2S3_ASRC);
    assert(!omnia_web_parse_source("{\"src\":\"hdmi\"}", 14, &s));
    assert(strcmp(omnia_web_source_name(OMNIA_SRC_INTERNAL_TONE), "tone") == 0);

    /* Тон: разбор теперь в omnia_tone (ESP32-генератор), здесь только пределы,
     * которые UI обязан не нарушать — они совпадают с проверками модуля. */
    assert(OMNIA_WEB_TONE_MIN_SECONDS == 1U && OMNIA_WEB_TONE_MAX_SECONDS == 30U);
    assert(OMNIA_WEB_TONE_MAX_DBFS <= -1.0f);

    bool on = false;
    assert(omnia_web_parse_mclk("{\"on\":true}", 10, &on) && on);
    assert(omnia_web_parse_mclk("{\"on\":false}", 11, &on) && !on);
    assert(!omnia_web_parse_mclk("{\"mclk\":true}", 12, &on));
    printf("[OK] Источники, пределы тона (1..30 с, -96..-1 dBFS), MCLK\n");
}

static void test_error_mapping(void)
{
    assert(omnia_web_http_status(OMNIA_WEB_OK) == 200);
    assert(omnia_web_http_status(OMNIA_WEB_ERR_RANGE) == 422);
    /* AT32 требует MUTE -> 409, UI покажет «сначала MUTE» */
    assert(omnia_web_err_from_protocol(OMNIA_STATUS_ERR_NOT_MUTED) == OMNIA_WEB_ERR_NOT_MUTED);
    assert(omnia_web_http_status(omnia_web_err_from_protocol(OMNIA_STATUS_ERR_NOT_MUTED)) == 409);
    /* BT/USB выключены в сборке -> 501 */
    assert(omnia_web_err_from_protocol(OMNIA_STATUS_ERR_UNSUPPORTED) == OMNIA_WEB_ERR_UNSUPPORTED);
    assert(omnia_web_err_from_protocol(OMNIA_STATUS_ERR_INVALID_ARG) == OMNIA_WEB_ERR_RANGE);
    /* неизвестный код не должен выглядеть как успех */
    assert(omnia_web_err_from_protocol(0x7F) == OMNIA_WEB_ERR_AT32);
    /* esp_err_t: таймаут AT32 -> 504 */
    assert(omnia_web_err_from_esp(0x107) == OMNIA_WEB_ERR_TIMEOUT);
    assert(omnia_web_http_status(OMNIA_WEB_ERR_TIMEOUT) == 504);
    assert(strcmp(omnia_web_err_name(OMNIA_WEB_ERR_NOT_MUTED), "NOT_MUTED") == 0);
    printf("[OK] Маппинг ошибок AT32/esp_err -> HTTP\n");
}

/* SSID с запятой — реальный баг с роутером «KNOPKA 2,4GHZ».
 *
 * Разборщик ищет значения по кавычкам, а не по запятым, поэтому запятая внутри
 * строки допустима. Тест фиксирует это поведение, чтобы будущая «оптимизация»
 * парсера не начала резать SSID по запятой. */
static void test_ssid_with_comma(void)
{
    const char *body = "{\"ssid\":\"KNOPKA 2,4GHZ\",\"pass\":\"secret123\"}";
    char ssid[OMNIA_WIFI_SSID_MAX + 1];
    char pass[OMNIA_WIFI_PASS_MAX + 1];

    assert(omnia_web_json_valid(body, strlen(body)));
    assert(omnia_web_json_string(body, strlen(body), "ssid", ssid, sizeof(ssid)));
    assert(strcmp(ssid, "KNOPKA 2,4GHZ") == 0);
    assert(strlen(ssid) == 13U);          /* запятая и пробел на месте */

    /* Порядок ключей не должен влиять на результат. */
    const char *body2 = "{\"pass\":\"p,a,s,s\",\"ssid\":\"KNOPKA 2,4GHZ\"}";
    memset(ssid, 0, sizeof(ssid));
    assert(omnia_web_json_string(body2, strlen(body2), "ssid", ssid, sizeof(ssid)));
    assert(strcmp(ssid, "KNOPKA 2,4GHZ") == 0);
    assert(omnia_web_json_string(body2, strlen(body2), "pass", pass, sizeof(pass)));
    assert(strcmp(pass, "p,a,s,s") == 0);

    /* Экранированная кавычка внутри SSID — законный JSON: "My \"Net\"".
     * Сейчас такие имена отвергаются осознанно (см. omnia_web_json_string):
     * лучше честный отказ, чем обрезанное имя сети. */
    const char *body3 = "{\"ssid\":\"My \\\"Net\\\"\"}";
    assert(!omnia_web_json_string(body3, strlen(body3), "ssid", ssid, sizeof(ssid)));

    /* SSID по стандарту — до 32 байт. 33 отвергаем, 32 принимаем целиком. */
    char big[64];
    const int n = snprintf(big, sizeof(big), "{\"ssid\":\"%s\"}", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456");
    assert(n > 0);
    assert(strlen("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456") == 33U);
    assert(!omnia_web_json_string(big, (size_t)n, "ssid", ssid, sizeof(ssid)));
    const int n2 = snprintf(big, sizeof(big), "{\"ssid\":\"%s\"}", "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345");
    assert(n2 > 0);
    assert(omnia_web_json_string(big, (size_t)n2, "ssid", ssid, sizeof(ssid)));
    assert(strlen(ssid) == 32U);
    printf("[OK] SSID с запятой и пробелом разбирается без искажений\n");
}

static void test_radio_snapshot_and_lufs_json(void)
{
    omnia_web_radio_snapshot_t snap;
    omnia_web_radio_snapshot_init(&snap);
    assert(strcmp(snap.state_name, "stopped") == 0);
    assert(snap.lufs_half_db == (int8_t)OMNIA_WEB_LUFS_UNCAL);
    assert(snap.lufs_url[0] == '\0');

    char json[1280];
    /* 1) Начальный / сброшенный снимок: lufs=127, lufs_url="". */
    int n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"state\":\"stopped\",\"lufs\":127,\"lufs_url\":\"\"") != NULL);

    /* 2) Активная откалиброванная станция: http/https + верхний регистр хоста + '/' + порт по умолчанию. */
    assert(omnia_web_url_keys_equal("http://RADIO.EXAMPLE:80/live/",
                                   "https://radio.example:443/live"));
    assert(!omnia_web_url_keys_equal("https://radio.example:8443/live",
                                     "https://radio.example/live"));
    snprintf(snap.station_id, sizeof(snap.station_id), "0123456789abcdef");
    snprintf(snap.url, sizeof(snap.url), "https://radio.example:443/live/");
    snprintf(snap.requested_url, sizeof(snap.requested_url), "https://radio.example:443/live/");
    snprintf(snap.lufs_url, sizeof(snap.lufs_url), "http://RADIO.EXAMPLE:80/live");
    snprintf(snap.state_name, sizeof(snap.state_name), "playing");
    snap.bits_per_sample = 24U;
    snap.bitrate_kbps = 900U;
    snap.lufs_half_db = -6;
    n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"station_id\":\"0123456789abcdef\"") != NULL);
    assert(strstr(json, "\"bits_per_sample\":24,\"bitrate_kbps\":900,\"state\":\"playing\",\"lufs\":-6,\"lufs_url\":\"http://RADIO.EXAMPLE:80/live\"") != NULL);

    /* 3) Точные 0.0 дБ — валидная поправка. */
    snap.lufs_half_db = 0;
    n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"lufs\":0,\"lufs_url\":\"http://RADIO.EXAMPLE:80/live\"") != NULL);

    /* 4) Чужой lufs_url не должен утекать в JSON — принудительно 127 и "". */
    snprintf(snap.lufs_url, sizeof(snap.lufs_url), "https://foreign.example/live/");
    snap.lufs_half_db = -8;
    n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"lufs\":127,\"lufs_url\":\"\"") != NULL);
    assert(strstr(json, "foreign.example") == NULL);

    /* 5) Экранирование кавычек/слэшей в lufs_url не ломает JSON. */
    snprintf(snap.requested_url, sizeof(snap.requested_url), "https://radio.example/a\"b");
    snprintf(snap.lufs_url, sizeof(snap.lufs_url), "https://radio.example/a\"b");
    snap.lufs_half_db = -4;
    n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0);
    assert(strstr(json, "\"lufs_url\":\"https://radio.example/a\\\"b\"") != NULL);

    /* 6) Проверка укладки в 2304-байтовый бюджет /api/state и WS-кадра. */
    omnia_web_radio_snapshot_init(&snap);
    snprintf(snap.station_id, sizeof(snap.station_id), "fedcba9876543210");
    snprintf(snap.url, sizeof(snap.url),
             "https://very-long-stream-host.example.org:8443/listen/ambient-flac-hi-res-24bit/stream");
    snprintf(snap.requested_url, sizeof(snap.requested_url), "%s", snap.url);
    snprintf(snap.lufs_url, sizeof(snap.lufs_url), "%s", snap.url);
    snprintf(snap.state_name, sizeof(snap.state_name), "playing");
    snap.bits_per_sample = 24U;
    snap.bitrate_kbps = 1411U;
    snap.lufs_half_db = -7;
    n = omnia_web_format_radio_json(&snap, json, sizeof(json));
    assert(n > 0 && (size_t)n < 700U);

    /* 7) Защита границ при обрезке буфера и NULL. */
    char tiny[16];
    assert(omnia_web_format_radio_json(&snap, tiny, sizeof(tiny)) == -1);
    assert(tiny[0] == '\0');
    assert(omnia_web_format_radio_json(&snap, json, 0U) == -1);
    assert(omnia_web_format_radio_json(NULL, json, sizeof(json)) == -1);
    assert(omnia_web_format_radio_json(&snap, NULL, sizeof(json)) == -1);
    printf("[OK] Неблокируемый снимок радио, URL-нормализация и JSON с lufs_url\n");
}

int main(void)
{
    printf("=== Web-API: чистая логика (без ESP-IDF) ===\n");
    test_json_flat_object();
    test_json_escape_bounds();
    test_volume_policy();
    test_mute_and_fs();
    test_source_and_tone();
    test_error_mapping();
    test_ssid_with_comma();
    test_radio_snapshot_and_lufs_json();
    printf("=== ВСЕ ТЕСТЫ WEB-API ПРОЙДЕНЫ ===\n");
    return 0;
}
