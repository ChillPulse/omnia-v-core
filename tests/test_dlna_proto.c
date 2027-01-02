/* Хост-тесты чистой логики DLNA DMR (раздел 5.4a):
 * SOAP/DIDL-разбор, таблица флагов, очередь «последняя побеждает»,
 * громкость, построение XML и SSDP. Без ESP-IDF. */

#include <stdio.h>
#include <string.h>

#include "omnia_dlna_proto.h"
#include "omnia_radio_parser.h"

/* URI трека DLNA не короче URL радио: тот же предел для очереди и радио. */
_Static_assert(OMNIA_DLNA_URI_CAP >= OMNIA_RADIO_URL_CAP, "DLNA URI cap < radio URL cap");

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

/* DIDL-метаданные трека целиком: title + artist раздельно, фолбэк
 * <upnp:artist> → <dc:creator> (в т.ч. пустой artist), обрезка пробелов. */
static void test_didl_meta_track(void)
{
    omnia_dlna_soap_req_t r;
    char title[OMNIA_DLNA_TITLE_CAP];
    char artist[OMNIA_DLNA_ARTIST_CAP];

    /* artist из <upnp:artist> (k_set_uri: Night & Day / Artist). */
    CHECK(omnia_dlna_soap_parse(k_set_uri, &r));
    CHECK(omnia_dlna_didl_meta(r.meta, title, sizeof(title), artist, sizeof(artist)));
    CHECK(strcmp(title, "Night & Day") == 0);
    CHECK(strcmp(artist, "Artist") == 0);

    /* NextURIMetaData: нет artist — берётся <dc:creator>. */
    const char next_creator[] =
        "<s:Body><u:SetNextAVTransportURI><InstanceID>0</InstanceID>"
        "<NextURI>http://phone/content/777</NextURI>"
        "<NextURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;Next Song&lt;/dc:title&gt;"
        "&lt;dc:creator&gt;Creator Name&lt;/dc:creator&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;"
        "</NextURIMetaData></u:SetNextAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(next_creator, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_NEXT_AV_URI);
    CHECK(omnia_dlna_didl_meta(r.meta, title, sizeof(title), artist, sizeof(artist)));
    CHECK(strcmp(title, "Next Song") == 0);
    CHECK(strcmp(artist, "Creator Name") == 0);

    /* Пустой <upnp:artist></upnp:artist> — тоже фолбэк на creator. */
    const char empty_artist[] =
        "<DIDL-Lite><item><dc:title>T</dc:title><upnp:artist></upnp:artist>"
        "<dc:creator>Fallback</dc:creator></item></DIDL-Lite>";
    CHECK(omnia_dlna_didl_meta(empty_artist, title, sizeof(title), artist, sizeof(artist)));
    CHECK(strcmp(title, "T") == 0);
    CHECK(strcmp(artist, "Fallback") == 0);

    /* artist в приоритете над creator, когда оба непусты; пробелы по краям
     * (pretty-DIDL) обрезаются. */
    const char both[] =
        "<DIDL-Lite><item><dc:title>  Spaced  </dc:title>"
        "<upnp:artist>\n Real Artist \t</upnp:artist>"
        "<dc:creator>Should Not Win</dc:creator></item></DIDL-Lite>";
    CHECK(omnia_dlna_didl_meta(both, title, sizeof(title), artist, sizeof(artist)));
    CHECK(strcmp(title, "Spaced") == 0);
    CHECK(strcmp(artist, "Real Artist") == 0);

    /* Только title / только artist / ничего; NULL-выходы допустимы. */
    const char only_title[] = "<item><dc:title>Solo</dc:title></item>";
    CHECK(omnia_dlna_didl_meta(only_title, title, sizeof(title), artist, sizeof(artist)));
    CHECK(strcmp(title, "Solo") == 0 && artist[0] == '\0');
    const char only_artist[] = "<item><upnp:artist>Singer</upnp:artist></item>";
    CHECK(omnia_dlna_didl_meta(only_artist, title, sizeof(title), artist, sizeof(artist)));
    CHECK(title[0] == '\0' && strcmp(artist, "Singer") == 0);
    CHECK(omnia_dlna_didl_meta(only_artist, NULL, 0U, artist, sizeof(artist)));
    CHECK(!omnia_dlna_didl_meta("<item></item>", title, sizeof(title), artist, sizeof(artist)));
    CHECK(title[0] == '\0' && artist[0] == '\0');
    CHECK(!omnia_dlna_didl_meta(NULL, title, sizeof(title), artist, sizeof(artist)));

    /* Mailbox: мета текущего и следующего трека живут раздельно,
     * старый set_uri (без artist) очищает исполнителя. */
    omnia_dlna_mailbox_t mb;
    omnia_dlna_mailbox_init(&mb);
    CHECK(omnia_dlna_mailbox_set_uri_meta(&mb, "http://p/1", "Song One", "Artist One", false));
    CHECK(strcmp(mb.uri_title, "Song One") == 0);
    CHECK(strcmp(mb.uri_artist, "Artist One") == 0);
    CHECK(omnia_dlna_mailbox_set_uri_meta(&mb, "http://p/2", "Song Two", "Artist Two", true));
    CHECK(strcmp(mb.next_title, "Song Two") == 0);
    CHECK(strcmp(mb.next_artist, "Artist Two") == 0);
    CHECK(strcmp(mb.uri_artist, "Artist One") == 0);   /* next не затирает текущий */
    CHECK(omnia_dlna_mailbox_set_uri(&mb, "http://p/3", "Song Three", false));
    CHECK(strcmp(mb.uri_title, "Song Three") == 0);
    CHECK(mb.uri_artist[0] == '\0');                   /* wrapper без artist — пусто */
}

