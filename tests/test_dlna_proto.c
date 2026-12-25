/* Хост-тесты чистой логики DLNA DMR (раздел 5.4a):
 * SOAP/DIDL-разбор, таблица флагов, очередь «последняя побеждает»,
 * громкость, построение XML и SSDP. Без ESP-IDF. */

#include <stdio.h>
#include <string.h>

#include "omnia_dlna_proto.h"

static int g_fail;
static int g_pass;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            ++g_pass;                                                      \
        } else {                                                           \
            ++g_fail;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                  \
    } while (0)

static const char k_set_uri[] =
    "<?xml version=\"1.0\"?>"
    "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
    "<s:Body><u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
    "<InstanceID>0</InstanceID>"
    "<CurrentURI>http://192.168.1.10:8200/MediaItems/1.flac?a=1&amp;b=2</CurrentURI>"
    "<CurrentURIMetaData>&lt;DIDL-Lite xmlns:dc=&quot;http://purl.org/dc/elements/1.1/&quot;"
    "&gt;&lt;item&gt;&lt;dc:title&gt;Night &amp; Day&lt;/dc:title&gt;"
    "&lt;upnp:artist&gt;Artist&lt;/upnp:artist&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
    "</u:SetAVTransportURI></s:Body></s:Envelope>";

static const char k_play[] =
    "<s:Envelope><s:Body><u:Play xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
    "<InstanceID>0</InstanceID><Speed>1</Speed></u:Play></s:Body></s:Envelope>";

static const char k_set_volume[] =
    "<s:Envelope><s:Body><u:SetVolume xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
    "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>150</DesiredVolume>"
    "</u:SetVolume></s:Body></s:Envelope>";

