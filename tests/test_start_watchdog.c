/*
 * test_start_watchdog.c — хост-тест omnia_start_watchdog.h (Stage-2 §5.4):
 * жёсткий потолок 10 с, окно прогресса 6 с с перезаводом по росту,
 * ровно одно быстрое переподключение, снятие капа после старта звука.
 * Все временные константы — микросекунды.
 */
#include "omnia_start_watchdog.h"

#include <stdio.h>

static int failures = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static void test_not_armed_no_action(void)
{
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    CHECK(omnia_start_wd_tick(&w, 999999999) == OMNIA_WD_OK,
          "до arm() кап не работает");
    CHECK(omnia_start_wd_tick(&w, OMNIA_START_TIMEOUT_US * 2) == OMNIA_WD_OK,
          "до arm() даже через много времени OK");
}

static void test_hard_cap_10s(void)
{
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 1000);
    /* Держим окно прогресса живым, чтобы проверить именно потолок. */
    omnia_start_wd_progress(&w, 1, 0, 1000 + 5000000); /* окно -> 11 001 000 */
    CHECK(omnia_start_wd_tick(&w, 1000 + 9999999) == OMNIA_WD_OK,
          "9.999 с — ещё OK");
    CHECK(omnia_start_wd_tick(&w, 1000 + OMNIA_START_TIMEOUT_US) == OMNIA_WD_EXPIRED,
          "10 с — EXPIRED");
    CHECK(omnia_start_wd_tick(&w, 1000 + OMNIA_START_TIMEOUT_US + 5000000) ==
              OMNIA_WD_EXPIRED,
          "дальше тоже EXPIRED");
}

static void test_arm_idempotent(void)
{
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 1000);
    omnia_start_wd_arm(&w, 7000); /* повторный байт не сдвигает потолок */
    CHECK(w.session_start_us == 1000, "arm() однократный");
    CHECK(omnia_start_wd_tick(&w, 1000 + OMNIA_START_TIMEOUT_US) == OMNIA_WD_EXPIRED,
          "потолок от первого arm()");
}

static void test_stall_window_follows_progress(void)
{
    omnia_start_wd_t w;
    /* Окно взведено при arm(): STALL ровно на 6 с. */
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 0);
    CHECK(omnia_start_wd_tick(&w, OMNIA_STALL_WINDOW_US - 1) == OMNIA_WD_OK,
          "5.999 с — OK");
    CHECK(omnia_start_wd_tick(&w, OMNIA_STALL_WINDOW_US) == OMNIA_WD_STALL,
          "6 с — STALL");

    /* Медленный сервер: pcm растёт — дедлайн сдвигается (окно < капа). */
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 0);
    omnia_start_wd_progress(&w, 10, 0, 1000000); /* окно -> 7 000 000 */
    CHECK(omnia_start_wd_tick(&w, 6999999) == OMNIA_WD_OK, "прогресс сдвинул окно");
    omnia_start_wd_progress(&w, 11, 0, 3000000); /* -> 9 000 000 */
    CHECK(omnia_start_wd_tick(&w, 8999999) == OMNIA_WD_OK, "второй рост снова сдвинул");
    CHECK(omnia_start_wd_tick(&w, 9000000) == OMNIA_WD_STALL, "STALL ровно на дедлайне");

    /* Рост compressed-кольца тоже считается прогрессом. */
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 0);
    omnia_start_wd_progress(&w, 0, 100, 0);
    omnia_start_wd_progress(&w, 0, 101, 2000000); /* -> 8 000 000 */
    CHECK(omnia_start_wd_tick(&w, 7999999) == OMNIA_WD_OK, "байты сдвинули окно");
    CHECK(omnia_start_wd_tick(&w, 8000000) == OMNIA_WD_STALL, "потом STALL");
}

static void test_one_fast_reconnect_only(void)
{
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 500);
    CHECK(omnia_start_wd_take_fast_reconnect(&w) == true, "первый быстрый реконнект");
    CHECK(omnia_start_wd_take_fast_reconnect(&w) == false, "второго нет");
    /* Реконнект: сброс прогресса, но потолок и бюджет — те же. */
    omnia_start_wd_reconnect(&w);
    CHECK(w.session_start_us == 500, "reconnect() не трогает arm-данные");
    CHECK(w.fast_reconnect_used == true, "reconnect() не возвращает бюджет");
    omnia_start_wd_progress(&w, 5, 0, 2000000);
    CHECK(w.pcm_hw == 5, "reconnect() сбросил high-water");
    CHECK(omnia_start_wd_tick(&w, 500 + OMNIA_START_TIMEOUT_US) == OMNIA_WD_EXPIRED,
          "overall-потолок пережил реконнект");
}

