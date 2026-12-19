#include "omnia_radio_pacing.h"
#include <assert.h>
#include <stdio.h>

static void test_socket_read_len(void)
{
    const size_t ring_cap = 1536U * 1024U;
    const size_t max_read = 16384U;

    /* Пока свободно >= 16384 Б — всегда полная пачка 16384 Б без дробления на 4 КБ. */
    assert(omnia_radio_pace_read_len(ring_cap, max_read) == 16384U);
    assert(omnia_radio_pace_read_len(ring_cap / 4U, max_read) == 16384U);
    assert(omnia_radio_pace_read_len(ring_cap / 4U - 1U, max_read) == 16384U);
    assert(omnia_radio_pace_read_len(65536U, max_read) == 16384U);
    assert(omnia_radio_pace_read_len(16384U, max_read) == 16384U);

    /* Между MIN (1024) и max_read (16384): читаем ровно ring_free без блокировки. */
    assert(omnia_radio_pace_read_len(16383U, max_read) == 16383U);
    assert(omnia_radio_pace_read_len(8192U, max_read) == 8192U);
    assert(omnia_radio_pace_read_len(4096U, max_read) == 4096U);
    assert(omnia_radio_pace_read_len(2500U, max_read) == 2500U);
    assert(omnia_radio_pace_read_len(OMNIA_RADIO_PACE_MIN_BYTES, max_read) == 1024U);

    /* Почти полное (< 1024 Б) или полное кольцо: 0 (ждём 1 мс, не читаем). */
    assert(omnia_radio_pace_read_len(OMNIA_RADIO_PACE_MIN_BYTES - 1U, max_read) == 0U);
    assert(omnia_radio_pace_read_len(0U, max_read) == 0U);

    /* Граничные параметры: маленький max_read / ноль. */
    assert(omnia_radio_pace_read_len(ring_cap, 0U) == 0U);
    assert(omnia_radio_pace_read_len(2048U, 1500U) == 1500U);
}

static void test_ring_fill_target(void)
{
    const size_t ring_cap = 1536U * 1024U;

    /* Без лимита (FLAC/Opus/Vorbis): свободное место как есть. */
    assert(omnia_radio_pace_ring_free(ring_cap, 0U, 0U) == ring_cap);
    assert(omnia_radio_pace_ring_free(4096U, 100000U, 0U) == 4096U);

    /* MP3/AAC: цель 320 КиБ (диапазон 256-384 КиБ из ТЗ). */
    assert(OMNIA_RADIO_PACE_MP3_TARGET_BYTES == 320U * 1024U);

    /* Пустое кольцо: свободно ровно до цели (не все 1.5 МиБ). */
    assert(omnia_radio_pace_ring_free(ring_cap, 0U,
                                      OMNIA_RADIO_PACE_MP3_TARGET_BYTES)
           == 320U * 1024U);
    /* Цель достигнута/перевыполнена: 0 — сокет ждёт, декодер читает. */
    assert(omnia_radio_pace_ring_free(ring_cap - 320U * 1024U,
                                      320U * 1024U,
                                      OMNIA_RADIO_PACE_MP3_TARGET_BYTES) == 0U);
    assert(omnia_radio_pace_ring_free(ring_cap - 321U * 1024U,
                                      321U * 1024U,
                                      OMNIA_RADIO_PACE_MP3_TARGET_BYTES) == 0U);
    /* Под целью: остаток до цели, если он меньше физической свободы. */
    assert(omnia_radio_pace_ring_free(ring_cap - 300U * 1024U,
                                      300U * 1024U,
                                      OMNIA_RADIO_PACE_MP3_TARGET_BYTES)
           == 20U * 1024U);
    /* Физическая свобода меньше остатка до цели — берём физическую. */
    assert(omnia_radio_pace_ring_free(10U * 1024U, 100U * 1024U,
                                      OMNIA_RADIO_PACE_MP3_TARGET_BYTES)
           == 10U * 1024U);

    /* Композиция с pace_read_len: под целью — полная пачка 16 КиБ... */
    const size_t under = omnia_radio_pace_ring_free(
        ring_cap, 0U, OMNIA_RADIO_PACE_MP3_TARGET_BYTES);
    assert(omnia_radio_pace_read_len(under, 16384U) == 16384U);
    /* ...на цели — 0 (ждём, отдаём тик декодеру; сон сокета 50-150 мс). */
    const size_t at_target = omnia_radio_pace_ring_free(
        ring_cap - 320U * 1024U, 320U * 1024U,
        OMNIA_RADIO_PACE_MP3_TARGET_BYTES);
    assert(omnia_radio_pace_read_len(at_target, 16384U) == 0U);
    /* В хвосте под целью (< 16 КиБ до цели) — читаем ровно остаток. */
    const size_t tail = omnia_radio_pace_ring_free(
        4096U, 320U * 1024U - 4096U, OMNIA_RADIO_PACE_MP3_TARGET_BYTES);
    assert(tail == 4096U);
    assert(omnia_radio_pace_read_len(tail, 16384U) == 4096U);
}