static void test_parse_set_uri(void)
{
    omnia_dlna_soap_req_t r;
    CHECK(omnia_dlna_soap_parse(k_set_uri, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(r.has_uri);
    CHECK(strcmp(r.uri, "http://192.168.1.10:8200/MediaItems/1.flac?a=1&b=2") == 0);
    CHECK(r.has_meta);
    CHECK(strstr(r.meta, "<DIDL-Lite") != NULL);

    char title[64];
    CHECK(omnia_dlna_didl_field(r.meta, "title", title, sizeof(title)));
    CHECK(strcmp(title, "Night & Day") == 0);
    char artist[64];
    CHECK(omnia_dlna_didl_field(r.meta, "artist", artist, sizeof(artist)));
    CHECK(strcmp(artist, "Artist") == 0);
    CHECK(!omnia_dlna_didl_field(r.meta, "album", artist, sizeof(artist)));
}

static void test_parse_play_and_unknown(void)
{
    omnia_dlna_soap_req_t r;
    CHECK(omnia_dlna_soap_parse(k_play, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_PLAY);
    CHECK(!r.has_uri);

    const char unknown[] =
        "<s:Envelope><s:Body><u:FrobnicateX xmlns:u=\"urn:x\"/></s:Body></s:Envelope>";
    CHECK(omnia_dlna_soap_parse(unknown, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_UNKNOWN);
    CHECK(strcmp(r.action_name, "FrobnicateX") == 0);
}

static void test_parse_rejects(void)
{
    omnia_dlna_soap_req_t r;
    const char doctype[] =
        "<!DOCTYPE x [<!ENTITY e \"boom\">]><s:Envelope><s:Body><u:Play/></s:Body></s:Envelope>";
    CHECK(!omnia_dlna_soap_parse(doctype, &r));
    CHECK(!omnia_dlna_soap_parse(k_set_volume, &r));          /* DesiredVolume 150 */
    CHECK(!omnia_dlna_soap_parse("<x>no body</x>", &r));
    const char bad_ent[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>a&bogus;b</CurrentURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(!omnia_dlna_soap_parse(bad_ent, &r));
    /* Поле длиннее буфера URI — ошибка, а не молчаливое обрезание. */
    static char big[OMNIA_DLNA_SOAP_BODY_CAP];
    memset(big, 'a', sizeof(big) - 1U);
    big[sizeof(big) - 1U] = '\0';
    CHECK(!omnia_dlna_soap_parse(big, &r));
}

static void test_volume_and_mute_args(void)
{
    omnia_dlna_soap_req_t r;
    const char vol[] =
        "<s:Body><u:SetVolume><DesiredVolume>42</DesiredVolume></u:SetVolume></s:Body>";
    CHECK(omnia_dlna_soap_parse(vol, &r));
    CHECK(r.has_volume && r.volume == 42);
    const char mute[] =
        "<s:Body><u:SetMute><DesiredMute>true</DesiredMute></u:SetMute></s:Body>";
    CHECK(omnia_dlna_soap_parse(mute, &r));
    CHECK(r.has_mute && r.mute);
    const char bad_mute[] =
        "<s:Body><u:SetMute><DesiredMute>maybe</DesiredMute></u:SetMute></s:Body>";
    CHECK(!omnia_dlna_soap_parse(bad_mute, &r));
}

static void test_gates(void)
{
    omnia_dlna_flags_t off = { false, false, false, false };
    omnia_dlna_flags_t all = { true, true, true, true };
    omnia_dlna_flags_t dlna_only = { true, false, false, false };

    /* dlna_en = 0 перекрывает всё. */
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_PLAY, &off) == OMNIA_DLNA_GATE_DISABLED);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_SET_NEXT_AV_URI, &all) == OMNIA_DLNA_GATE_OK);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_SET_NEXT_AV_URI, &dlna_only) == OMNIA_DLNA_GATE_DISABLED);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_SET_VOLUME, &dlna_only) == OMNIA_DLNA_GATE_NOOP);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_SET_VOLUME, &all) == OMNIA_DLNA_GATE_OK);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_SET_MUTE, &dlna_only) == OMNIA_DLNA_GATE_NOOP);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_REFUSED, &all) == OMNIA_DLNA_GATE_REFUSED);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_UNKNOWN, &all) == OMNIA_DLNA_GATE_REFUSED);
    CHECK(omnia_dlna_gate(OMNIA_DLNA_ACT_GET_TRANSPORT_INFO, &dlna_only) == OMNIA_DLNA_GATE_OK);

    /* Имена из таблицы отказов. */
    CHECK(omnia_dlna_action_from_name("Seek") == OMNIA_DLNA_ACT_REFUSED);
    CHECK(omnia_dlna_action_from_name("SetPlayMode") == OMNIA_DLNA_ACT_REFUSED);
    CHECK(omnia_dlna_action_from_name("Browse") == OMNIA_DLNA_ACT_REFUSED);
}

static void test_play_allowed_matrix(void)
{
    omnia_dlna_flags_t f = { false, false, false, false };
    CHECK(!omnia_dlna_play_allowed(&f, false));
    CHECK(!omnia_dlna_play_allowed(&f, true));       /* dlna_en = 0 даже при DLNA-источнике */

    f.dlna_en = true;
    CHECK(!omnia_dlna_play_allowed(&f, false));       /* takeover выключен, источник не DLNA */
    CHECK(omnia_dlna_play_allowed(&f, true));         /* выбран источник DLNA */

    f.takeover_en = true;
    CHECK(omnia_dlna_play_allowed(&f, false));        /* автоперехват */

    f.dlna_en = false;
    CHECK(!omnia_dlna_play_allowed(&f, false));       /* takeover без dlna_en не работает */
}

static void test_flags_independent_and_effective(void)
{
    omnia_dlna_flags_t f = { false, false, false, false };
    CHECK(omnia_dlna_flag_set_by_key(&f, "next_en", true));
    CHECK(f.next_en && !f.dlna_en && !f.takeover_en && !f.vol_en);
    CHECK(omnia_dlna_flag_set_by_key(&f, "vol_en", true));
    CHECK(f.vol_en && f.next_en);
    CHECK(!omnia_dlna_flag_set_by_key(&f, "dmr_en", true));

    omnia_dlna_flags_t e = omnia_dlna_flags_effective(&f);
    CHECK(!e.dlna_en && !e.next_en && !e.vol_en && !e.takeover_en);

    omnia_dlna_flag_set_by_key(&f, "dlna_en", true);
    e = omnia_dlna_flags_effective(&f);
    CHECK(e.dlna_en && e.next_en && e.vol_en && !e.takeover_en);
}

