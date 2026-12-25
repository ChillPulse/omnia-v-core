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

static void test_http_read_timeout_classification(void)
{
    /* Non-blocking HTTP/TLS timeout: повторяем read на той же connection. */
    assert(omnia_radio_read_would_block(0, EAGAIN));
    assert(omnia_radio_read_would_block(-1, EAGAIN));
    assert(omnia_radio_read_would_block(0, EWOULDBLOCK));
    assert(omnia_radio_read_would_block(-1, EWOULDBLOCK));

    /* EOF, FIN/RST и прочие ошибки не являются временным timeout. */
    assert(!omnia_radio_read_would_block(0, 0));
    assert(!omnia_radio_read_would_block(-1, 0));
    assert(!omnia_radio_read_would_block(0, ECONNRESET));
    assert(!omnia_radio_read_would_block(-1, ECONNRESET));
    assert(!omnia_radio_read_would_block(-1, ETIMEDOUT));

    /* Положительный результат — данные получены даже при старом errno. */
    assert(!omnia_radio_read_would_block(1, EAGAIN));
    assert(!omnia_radio_read_would_block(4096, EWOULDBLOCK));
}

static void test_ring_fill_target(void)
{
    const size_t ring_cap = 1536U * 1024U;
    const size_t target = OMNIA_RADIO_PACE_MP3_TARGET_BYTES;

    /* Без лимита (FLAC/Opus/Vorbis): свободное место как есть. */
    assert(omnia_radio_pace_ring_free(ring_cap, 0U, 0U) == ring_cap);
    assert(omnia_radio_pace_ring_free(4096U, 100000U, 0U) == 4096U);

    /* MP3/AAC: accumulation ceiling 1 MiB, resume threshold 992 KiB. */
    assert(target == 1024U * 1024U);
    assert(OMNIA_RADIO_PACE_MP3_RESUME_BYTES == 992U * 1024U);
    assert(target - OMNIA_RADIO_PACE_MP3_RESUME_BYTES == 32U * 1024U);

    /* Пустое кольцо: свободно ровно до цели (не все 1.5 МиБ). */
    assert(omnia_radio_pace_ring_free(ring_cap, 0U, target) == target);
    /* Цель достигнута/перевыполнена: 0 — сокет ждёт, декодер читает. */
    assert(omnia_radio_pace_ring_free(ring_cap - target, target, target) == 0U);
    assert(omnia_radio_pace_ring_free(ring_cap - target - 1024U,
                                      target + 1024U, target) == 0U);
    /* Под целью: остаток до цели, если он меньше физической свободы. */
    assert(omnia_radio_pace_ring_free(ring_cap - (target - 20U * 1024U),
                                      target - 20U * 1024U, target)
           == 20U * 1024U);
    /* Физическая свобода меньше остатка до цели — берём физическую. */
    assert(omnia_radio_pace_ring_free(10U * 1024U, 100U * 1024U, target)
           == 10U * 1024U);

    /* Композиция с pace_read_len: под целью — полная пачка 16 КиБ... */
    const size_t under = omnia_radio_pace_ring_free(ring_cap, 0U, target);
    assert(omnia_radio_pace_read_len(under, 16384U) == 16384U);
    /* ...на цели — 0 (ждём, отдаём тик декодеру). */
    const size_t at_target = omnia_radio_pace_ring_free(
        ring_cap - target, target, target);
    assert(omnia_radio_pace_read_len(at_target, 16384U) == 0U);
    /* В хвосте под целью (< 16 КиБ до цели) — читаем ровно остаток. */
    const size_t tail = omnia_radio_pace_ring_free(
        4096U, target - 4096U, target);
    assert(tail == 4096U);
    assert(omnia_radio_pace_read_len(tail, 16384U) == 4096U);
}

static void test_pace_hysteresis(void)
{
    const size_t ring_cap = 1536U * 1024U;
    const size_t target = OMNIA_RADIO_PACE_MP3_TARGET_BYTES;
    const size_t resume = OMNIA_RADIO_PACE_MP3_RESUME_BYTES;
    omnia_radio_pace_gate_t gate;
    omnia_radio_pace_gate_init(&gate);

    assert(omnia_radio_pace_gate_step(&gate, 0U, target));
    assert(omnia_radio_pace_gate_step(&gate, target - 1U, target));
    assert(!omnia_radio_pace_gate_step(&gate, target, target));
    assert(gate.paused);
    /* После первого освободившегося байта пауза не снимается. */
    assert(!omnia_radio_pace_gate_step(&gate, target - 1U, target));
    assert(!omnia_radio_pace_gate_step(&gate, resume + 1U, target));
    /* Ровно 992 KiB — нижний порог гистерезиса, чтение разрешено. */
    assert(omnia_radio_pace_gate_step(&gate, resume, target));
    assert(!gate.paused);

    /* Освободившиеся 32 KiB забираются двумя обычными пачками по 16 KiB. */
    size_t used = resume;
    size_t room = omnia_radio_pace_ring_free(ring_cap - used, used, target);
    size_t len = omnia_radio_pace_read_len(room, 16384U);
    assert(room == 32U * 1024U && len == 16384U);
    used += len;
    assert(omnia_radio_pace_gate_step(&gate, used, target));
    room = omnia_radio_pace_ring_free(ring_cap - used, used, target);
    len = omnia_radio_pace_read_len(room, 16384U);
    assert(room == 16384U && len == 16384U);
    used += len;
    assert(used == target);
    assert(!omnia_radio_pace_gate_step(&gate, used, target));

    /* FLAC/Opus/Vorbis: target_fill=0 отключает гейт даже на полном кольце. */
    assert(omnia_radio_pace_gate_step(&gate, ring_cap, 0U));
    assert(!gate.paused);
    gate.paused = true;
    omnia_radio_pace_gate_init(&gate);
    assert(!gate.paused);
    assert(omnia_radio_pace_gate_step(NULL, ring_cap, target));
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
    test_http_read_timeout_classification();
    test_ring_fill_target();
    test_pace_hysteresis();
    test_redirect_loop_detection();
    test_conn_confirm();
    test_finite_stall_pause();
    test_live_rebuf_watchdog();
    puts("[OK] Radio 16 KB reads + HTTP/TLS EAGAIN classification + MP3/AAC 1024 KiB ceiling + "
         "32 KiB hysteresis + redirect loop detection + Auto-Heal confirm + finite stall pause + "
         "10s live REBUF watchdog");
    return 0;
}