/* Штатный сброс Symfonium: самозакрывающийся элемент действия и пустые аргументы.
 * Это не ошибка: разбор успешен, URI пуст (очистка), отказа нет. */
static void test_clear_uri_is_reset(void)
{
    omnia_dlna_soap_req_t r;

    const char selfclose[] =
        "<s:Envelope xmlns:s=\"http://xmlsoap.org\" s:encodingStyle=\"http://xmlsoap.org\">"
        "<s:Body><u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/>"
        "</s:Body></s:Envelope>";
    CHECK(omnia_dlna_soap_parse(selfclose, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(!r.has_uri);                         /* нет URI → HTTP-слой очищает, не 402 */

    const char empty_cur[] =
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID>"
        "<CurrentURI></CurrentURI></u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(empty_cur, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(r.has_uri && r.uri[0] == '\0');

    const char empty_next[] =
        "<s:Body><u:SetNextAVTransportURI><InstanceID>0</InstanceID>"
        "<NextURI></NextURI></u:SetNextAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(empty_next, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_NEXT_AV_URI);
    CHECK(r.has_uri && r.uri[0] == '\0');

    const char selfclose_next[] =
        "<s:Body><u:SetNextAVTransportURI xmlns:u=\"urn:x\"/></s:Body>";
    CHECK(omnia_dlna_soap_parse(selfclose_next, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_NEXT_AV_URI);
    CHECK(!r.has_uri);

    /* Очередь: пустой NextURI принимается mailbox'ом как очистка (has_next, пустой URI). */
    omnia_dlna_mailbox_t mb;
    omnia_dlna_mailbox_init(&mb);
    CHECK(omnia_dlna_mailbox_set_uri(&mb, "", "", true));
    CHECK(mb.has_next && mb.next_uri[0] == '\0');
    CHECK(!mb.has_uri);
    CHECK(omnia_dlna_mailbox_set_uri(&mb, "", "", false));
    CHECK(mb.has_uri && mb.uri[0] == '\0');
}

/* Запасной URL из <res protocolInfo="...">URL</res> при пустом или отсутствующем CurrentURI. */
static void test_res_url_fallback(void)
{
    omnia_dlna_soap_req_t r;

    /* 1. Пустой CurrentURI; DIDL-Lite экранирован в CurrentURIMetaData → URL из <res>. */
    const char esc[] =
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID>"
        "<CurrentURI></CurrentURI>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;title&gt;T&lt;/title&gt;"
        "&lt;res protocolInfo=&quot;http-get:*:audio/flac:*&quot;&gt;http://nas:8200/a.flac&lt;/res&gt;"
        "&lt;/item&gt;&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(esc, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(r.has_uri && strcmp(r.uri, "http://nas:8200/a.flac") == 0);

    /* 2. CurrentURI отсутствует; <res> в сыром конверте, https и &amp; декодируется. */
    const char raw[] =
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID></u:SetAVTransportURI>"
        "<item><res protocolInfo=\"http-get:*:audio/mpeg:*\">https://nas/b.mp3?x=1&amp;y=2</res>"
        "</item></s:Body>";
    CHECK(omnia_dlna_soap_parse(raw, &r));
    CHECK(r.has_uri && strcmp(r.uri, "https://nas/b.mp3?x=1&y=2") == 0);

    /* 3. Не-http схема и элемент <resource> не дают URI: остаётся пустая очистка. */
    const char nores[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI></CurrentURI>"
        "<resource>http://x/y</resource><res>file:///tmp/a</res>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(nores, &r));
    CHECK(r.has_uri && r.uri[0] == '\0');

    /* 4. Непустой CurrentURI приоритетнее <res>. */
    const char prio[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>http://nas/c.flac</CurrentURI>"
        "<res>http://nas/d.flac</res></u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(prio, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/c.flac") == 0);

    /* 5. Нет ни CurrentURI, ни <res>: URI не выставлен (пустой сброс в HTTP-слое). */
    const char none[] =
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID></u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(none, &r));
    CHECK(!r.has_uri);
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
    CHECK(omnia_dlna_soap_parse(bad_ent, &r));          /* URI терпим к сущностям */
    CHECK(strcmp(r.uri, "a&bogus;b") == 0);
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
    strcpy(st.title, "Song A");
    strcpy(st.artist, "Artist A");
    st.next_set = true;
    strcpy(st.next_uri, "http://n/next.mp3");
    strcpy(st.next_title, "Song B");
    strcpy(st.next_artist, "Artist B");
    st.volume = 37;
    st.mute = true;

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

    n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_MEDIA_INFO, &st,
                                         buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<CurrentURI>http://n/a.mp3?x=1&amp;y=2</CurrentURI>") != NULL);
    CHECK(strstr(buf, "<NextURI>http://n/next.mp3</NextURI>") != NULL);

    n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_VOLUME, &st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<CurrentVolume>37</CurrentVolume>") != NULL);
    CHECK(strstr(buf, "RenderingControl:1") != NULL);

    n = omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_MUTE, &st, buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<CurrentMute>1</CurrentMute>") != NULL);

    /* Маленький буфер — ошибка, а не обрыв XML. */
    char tiny[32];
    CHECK(omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_POSITION_INFO, &st,
                                           tiny, sizeof(tiny)) == -1);

    n = omnia_dlna_build_fault(401, "Invalid Action", buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<errorCode>401</errorCode>") != NULL);
}

/* MediaRenderer — потребитель: BubbleUPnP/Symfonium ищут MIME в Sink, не Source. */
static void test_protocol_info_sink(void)
{
    const char request[] =
        "<s:Body><u:GetProtocolInfo xmlns:u=\"urn:schemas-upnp-org:service:ConnectionManager:1\"/>"
        "</s:Body>";
    omnia_dlna_soap_req_t r;
    CHECK(omnia_dlna_soap_parse(request, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_GET_PROTOCOL_INFO);

    omnia_dlna_status_t st = { 0 };  /* ещё нет трека или используется прошлый снимок */
    char buf[OMNIA_DLNA_SOAP_OUT_CAP];
    const int n = omnia_dlna_build_action_response(r.action, &st, buf, sizeof(buf));
    CHECK(n > 0 && (size_t)n == strlen(buf));
    CHECK(strstr(buf, "GetProtocolInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:ConnectionManager:1\"") != NULL);
    CHECK(strstr(buf, "<Source></Source>") != NULL);
    CHECK(strstr(buf,
                 "<Sink>http-get:*:audio/mpeg:*,http-get:*:audio/flac:*,"
                 "http-get:*:audio/mp4:*,http-get:*:audio/aac:*,"
                 "http-get:*:audio/ogg:*,http-get:*:audio/wav:*,http-get:*:*:*</Sink>") != NULL);
    CHECK(strstr(buf, "</u:GetProtocolInfoResponse></s:Body></s:Envelope>") != NULL);

    /* Остальные read-only методы ConnectionManager тоже строят SOAP-ответ. */
    CHECK(omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_CONNECTION_IDS,
                                           &st, buf, sizeof(buf)) > 0);
    CHECK(strstr(buf, "<ConnectionIDs>0</ConnectionIDs>") != NULL);
    CHECK(omnia_dlna_build_action_response(OMNIA_DLNA_ACT_GET_CONNECTION_INFO,
                                           &st, buf, sizeof(buf)) > 0);
    CHECK(strstr(buf, "<Direction>Input</Direction>") != NULL);
}

/* Проверяем аргумент внутри конкретного действия, а не одноимённый выходной
 * CurrentURI в GetMediaInfo: именно отсутствие входного CurrentURI давало
 * SetAVTransportURI без URL при построении запроса контроллером по SCPD. */
static bool scpd_has_arg(const char *xml, const char *action, const char *name,
                         const char *dir, const char *state)
{
    char action_tag[96];
    char arg_tag[240];
    int n = snprintf(action_tag, sizeof(action_tag),
                     "<action><name>%s</name><argumentList>", action);
    if (n < 0 || (size_t)n >= sizeof(action_tag)) return false;
    n = snprintf(arg_tag, sizeof(arg_tag),
                 "<argument><name>%s</name><direction>%s</direction>"
                 "<relatedStateVariable>%s</relatedStateVariable></argument>",
                 name, dir, state);
    if (n < 0 || (size_t)n >= sizeof(arg_tag)) return false;
    const char *start = strstr(xml, action_tag);
    if (!start) return false;
    const char *end = strstr(start, "</argumentList></action>");
    const char *arg = strstr(start, arg_tag);
    return end != NULL && arg != NULL && arg < end;
}

/* Все рекламируемые действия описывают параметры, даже опросы без in-args. */
static void check_scpd_actions(const char *xml)
{
    const char *p = xml;
    while ((p = strstr(p, "<action>")) != NULL) {
        const char *end = strstr(p, "</action>");
        CHECK(end != NULL);
        if (!end) return;
        const char *args = strstr(p, "<argumentList>");
        const char *close = args ? strstr(args, "</argumentList>") : NULL;
        CHECK(args != NULL && args < end && close != NULL && close < end);
        p = end + sizeof("</action>") - 1U;
    }
}

/* Каждая ссылка аргумента указывает на объявленную stateVariable того же сервиса. */
static void check_scpd_state_refs(const char *xml)
{
    const char *p = xml;
    const char tag[] = "<relatedStateVariable>";
    while ((p = strstr(p, tag)) != NULL) {
        p += sizeof(tag) - 1U;
        const char *end = strstr(p, "</relatedStateVariable>");
        CHECK(end != NULL);
        if (!end) return;
        char decl[120];
        const int n = snprintf(decl, sizeof(decl),
                               "<stateVariable sendEvents=\"no\"><name>%.*s</name>",
                               (int)(end - p), p);
        CHECK(n > 0 && (size_t)n < sizeof(decl) && strstr(xml, decl) != NULL);
        p = end;
    }
}

static void test_scpd_action_arguments(void)
{
    const char *av = omnia_dlna_scpd("AVTransport");
    const char *rc = omnia_dlna_scpd("RenderingControl");
    const char *cm = omnia_dlna_scpd("ConnectionManager");
    CHECK(av != NULL && rc != NULL && cm != NULL);
    if (!av || !rc || !cm) return;

    /* dd6045f объявлял все три входных аргумента SetAVTransportURI;
     * в #87 осталось только имя действия — запросы с телефона стали пустыми. */
    CHECK(scpd_has_arg(av, "SetAVTransportURI", "InstanceID", "in", "A_ARG_TYPE_InstanceID"));
    CHECK(scpd_has_arg(av, "SetAVTransportURI", "CurrentURI", "in", "AVTransportURI"));
    CHECK(scpd_has_arg(av, "SetAVTransportURI", "CurrentURIMetaData", "in", "AVTransportURIMetaData"));
    CHECK(scpd_has_arg(av, "SetNextAVTransportURI", "NextURI", "in", "NextAVTransportURI"));
    CHECK(scpd_has_arg(av, "SetNextAVTransportURI", "NextURIMetaData", "in", "NextAVTransportURIMetaData"));
    CHECK(scpd_has_arg(av, "Play", "Speed", "in", "A_ARG_TYPE_TransportPlaySpeed"));
    CHECK(scpd_has_arg(av, "Stop", "InstanceID", "in", "A_ARG_TYPE_InstanceID"));
    CHECK(scpd_has_arg(av, "GetTransportInfo", "CurrentTransportState", "out", "TransportState"));
    CHECK(scpd_has_arg(av, "GetPositionInfo", "TrackURI", "out", "CurrentTrackURI"));
    CHECK(scpd_has_arg(av, "GetMediaInfo", "CurrentURI", "out", "AVTransportURI"));
    CHECK(!scpd_has_arg(av, "SetAVTransportURI", "CurrentURI", "out", "AVTransportURI"));
    CHECK(strstr(av, "<action><name>SetAVTransportURI</name></action>") == NULL);
    CHECK(strstr(av, "<name>Seek</name>") == NULL);  /* не рекламировать неподдерживаемое */

    CHECK(scpd_has_arg(rc, "SetVolume", "DesiredVolume", "in", "Volume"));
    CHECK(scpd_has_arg(rc, "SetMute", "DesiredMute", "in", "Mute"));
    CHECK(scpd_has_arg(rc, "GetVolume", "CurrentVolume", "out", "Volume"));
    CHECK(scpd_has_arg(cm, "GetProtocolInfo", "Sink", "out", "SinkProtocolInfo"));
    CHECK(scpd_has_arg(cm, "GetProtocolInfo", "Source", "out", "SourceProtocolInfo"));
    CHECK(scpd_has_arg(cm, "GetCurrentConnectionInfo", "ConnectionID", "in", "A_ARG_TYPE_ConnectionID"));

    CHECK(strstr(av, "<allowedValue>1</allowedValue>") != NULL);  /* Play/Speed */
    CHECK(strstr(rc, "<allowedValue>Master</allowedValue>") != NULL);
    for (size_t i = 0U; i < 3U; ++i) {
        const char *xml = (i == 0U) ? av : (i == 1U ? rc : cm);
        CHECK(strstr(xml, "<stateVariable sendEvents=\"yes\">") == NULL);
        check_scpd_actions(xml);
        check_scpd_state_refs(xml);
    }
}

static void test_description_and_scpd(void)
{
    char buf[2048];
    int n = omnia_dlna_build_description("4f6d6e69-6100-4000-8000-aabbccddeeff",
                                         "192.168.1.20", buf, sizeof(buf));
    CHECK(n > 0);
    CHECK(strstr(buf, "<friendlyName>OMNIA V-CORE</friendlyName>") != NULL);
    CHECK(strstr(buf, "<SCPDURL>/dlna/AVTransport.xml</SCPDURL>") != NULL);
    CHECK(strstr(buf, "<controlURL>/dlna/ctl/AVTransport</controlURL>") != NULL);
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

/* Числовые XML-сущности (контроллеры кодируют кириллицу и & так): &#NNN; и &#xHHH;. */
static void test_numeric_entities(void)
{
    omnia_dlna_soap_req_t r;
    const char numeric[] =
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID>"
        "<CurrentURI>http://nas/a.flac?x=1&#x26;y=2&#38;z=3</CurrentURI>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;"
        "&#1047;&#x434;&#x0410;&#1077;&#x26;</dc:title&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;"
        "</CurrentURIMetaData></u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(numeric, &r));
    CHECK(strcmp(r.uri, "http://nas/a.flac?x=1&y=2&z=3") == 0);
    CHECK(r.has_meta);
    /* З (U+0417) = D0 97, д (U+0434) = D0 B4, А (U+0410) = D0 90, е (U+0435) = D0 B5 */
    CHECK(strstr(r.meta, "\xD0\x97\xD0\xB4\xD0\x90\xD0\xB5&") != NULL);

    /* Четырёхбайтная точка U+1F3B5 (♫) → F0 9F8EB5 в UTF-8. */
    const char emoji[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>a</CurrentURI>"
        "<CurrentURIMetaData>&#x1F3B5;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(emoji, &r));
    CHECK(r.has_meta);
    CHECK(strcmp(r.meta, "\xF0\x9F\x8E\xB5") == 0);

    /* Невалидная числовая сущность в URI — литерал, а не ошибка (strict = false). */
    const char zero[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>a&#0;b</CurrentURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(zero, &r));
    CHECK(strcmp(r.uri, "a&#0;b") == 0);
    const char surrogate[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>a&#xD800;b</CurrentURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(surrogate, &r));
    CHECK(strcmp(r.uri, "a&#xD800;b") == 0);
    const char overflow[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>a&#x110000;b</CurrentURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(overflow, &r));
    CHECK(strcmp(r.uri, "a&#x110000;b") == 0);
}

/* Метаданные не срывают SetAVTransportURI: гигантские, с плохой сущностью, с голым &. */
static void test_meta_best_effort(void)
{
    static char body[OMNIA_DLNA_SOAP_BODY_CAP];
    static char filler[3500];
    memset(filler, 'x', sizeof(filler) - 1U);
    filler[sizeof(filler) - 1U] = '\0';

    /* 1. Метаданные 3500 Б (больше meta-буфера 1024) — URI разобран, meta отброшена. */
    snprintf(body, sizeof(body),
             "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID>"
             "<CurrentURI>http://nas/big.flac</CurrentURI>"
             "<CurrentURIMetaData>%s</CurrentURIMetaData>"
             "</u:SetAVTransportURI></s:Body>", filler);
    omnia_dlna_soap_req_t r;
    CHECK(omnia_dlna_soap_parse(body, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/big.flac") == 0);
    CHECK(!r.has_meta);
    CHECK(r.meta[0] == '\0');

    /* 2. Метаданные с нестандартной сущностью — тоже best-effort, URI на месте. */
    const char bad_meta[] =
        "<s:Body><u:SetNextAVTransportURI><NextURI>http://nas/next.mp3</NextURI>"
        "<NextURIMetaData>&lt;item&gt;&nbsp;&lt;/item&gt;</NextURIMetaData>"
        "</u:SetNextAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(bad_meta, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_NEXT_AV_URI);
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/next.mp3") == 0);
    /* Нестандартная сущность в meta остаётся литералом (не ломает URI). */
    CHECK(r.has_meta && strstr(r.meta, "&nbsp;") != NULL);

    /* 3. Голый & в метаданных остаётся литералом (как в DIDL-Lite контроллеров). */
    const char bare_amp[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>http://nas/a.mp3</CurrentURI>"
        "<CurrentURIMetaData>&lt;dc:title&gt;A & B&lt;/dc:title&gt;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(bare_amp, &r));
    CHECK(r.has_meta);
    CHECK(strstr(r.meta, "A & B") != NULL);

    /* 4. Метаданные с числовой сущностью вне допустимых — best-effort, URI цел. */
    const char bad_num[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>http://nas/b.mp3</CurrentURI>"
        "<CurrentURIMetaData>&#xFFFFFFFF;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(bad_num, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/b.mp3") == 0);
    CHECK(r.has_meta && strstr(r.meta, "&#xFFFFFFFF;") != NULL);

    /* 5. Тело, обрезанное посреди метаданных (после сброса хвоста в HTTP-слое):
     *    URI уже в буфере — разбирается; обрезанный URI без '<' — ошибка. */
    const char cut_meta[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>http://nas/c.mp3</CurrentURI>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item";
    CHECK(omnia_dlna_soap_parse(cut_meta, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/c.mp3") == 0);
    CHECK(!r.has_meta);
    const char cut_uri[] =
        "<s:Body><u:SetAVTransportURI><CurrentURI>http://nas/d.mp3";
    CHECK(!omnia_dlna_soap_parse(cut_uri, &r));
}

/* Symfonium: метаданные до URI, неэкранированный & в query, percent-encoded кириллица,
 * числовые сущности; URL длиной почти на весь предел; тело больше прежнего 4 КиБ. */
static void test_symfonium_setavtransporturi(void)
{
    omnia_dlna_soap_req_t r;
    static char body[OMNIA_DLNA_SOAP_BODY_CAP];

    const char sym[] =
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
        "<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;"
        "&#1055;&#1077;&#1089;&#1085;&#1103;&lt;/dc:title&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;"
        "</CurrentURIMetaData>"
        "<CurrentURI>http://192.168.1.20:8200/MediaItems/"
        "%D0%9F%D0%B5%D1%81%D0%BD%D1%8F.flac?token=ab12&lang=ru</CurrentURI>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    CHECK(omnia_dlna_soap_parse(sym, &r));
    CHECK(r.action == OMNIA_DLNA_ACT_SET_AV_URI);
    CHECK(r.has_uri);
    CHECK(strcmp(r.uri, "http://192.168.1.20:8200/MediaItems/"
                        "%D0%9F%D0%B5%D1%81%D0%BD%D1%8F.flac?token=ab12&lang=ru") == 0);
    CHECK(r.has_meta && strstr(r.meta, "\xD0\x9F\xD0\xB5\xD1\x81\xD0\xBD\xD1\x8F") != NULL);

    /* Неэкранированный & проходит и через очередь (mailbox), без обрезания. */
    omnia_dlna_mailbox_t mb;
    omnia_dlna_mailbox_init(&mb);
    CHECK(omnia_dlna_mailbox_set_uri(&mb, r.uri, "Песня", false));
    CHECK(strcmp(mb.uri, r.uri) == 0);

    /* Длинный percent-encoded кириллический URL (~1014 Б) укладывается в URI_CAP = 1024. */
    char longuri[OMNIA_DLNA_URI_CAP];
    size_t n = (size_t)snprintf(longuri, sizeof(longuri), "http://nas.local/a/");
    for (int i = 0; i < 33; ++i) {
        n += (size_t)snprintf(longuri + n, sizeof(longuri) - n, "%%D0%%9F%%D0%%B5%%D1%%81%%D0%%BD%%D1%%8F");
    }
    n += (size_t)snprintf(longuri + n, sizeof(longuri) - n, ".flac");
    CHECK(n < OMNIA_DLNA_URI_CAP);
    snprintf(body, sizeof(body),
             "<s:Body><u:SetAVTransportURI><CurrentURI>%s&amp;x=1</CurrentURI>"
             "</u:SetAVTransportURI></s:Body>", longuri);
    CHECK(omnia_dlna_soap_parse(body, &r));
    CHECK(r.has_uri && strlen(r.uri) == n + 4U);       /* + "&x=1" */
    CHECK(strncmp(r.uri, "http://nas.local/a/%D0%9F", 25) == 0);
    CHECK(omnia_dlna_mailbox_set_uri(&mb, r.uri, "", false));

    /* URI длиннее предела — отказ с причиной uri_parse (не молчаливое обрезание). */
    static char huge[OMNIA_DLNA_URI_CAP + 200];
    memset(huge, 'a', sizeof(huge) - 1U);
    huge[sizeof(huge) - 1U] = '\0';
    snprintf(body, sizeof(body),
             "<s:Body><u:SetAVTransportURI><CurrentURI>%s</CurrentURI>"
             "</u:SetAVTransportURI></s:Body>", huge);
    CHECK(!omnia_dlna_soap_parse(body, &r));
    CHECK(r.err != NULL && strcmp(r.err, "uri_parse") == 0);

    /* Тело ~4.4 КиБ с метаданными до URI (прежний предел 4096 его бы отверг). */
    char *big = body;
    size_t pos = (size_t)snprintf(big, sizeof(body),
                                  "<s:Body><u:SetAVTransportURI><CurrentURIMetaData>");
    for (int i = 0; i < 600; ++i) {
        pos += (size_t)snprintf(big + pos, sizeof(body) - pos, "&#1047;");
    }
    snprintf(big + pos, sizeof(body) - pos,
             "</CurrentURIMetaData><CurrentURI>http://nas/big.flac?a=1&b=2</CurrentURI>"
             "</u:SetAVTransportURI></s:Body>");
    CHECK(strlen(big) > 4096U);
    CHECK(omnia_dlna_soap_parse(big, &r));
    CHECK(strcmp(r.uri, "http://nas/big.flac?a=1&b=2") == 0);

    /* Причина по умолчанию для тела без Body — body_parse. */
    CHECK(!omnia_dlna_soap_parse("<x>no body</x>", &r));
    CHECK(r.err != NULL && strcmp(r.err, "body_parse") == 0);
}

/* Регистр имён тегов, порядок полей и NUL в теле: CurrentURI не должен теряться. */
static void test_case_order_nul(void)
{
    omnia_dlna_soap_req_t r;
    static char body[OMNIA_DLNA_SOAP_BODY_CAP];

    /* 1. Регистронезависимо и с префиксом: <currentURI>, <CURRENTURI>, <u:currentUri>. */
    const char lower[] =
        "<s:Body><u:SetAVTransportURI><instanceid>0</instanceid>"
        "<currentURI>http://nas/lower.flac</currentURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(lower, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/lower.flac") == 0);

    const char upper[] =
        "<s:Body><u:SetAVTransportURI><CURRENTURI>http://nas/upper.flac</CURRENTURI>"
        "</u:SetAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(upper, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/upper.flac") == 0);

    const char prefixed[] =
        "<s:Body><u:SetNextAVTransportURI><n:nextuRI>http://nas/next.mp3</n:nextuRI>"
        "</u:SetNextAVTransportURI></s:Body>";
    CHECK(omnia_dlna_soap_parse(prefixed, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/next.mp3") == 0);

    /* 2. CurrentURI вне элемента действия (раньше него в конверте) — находится
     *    запасным проходом по всему конверту. */
    const char outside[] =
        "<s:Envelope><CurrentURI>http://nas/outside.flac</CurrentURI>"
        "<s:Body><u:SetAVTransportURI><InstanceID>0</InstanceID>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    CHECK(omnia_dlna_soap_parse(outside, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/outside.flac") == 0);

    /* 3. CurrentURI после метаданных больше 8 КиБ (но в пределах 16 КиБ). */
    size_t pos = (size_t)snprintf(body, sizeof(body),
                                  "<s:Body><u:SetAVTransportURI><CurrentURIMetaData>");
    for (int i = 0; i < 9000; ++i) body[pos++] = 'm';
    body[pos] = '\0';
    pos += (size_t)snprintf(body + pos, sizeof(body) - pos,
                            "</CurrentURIMetaData><CurrentURI>http://nas/after8k.flac</CurrentURI>"
                            "</u:SetAVTransportURI></s:Body>");
    CHECK(strlen(body) > 8192U && strlen(body) < OMNIA_DLNA_SOAP_BODY_CAP);
    CHECK(omnia_dlna_soap_parse(body, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/after8k.flac") == 0);
    CHECK(!r.has_meta);                       /* 9000 Б метаданных — best-effort, отброшены */

    /* 4. Тело ~15 КиБ: всё ещё в пределах буфера, URI на месте. */
    pos = (size_t)snprintf(body, sizeof(body),
                           "<s:Body><u:SetAVTransportURI><CurrentURIMetaData>");
    for (int i = 0; i < 15000; ++i) body[pos++] = 'm';
    body[pos] = '\0';
    pos += (size_t)snprintf(body + pos, sizeof(body) - pos,
                            "</CurrentURIMetaData><CurrentURI>http://nas/15k.flac</CurrentURI>"
                            "</u:SetAVTransportURI></s:Body>");
    CHECK(strlen(body) < OMNIA_DLNA_SOAP_BODY_CAP);
    CHECK(omnia_dlna_soap_parse(body, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/15k.flac") == 0);

    /* 5. NUL-байт внутри тела (до CurrentURI): без очистки разбор обрывается по strlen. */
    static char raw[512];
    memset(raw, 0, sizeof(raw));
    const char part1[] = "<s:Body><u:SetAVTransportURI><CurrentURIMetaData>abc";
    const char part2[] = "</CurrentURIMetaData><CurrentURI>http://nas/nul.flac</CurrentURI>"
                         "</u:SetAVTransportURI></s:Body>";
    const size_t p1 = sizeof(part1) - 1U;
    memcpy(raw, part1, p1);
    raw[p1] = '\0';                            /* NUL посреди метаданных */
    memcpy(raw + p1 + 1U, part2, sizeof(part2));
    const size_t total = p1 + 1U + sizeof(part2) - 1U;
    CHECK(omnia_dlna_soap_parse(raw, &r) && !r.has_uri);  /* до очистки: обрыв по NUL */
    omnia_dlna_soap_sanitize(raw, total);
    CHECK(omnia_dlna_soap_parse(raw, &r));
    CHECK(r.has_uri && strcmp(r.uri, "http://nas/nul.flac") == 0);
}

int main(void)
{
    test_parse_set_uri();
    test_didl_meta_track();
    test_parse_play_and_unknown();
    test_parse_rejects();
    test_numeric_entities();
    test_meta_best_effort();
    test_symfonium_setavtransporturi();
    test_case_order_nul();
    test_volume_and_mute_args();
    test_gates();
    test_play_allowed_matrix();
    test_flags_independent_and_effective();
    test_mailbox_last_wins();
    test_clear_uri_is_reset();
    test_res_url_fallback();
    test_volume_mapping();
    test_action_response_and_escape();
    test_protocol_info_sink();
    test_scpd_action_arguments();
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