static void test_mailbox_last_wins(void)
{
    omnia_dlna_mailbox_t m;
    omnia_dlna_mailbox_init(&m);

    /* Быстрая пара SetAVTransportURI(A) → SetAVTransportURI(B) → Play. */
    CHECK(omnia_dlna_mailbox_set_uri(&m, "http://a/1.mp3", "A", false));
    CHECK(omnia_dlna_mailbox_set_uri(&m, "http://a/2.mp3", "B", false));
    omnia_dlna_mailbox_set_op(&m, OMNIA_DLNA_OP_PLAY);
    CHECK(m.has_uri && strcmp(m.uri, "http://a/2.mp3") == 0);
    CHECK(strcmp(m.uri_title, "B") == 0);
    CHECK(m.op == OMNIA_DLNA_OP_PLAY);

    /* Play → Stop: побеждает Stop; URI не теряется. */
    omnia_dlna_mailbox_set_op(&m, OMNIA_DLNA_OP_STOP);
    CHECK(m.op == OMNIA_DLNA_OP_STOP);
    CHECK(strcmp(m.uri, "http://a/2.mp3") == 0);

    /* Next отдельно от текущего URI. */
    CHECK(omnia_dlna_mailbox_set_uri(&m, "http://a/3.mp3", "C", true));
    CHECK(m.has_next && strcmp(m.next_uri, "http://a/3.mp3") == 0);
    CHECK(strcmp(m.uri, "http://a/2.mp3") == 0);

    omnia_dlna_mailbox_set_volume(&m, 250);
    CHECK(m.has_volume && m.volume == 100);
    omnia_dlna_mailbox_set_mute(&m, true);
    CHECK(m.has_mute && m.mute);

    CHECK(!omnia_dlna_mailbox_set_uri(&m, NULL, NULL, false));
}

static void test_volume_mapping(void)
{
    CHECK(omnia_dlna_volume_to_db(0) == -96.0f);
    CHECK(omnia_dlna_volume_to_db(100) == 0.0f);
    CHECK(omnia_dlna_volume_to_db(-5) == -96.0f);
    for (int v = 0; v <= 100; ++v) {
        CHECK(omnia_dlna_db_to_volume(omnia_dlna_volume_to_db(v)) == v);
    }
    CHECK(omnia_dlna_db_to_volume(-200.0f) == 0);
    CHECK(omnia_dlna_db_to_volume(10.0f) == 100);
}

static void test_action_response_and_escape(void)
{
    omnia_dlna_status_t st;
    memset(&st, 0, sizeof(st));
    st.transport = OMNIA_DLNA_TS_PLAYING;
    strcpy(st.uri, "http://n/a.mp3?x=1&y=2");
    st.volume = 37;

    char buf[OMNIA_DLNA_SOAP_OUT_CAP];
    int n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_TRANSPORT_INFO, &st,
                                             buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<CurrentTransportState>PLAYING</CurrentTransportState>") != NULL);
    CHECK(strstr(buf, "GetTransportInfoResponse") != NULL);

    n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_POSITION_INFO, &st,
                                         buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<TrackURI>http://n/a.mp3?x=1&amp;y=2</TrackURI>") != NULL);

    n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_VOLUME, &st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<CurrentVolume>37</CurrentVolume>") != NULL);
    CHECK(strstr(buf, "RenderingControl:1") != NULL);

    /* Маленький буфер — ошибка, а не обрыв XML. */
    char tiny[32];
    CHECK(omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_POSITION_INFO, &st,
                                           tiny, sizeof(tiny)) == -1);

    n = omnia_dlna_build_fault(401, "Invalid Action", buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<errorCode>401</errorCode>") != NULL);
}

