#include "omnia_radio_pacing.h"
#include <assert.h>
#include <stdio.h>

static void test_socket_pacing(void)
{
    const size_t ring_cap = 1536U * 1024U;
    const size_t high_free = ring_cap / 4U; /* 384 KiB (75 % full) */
    const size_t max_read = 16384U;
    bool paced = true;

    /* Пустое и < 75 % заполненное кольцо: полная пачка 16 КиБ без pacing'а. */
    assert(omnia_radio_pace_read_len(ring_cap, high_free, max_read, &paced) == 16384U);
    assert(!paced);
    assert(omnia_radio_pace_read_len(high_free, high_free, max_read, &paced) == 16384U);
    assert(!paced);

    /* На пороге 75 % (ring_free < 384 KiB): включается плавный шаг 4 КиБ. */
    assert(omnia_radio_pace_read_len(high_free - 1U, high_free, max_read, &paced) == 4096U);
    assert(paced);
    assert(omnia_radio_pace_read_len(8192U, high_free, max_read, &paced) == 4096U);
    assert(paced);
    assert(omnia_radio_pace_read_len(4096U, high_free, max_read, &paced) == 4096U);
    assert(paced);

    /* Между MIN (1024) и CHUNK (4096): читаем ровно ring_free без блокировки. */
    assert(omnia_radio_pace_read_len(2500U, high_free, max_read, &paced) == 2500U);
    assert(paced);
    assert(omnia_radio_pace_read_len(OMNIA_RADIO_PACE_MIN_BYTES, high_free,
                                     max_read, &paced) == 1024U);
    assert(paced);

    /* Почти полное (< 1024 Б) или полное кольцо: 0 (ждём 1 мс, не читаем). */
    assert(omnia_radio_pace_read_len(OMNIA_RADIO_PACE_MIN_BYTES - 1U, high_free,
                                     max_read, &paced) == 0U);
    assert(!paced);
    assert(omnia_radio_pace_read_len(0U, high_free, max_read, &paced) == 0U);
    assert(!paced);

    /* Граничные параметры: маленький max_read / ноль / paced == NULL. */
    assert(omnia_radio_pace_read_len(ring_cap, high_free, 0U, &paced) == 0U);
    assert(omnia_radio_pace_read_len(2048U, high_free, 1500U, NULL) == 1500U);
}

static void test_conn_confirm(void)
{
    omnia_radio_conn_confirm_t c;
    omnia_radio_conn_confirm_init(&c, 500000U);

    /* Старые байты старого соединения не должны сбрасывать Auto-Heal,
     * даже если декодер активно выдаёт PCM-кадры из хвоста кольца. */
    assert(!omnia_radio_conn_confirm_step(&c, 499999U, 10U, true));
    assert(!omnia_radio_conn_confirm_step(&c, 500000U, 25U, true));
    assert(!c.armed && !c.confirmed);

    /* Пересечение отметки (consumed > 500000) лишь взводит базу seq. */
    assert(!omnia_radio_conn_confirm_step(&c, 501024U, 25U, true));
    assert(c.armed && !c.confirmed);

    /* Мусорное/битое соединение: байты читаются, но кадры не декодируются. */
    assert(!omnia_radio_conn_confirm_step(&c, 520000U, 25U, true));
    assert(!c.confirmed);

    /* На паузе (healthy == false) сброс не срабатывает, пока эфир не активен. */
    assert(!omnia_radio_conn_confirm_step(&c, 521000U, 26U, false));
    assert(!c.confirmed);

    /* Как только есть новый валидный кадр при активном потоке — true ровно раз. */
    assert(omnia_radio_conn_confirm_step(&c, 522000U, 26U, true));
    assert(c.confirmed);
    assert(!omnia_radio_conn_confirm_step(&c, 530000U, 27U, true));

    /* Проверка переполнения uint32_t счётчика кадров (UINT32_MAX -> 0). */
    omnia_radio_conn_confirm_init(&c, 100U);
    assert(!omnia_radio_conn_confirm_step(&c, 101U, UINT32_MAX, true));
    assert(omnia_radio_conn_confirm_step(&c, 102U, 0U, true));

    /* NULL безопасен. */
    omnia_radio_conn_confirm_init(NULL, 0U);
    assert(!omnia_radio_conn_confirm_step(NULL, 10U, 1U, true));
}

int main(void)
{
    assert(OMNIA_RADIO_PACE_MIN_BYTES == 1024U);
    assert(OMNIA_RADIO_PACE_CHUNK_BYTES == 4096U);
    assert(OMNIA_RADIO_PACE_DELAY_MS == 1U);
    test_socket_pacing();
    test_conn_confirm();
    puts("[OK] Radio socket pacing + Auto-Heal new-connection frame confirmation");
    return 0;
}
