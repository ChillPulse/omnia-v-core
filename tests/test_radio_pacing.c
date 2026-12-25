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

static void test_finite_stall_pause(void)
{
    /* Пользовательская пауза всегда паузирует 8-с таймер простоя. */
    assert(omnia_radio_stall_timer_should_pause(true, false, false, 0U));
    assert(omnia_radio_stall_timer_should_pause(true, true, false, 0U));
    assert(omnia_radio_stall_timer_should_pause(true, false, true, 5000U));

    /* Конечный трек (DLNA / .m4a / .mp4): паузируем при бэкпрешере/WAIT/full
     * ring либо при уже накопленных PCM-кадрах (проигрывание буфера). */
    assert(omnia_radio_stall_timer_should_pause(false, true, true, 0U));
    assert(omnia_radio_stall_timer_should_pause(false, true, false, 1U));
    assert(omnia_radio_stall_timer_should_pause(false, true, true, 24000U));

    /* Конечный трек реально завис: не пауза, кольцо не ждёт, PCM пуст -> не паузируем. */
    assert(!omnia_radio_stall_timer_should_pause(false, true, false, 0U));

    /* Живой эфир (!finite_track) без паузы: бэкпрешер/PCM>0 НЕ должны прятать
     * реальный 8-с обрыв входа (у живого эфира свой 10-с REBUF watchdog). */
    assert(!omnia_radio_stall_timer_should_pause(false, false, true, 50000U));
    assert(!omnia_radio_stall_timer_should_pause(false, false, false, 24000U));
    assert(!omnia_radio_stall_timer_should_pause(false, false, false, 0U));
}

static void test_live_rebuf_watchdog(void)
{
    assert(OMNIA_RADIO_SOCKET_RCVTIMEO_MAX_MS <= 4000U);
    assert(OMNIA_RADIO_LIVE_REBUF_STALL_TIMEOUT_US == (10LL * 1000000LL));

    const int64_t t0 = 1000000LL;
    omnia_radio_rebuf_wd_t wd;
    omnia_radio_rebuf_wd_init(&wd, t0);

    /* Обычная играющая станция (не REBUF) — не взводится. */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, false, 0U, false, t0));
    assert(!wd.active);

    /* Уже игравшая живая станция упала в REBUF (PCM == 0): старт отсчёта 10 с. */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 1000000LL));
    assert(wd.active);
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 10999999LL));

    /* Ровно 10 с подряд без единого нового байта и при PCM == 0 -> СРАБАТЫВАЕТ! */
    assert(omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 11000000LL));

    /* Пришёл 1 новый байт из сокета -> таймер сбрасывается! */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, true, t0 + 11500000LL));
    assert(!wd.active);
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 11600000LL));
    assert(wd.active);
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 21500000LL));
    assert(omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 21600000LL));

    /* Появился PCM > 0 -> таймер сбрасывается! */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 128U, false, t0 + 22000000LL));
    assert(!wd.active);
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 23000000LL));
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 32999999LL));
    assert(omnia_radio_rebuf_wd_step(&wd, false, false, true, true, 0U, false, t0 + 33000000LL));

    /* Конечный трек (DLNA / .m4a) НИКОГДА не рвётся этим watchdog'ом. */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, true, true, true, 0U, false, t0 + 40000000LL));
    assert(!omnia_radio_rebuf_wd_step(&wd, false, true, true, true, 0U, false, t0 + 60000000LL));

    /* Ещё не игравшая (!was_playing) или на паузе (paused) — не срабатывает. */
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, false, true, 0U, false, t0 + 70000000LL));
    assert(!omnia_radio_rebuf_wd_step(&wd, false, false, false, true, 0U, false, t0 + 90000000LL));
    assert(!omnia_radio_rebuf_wd_step(&wd, true, false, true, true, 0U, false, t0 + 100000000LL));
    assert(!omnia_radio_rebuf_wd_step(&wd, true, false, true, true, 0U, false, t0 + 120000000LL));
}

int main(void)
{
    assert(OMNIA_RADIO_PACE_MIN_BYTES == 1024U);
    assert(OMNIA_RADIO_PACE_DELAY_MS == 1U);
    test_socket_read_len();
    test_ring_fill_target();
    test_redirect_loop_detection();
    test_conn_confirm();
    test_finite_stall_pause();
    test_live_rebuf_watchdog();
    puts("[OK] Radio 16 KB reads + ring fill target (MP3 320 KiB) + "
         "redirect loop detection + Auto-Heal confirm + finite stall pause + 10s live REBUF watchdog");
    return 0;
}