static void test_description_and_scpd(void)
{
    char buf[2048];
    int n = omnia_dlna_build_description("4f6d6e69-6100-4000-8000-aabbccddeeff",
                                         "192.168.1.20", buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<friendlyName>OMNIA V-CORE</friendlyName>") != NULL);
    CHECK(strstr(buf, "/dlna/ctl/AVTransport") != NULL);
    CHECK(strstr(buf, "/dlna/ctl/RenderingControl") != NULL);
    CHECK(strstr(buf, "eventSubURL></eventSubURL>") != NULL);   /* GENA не объявлена */
    CHECK(omnia_dlna_scpd("AVTransport") != NULL);
    CHECK(omnia_dlna_scpd("ContentDirectory") == NULL);
}

static void test_ssdp(void)
{
    static const char msearch[] =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n"
        "st: ssdp:all\r\n\r\n";
    char st[96];
    CHECK(omnia_dlna_ssdp_parse_msearch(msearch, st, sizeof(st)));
    CHECK(strcmp(st, "ssdp:all") == 0);
    CHECK(omnia_dlna_ssdp_st_matches(st));
    CHECK(!omnia_dlna_ssdp_st_matches("urn:schemas-upnp-org:service:ContentDirectory:1"));
    CHECK(!omnia_dlna_ssdp_parse_msearch("NOTIFY * HTTP/1.1\r\n\r\n", st, sizeof(st)));

    char buf[1024];
    int n = omnia_dlna_ssdp_build_reply(st, "uuid-1", "http://192.168.1.20/dlna/description.xml",
                                        buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(buf, "USN: uuid:uuid-1::upnp:rootdevice") != NULL);

    n = omnia_dlna_ssdp_build_notify("ssdp:alive", "uuid-1",
                                     "http://192.168.1.20/dlna/description.xml", buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "NTS: ssdp:alive") != NULL);
    CHECK(strstr(buf, "NOTIFY * HTTP/1.1") != NULL);
}

static void test_radio_state_mapping(void)
{
    CHECK(omnia_dlna_transport_from_radio_name("playing") == OMNIA_DLNA_TS_PLAYING);
    CHECK(omnia_dlna_transport_from_radio_name("paused") == OMNIA_DLNA_TS_PAUSED);
    CHECK(omnia_dlna_transport_from_radio_name("buffering") == OMNIA_DLNA_TS_TRANSITIONING);
    CHECK(omnia_dlna_transport_from_radio_name("connecting") == OMNIA_DLNA_TS_TRANSITIONING);
    CHECK(omnia_dlna_transport_from_radio_name("stopped") == OMNIA_DLNA_TS_STOPPED);
    CHECK(omnia_dlna_transport_from_radio_name("error") == OMNIA_DLNA_TS_STOPPED);
    CHECK(omnia_dlna_transport_from_radio_name(NULL) == OMNIA_DLNA_TS_STOPPED);
}

static void test_json_bodies(void)
{
    char key[24];
    bool on = false;
    CHECK(omnia_dlna_parse_flag_body("{\"key\":\"takeover_en\",\"on\":true}", key, sizeof(key), &on));
    CHECK(strcmp(key, "takeover_en") == 0 && on);
    CHECK(omnia_dlna_parse_flag_body("{ \"key\" : \"dlna_en\", \"on\" : false }", key, sizeof(key), &on));
    CHECK(strcmp(key, "dlna_en") == 0 && !on);
    CHECK(!omnia_dlna_parse_flag_body("{\"key\":\"dlna_en\",\"on\":1}", key, sizeof(key), &on));
    CHECK(omnia_dlna_parse_on("{\"on\":true}", &on) && on);
    CHECK(!omnia_dlna_parse_on("{}", &on));
}

int main(void)
{
    test_parse_set_uri();
    test_parse_play_and_unknown();
    test_parse_rejects();
    test_volume_and_mute_args();
    test_gates();
    test_play_allowed_matrix();
    test_flags_independent_and_effective();
    test_mailbox_last_wins();
    test_volume_mapping();
    test_action_response_and_escape();
    test_description_and_scpd();
    test_ssdp();
    test_radio_state_mapping();
    test_json_bodies();

    if (g_fail != 0) {
        fprintf(stderr, "test_dlna_proto: %d FAILED, %d passed\n", g_fail, g_pass);
        return 1;
    }
    printf("test_dlna_proto: OK (%d checks)\n", g_pass);
    return 0;
}