static void test_redirect_loop_detection(void)
{
    const char *a = "https://motherearthradio.de/listen/motherearth/radio.flac";
    const char *b = "http://motherearthradio.de/listen/motherearth/radio.flac";
    const char *c = "https://stream.motherearthradio.de:8000/motherearth.flac";

    /* Обычные переходы и пустая история: не цикл. */
    assert(!omnia_radio_is_redirect_loop(NULL, a, b));
    assert(!omnia_radio_is_redirect_loop("", a, b));
    assert(!omnia_radio_is_redirect_loop(a, b, c));

    /* 1-шаговый цикл A -> A. */
    assert(omnia_radio_is_redirect_loop(NULL, a, a));
    assert(omnia_radio_is_redirect_loop(b, a, a));

    /* 2-шаговый цикл A -> B -> A (https <-> http). */
    assert(omnia_radio_is_redirect_loop(a, b, a));

    /* Защита от NULL / пустого next_url. */
    assert(!omnia_radio_is_redirect_loop(a, b, NULL));
    assert(!omnia_radio_is_redirect_loop(a, b, ""));
}

static void test_conn_confirm(void)
{
    omnia_radio_conn_confirm_t c;
    omnia_radio_conn_confirm_init(&c, 500000U);

    assert(!omnia_radio_conn_confirm_step(&c, 499999U, 10U, true));
    assert(!omnia_radio_conn_confirm_step(&c, 500000U, 25U, true));
    assert(!c.armed && !c.confirmed);

    assert(!omnia_radio_conn_confirm_step(&c, 501024U, 25U, true));
    assert(c.armed && !c.confirmed);

    assert(!omnia_radio_conn_confirm_step(&c, 520000U, 25U, true));
    assert(!c.confirmed);

    assert(!omnia_radio_conn_confirm_step(&c, 521000U, 26U, false));
    assert(!c.confirmed);

    assert(omnia_radio_conn_confirm_step(&c, 522000U, 26U, true));
    assert(c.confirmed);
    assert(!omnia_radio_conn_confirm_step(&c, 530000U, 27U, true));

    omnia_radio_conn_confirm_init(&c, 100U);
    assert(!omnia_radio_conn_confirm_step(&c, 101U, UINT32_MAX, true));
    assert(omnia_radio_conn_confirm_step(&c, 102U, 0U, true));

    omnia_radio_conn_confirm_init(NULL, 0U);
    assert(!omnia_radio_conn_confirm_step(NULL, 10U, 1U, true));
}

int main(void)
{
    assert(OMNIA_RADIO_PACE_MIN_BYTES == 1024U);
    assert(OMNIA_RADIO_PACE_DELAY_MS == 1U);
    test_socket_read_len();
    test_ring_fill_target();
    test_redirect_loop_detection();
    test_conn_confirm();
    puts("[OK] Radio 16 KB reads + ring fill target (MP3 320 KiB) + "
         "redirect loop detection + Auto-Heal confirm");
    return 0;
}