static void test_started_disarms_everything(void)
{
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 0);
    omnia_start_wd_started(&w);
    CHECK(omnia_start_wd_tick(&w, OMNIA_START_TIMEOUT_US * 100) == OMNIA_WD_OK,
          "после старта потолок не стреляет");
    CHECK(omnia_start_wd_take_fast_reconnect(&w) == false,
          "после старта быстрых реконнектов нет");
    /* Новая сессия после успешного старта — чистый лист. */
    omnia_start_wd_restart_after_success(&w);
    CHECK(!w.armed && !w.start_completed && w.session_start_us == 0,
          "restart_after_success() перезвенивает");
    /* До старта restart_after_success() ничего не делает. */
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 42);
    omnia_start_wd_restart_after_success(&w);
    CHECK(w.armed && w.session_start_us == 42, "без старта сброса нет");
}

static void test_full_start_scenario(void)
{
    /* Медленный AU-сервер: байты ползут 8 с, звук пошёл — кап молчит. */
    omnia_start_wd_t w;
    omnia_start_wd_init(&w);
    omnia_start_wd_arm(&w, 0);
    int64_t t = 0;
    for (int i = 0; i < 80; ++i) {
        t += 100000; /* 0.1 с */
        omnia_start_wd_progress(&w, 0, (uint64_t)(i + 1) * 32, t);
        if (omnia_start_wd_tick(&w, t) != OMNIA_WD_OK) {
            fprintf(stderr, "FAIL: кустарный рост не держит окно на t=%lld\n",
                    (long long)t);
            ++failures;
            break;
        }
    }
    omnia_start_wd_started(&w);
    CHECK(omnia_start_wd_tick(&w, t + OMNIA_START_TIMEOUT_US * 10) == OMNIA_WD_OK,
          "после старта — тишина");
}

/* Сетевая фаза старта — отдельный лимит 8 с (DNS + редиректы + TLS до
 * Radio locked): не ест кап 10 с и снимается локом/PLAYING. */
static void test_net_budget(void)
{
    CHECK(OMNIA_START_NET_BUDGET_US == 8LL * 1000000LL, "бюджет ровно 8 с");
    CHECK(OMNIA_START_NET_BUDGET_US < OMNIA_START_TIMEOUT_US,
          "сетевой бюджет строже капа 10 с");
    CHECK(!omnia_start_wd_net_expired(false, false, 0, 999999999),
          "t0 == 0 — бюджет не взведён");
    CHECK(!omnia_start_wd_net_expired(false, false, 1000,
                                      1000 + OMNIA_START_NET_BUDGET_US - 1),
          "7.999 с — ещё OK");
    CHECK(omnia_start_wd_net_expired(false, false, 1000,
                                     1000 + OMNIA_START_NET_BUDGET_US),
          "8 с без аудио-байтов — expired");
    CHECK(omnia_start_wd_net_expired(false, false, 1000,
                                     1000 + OMNIA_START_NET_BUDGET_US * 3),
          "дальше тоже expired");
    CHECK(!omnia_start_wd_net_expired(true, false, 1000,
                                      1000 + OMNIA_START_NET_BUDGET_US * 3),
          "Radio locked снимает сетевой бюджет");
    CHECK(!omnia_start_wd_net_expired(false, true, 1000,
                                      1000 + OMNIA_START_NET_BUDGET_US * 3),
          "устойчивый PLAYING снимает сетевой бюджет");
}

int main(void)
{
    test_not_armed_no_action();
    test_hard_cap_10s();
    test_arm_idempotent();
    test_stall_window_follows_progress();
    test_one_fast_reconnect_only();
    test_started_disarms_everything();
    test_full_start_scenario();
    test_net_budget();
    if (failures) {
        fprintf(stderr, "test_start_watchdog: %d провалов\n", failures);
        return 1;
    }
    printf("test_start_watchdog: OK\n");
    return 0;
}
