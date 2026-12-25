/**
 * Хост-тест чистых хелперов DLNA-рендерера (src/esp32/omnia_dlna_parse.c):
 * SOAP-действие/параметры, DIDL-Lite title/artist, XML escape/unescape,
 * маппинг громкости, SSDP ST/заголовки.
 *
 * Сборка (см. tests/run_host_tests.sh):
 *   gcc -O2 -Wall -Wextra -Werror -std=c11 -Isrc/esp32/include \
 *       tests/test_dlna.c src/esp32/omnia_dlna_parse.c -o /tmp/test-dlna
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "omnia_dlna_parse.h"

static int feq(float a, float b)
{
    float d = a - b;
    if (d < 0.0f) d = -d;
    return d < 0.01f;
}

int main(void)
{
    char buf[1024];
    char title[256];
    char artist[256];

    /* --- SOAP-действие из тела и из заголовка --------------------------- */
    static const char set_uri[] =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body>"
        "<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID>"
        "<CurrentURI>http://192.168.1.50:8080/track.mp3?a=1&amp;b=2</CurrentURI>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;meta&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
        "</u:SetAVTransportURI>"
        "</s:Body></s:Envelope>";
    assert(omnia_dlna_soap_action(set_uri, buf, sizeof(buf)));
    assert(strcmp(buf, "SetAVTransportURI") == 0);
    assert(omnia_dlna_xml_param(set_uri, "CurrentURI", buf, sizeof(buf)));
    assert(strcmp(buf, "http://192.168.1.50:8080/track.mp3?a=1&b=2") == 0);
    assert(omnia_dlna_xml_param(set_uri, "CurrentURIMetaData", buf, sizeof(buf)));
    assert(strcmp(buf, "<DIDL-Lite>meta</DIDL-Lite>") == 0);
    assert(omnia_dlna_xml_param(set_uri, "InstanceID", buf, sizeof(buf)));
    assert(strcmp(buf, "0") == 0);
    assert(!omnia_dlna_xml_param(set_uri, "NoSuchParam", buf, sizeof(buf)));
    assert(!omnia_dlna_soap_action("<s:Envelope/>", buf, sizeof(buf)));

    assert(omnia_dlna_action_from_soapaction(
               "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
               buf, sizeof(buf)));
    assert(strcmp(buf, "Play") == 0);
    assert(omnia_dlna_action_from_soapaction(
               "\"urn:schemas-upnp-org:service:RenderingControl:1#SetVolume\"",
               buf, sizeof(buf)));
    assert(strcmp(buf, "SetVolume") == 0);

    /* --- DIDL-Lite title/artist ------------------------------------------ */
    static const char didl[] =
        "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
        "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
        "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
        "<item id=\"1\" parentID=\"0\" restricted=\"0\">"
        "<dc:title>Tom &amp; Jerry &lt;Live&gt;</dc:title>"
        "<upnp:class>object.item.audioItem.musicTrack</upnp:class>"
        "<dc:creator>The Toons</dc:creator>"
        "<res protocolInfo=\"http-get:*:audio/flac:*\">"
        "http://192.168.1.50/song.flac</res>"
        "</item></DIDL-Lite>";
    assert(omnia_dlna_didl_title_artist(didl, title, sizeof(title),
                                        artist, sizeof(artist)));
    assert(strcmp(title, "Tom & Jerry <Live>") == 0);
    assert(strcmp(artist, "The Toons") == 0);

    static const char didl2[] =
        "<DIDL-Lite><item><title>Plain Title</title>"
        "<artist>Plain Artist</artist></item></DIDL-Lite>";
    assert(omnia_dlna_didl_title_artist(didl2, title, sizeof(title),
                                        artist, sizeof(artist)));
    assert(strcmp(title, "Plain Title") == 0);
    assert(strcmp(artist, "Plain Artist") == 0);

    /* --- Escape append-builder -------------------------------------------- */
    char out[256];
    size_t len = 0U;
    out[0] = '\0';
    omnia_dlna_append(out, sizeof(out), &len, "<a x=\"");
    omnia_dlna_append_escaped(out, sizeof(out), &len, "b&c<d>\"e'f");
    omnia_dlna_append(out, sizeof(out), &len, "\">");
    assert(strcmp(out, "<a x=\"b&amp;c&lt;d&gt;&quot;e&apos;f\">") == 0);
    /* Переполнение не вылезает за cap и всегда NUL-терминировано. */
    char tiny[8];
    size_t tlen = 0U;
    tiny[0] = '\0';
    omnia_dlna_append(tiny, sizeof(tiny), &tlen, "0123456789ABCDEF");
    assert(tlen == 7U && tiny[7] == '\0' && strcmp(tiny, "0123456") == 0);

    /* --- Unescape: именованные и числовые сущности ------------------------- */
    assert(omnia_dlna_xml_unescape("a&amp;b&#65;&#x42;&unknown;c",
                                   buf, sizeof(buf))
           == strlen("a&bAB&unknown;c"));
    assert(strcmp(buf, "a&bAB&unknown;c") == 0);

    /* --- Громкость: -60..0 дБ <-> 0..100 ----------------------------------- */
    assert(omnia_dlna_db_to_percent(-60.0f) == 0U);
    assert(omnia_dlna_db_to_percent(0.0f) == 100U);
    assert(omnia_dlna_db_to_percent(-30.0f) == 50U);
    assert(omnia_dlna_db_to_percent(-96.0f) == 0U);      /* clamp снизу */
    assert(omnia_dlna_db_to_percent(5.0f) == 100U);       /* clamp сверху */
    assert(feq(omnia_dlna_percent_to_db(0U), -60.0f));
    assert(feq(omnia_dlna_percent_to_db(100U), 0.0f));
    assert(feq(omnia_dlna_percent_to_db(50U), -30.0f));
    assert(feq(omnia_dlna_percent_to_db(75U), -15.0f));

    /* --- Время ---------------------------------------------------------------- */
    omnia_dlna_format_time(0U, buf, sizeof(buf));
    assert(strcmp(buf, "0:00:00") == 0);
    omnia_dlna_format_time(3661U, buf, sizeof(buf));
    assert(strcmp(buf, "1:01:01") == 0);
    omnia_dlna_format_time(600U, buf, sizeof(buf));
    assert(strcmp(buf, "0:10:00") == 0);

    /* --- SSDP ------------------------------------------------------------------- */
    static const char msearch[] =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 3\r\n"
        "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n"
        "\r\n";
    assert(omnia_dlna_ssdp_is_msearch(msearch));
    assert(!omnia_dlna_ssdp_is_msearch("NOTIFY * HTTP/1.1"));
    assert(omnia_dlna_ssdp_header(msearch, "ST", buf, sizeof(buf)));
    assert(strcmp(buf, "urn:schemas-upnp-org:device:MediaRenderer:1") == 0);
    assert(omnia_dlna_ssdp_header(msearch, "mx", buf, sizeof(buf)));
    assert(strcmp(buf, "3") == 0);                       /* регистронезависимо */
    assert(!omnia_dlna_ssdp_header(msearch, "LOCATION", buf, sizeof(buf)));

    const char *udn = "uuid:00112233-4455-6677-8899-aabbccddeeff";
    assert(omnia_dlna_ssdp_st_matches("upnp:rootdevice", udn));
    assert(omnia_dlna_ssdp_st_matches(
               "urn:schemas-upnp-org:device:MediaRenderer:1", udn));
    assert(omnia_dlna_ssdp_st_matches(
               "urn:schemas-upnp-org:service:AVTransport:1", udn));
    assert(omnia_dlna_ssdp_st_matches(
               "urn:schemas-upnp-org:service:RenderingControl:1", udn));
    assert(omnia_dlna_ssdp_st_matches("ssdp:all", udn));
    assert(omnia_dlna_ssdp_st_matches(udn, udn));
    assert(!omnia_dlna_ssdp_st_matches(
               "uuid:ffffffff-ffff-ffff-ffff-ffffffffffff", udn));
    assert(!omnia_dlna_ssdp_st_matches(
               "urn:schemas-upnp-org:device:Basic:1", udn));

    /* Видимое имя и типы сервисов — в одном месте заголовка. */
    assert(strcmp(OMNIA_DLNA_FRIENDLY_NAME, "OMNIA V-CORE") == 0);
    assert(strcmp(OMNIA_DLNA_DEVICE_TYPE,
                  "urn:schemas-upnp-org:device:MediaRenderer:1") == 0);

    /* --- EOF конечного трека, SetNextAVTransportURI, NVS guard и SSDP multicast --- */
    assert(omnia_dlna_on_track_finished(true) == OMNIA_DLNA_EOF_PLAY_NEXT);
    assert(omnia_dlna_on_track_finished(false) == OMNIA_DLNA_EOF_STOP);

    /* NVS autostart: DLNA-URL и save_last=false никогда не затирают last_station. */
    assert(omnia_radio_should_save_autostart(true, false));
    assert(!omnia_radio_should_save_autostart(true, true));
    assert(!omnia_radio_should_save_autostart(false, false));
    assert(!omnia_radio_should_save_autostart(false, true));

    /* Естественный EOF конечного HTTP-трека (200 OK + body_result==0 + данные) без Auto-Heal. */
    assert(omnia_radio_is_natural_http_eof(true, 200, 0, true));
    assert(!omnia_radio_is_natural_http_eof(false, 200, 0, true));
    assert(!omnia_radio_is_natural_http_eof(true, 200, -1, true));
    assert(!omnia_radio_is_natural_http_eof(true, 200, 0, false));
    assert(!omnia_radio_is_natural_http_eof(true, 404, 0, true));
    assert(!omnia_radio_should_autoheal_on_eof(true, true, 0, true));
    assert(!omnia_radio_should_autoheal_on_eof(true, true, -1, true));
    assert(omnia_radio_should_autoheal_on_eof(false, true, 0, true));
    assert(omnia_radio_should_autoheal_on_eof(false, false, -1, true));

    /* SSDP multicast: приоритет живому WIFI_STA_DEF, игнорируем DOWN AP с кэшированным IP. */
    assert(omnia_dlna_ssdp_bind_interface(true, true, true) == OMNIA_SSDP_IF_STA);
    assert(omnia_dlna_ssdp_bind_interface(true, true, false) == OMNIA_SSDP_IF_STA);
    assert(omnia_dlna_ssdp_bind_interface(true, false, true) == OMNIA_SSDP_IF_AP);
    assert(omnia_dlna_ssdp_bind_interface(false, false, true) == OMNIA_SSDP_IF_AP);
    assert(omnia_dlna_ssdp_bind_interface(false, false, false) == OMNIA_SSDP_IF_NONE);
    assert(omnia_dlna_ssdp_bind_interface(true, false, false) == OMNIA_SSDP_IF_NONE);

    printf("=== ВСЕ ТЕСТЫ DLNA (parse) ПРОЙДЕНЫ ===\n");
    return 0;
}
