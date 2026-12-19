/*
 * test_diag_format.c — хост-тест формата строки [DIAG] (omnia_diag.h):
 * полная строка телеметрии NET/DEC/PCM/I2S, значения по умолчанию «—»,
 * обрезка в маленький буфер.
 */
#include "omnia_diag.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_full_line(void)
{
    omnia_diag_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.net_used_kb = 512;
    s.net_pct = 34;
    s.net_rate_kbs = 42;
    s.net_state = "READ";
    s.dec_codec = "FLAC";
    s.dec_avg_us = 3100;   /* 3.1 мс */
    s.dec_max_us = 6700;   /* 6.7 мс */
    s.dec_frames = 24;
    s.pcm_fill_ms = 640;
    s.pcm_target_ms = 1500;
    s.pcm_gate = "OPEN";
    s.pcm_underruns = 2;
    s.i2s_dma_ms = 45;
    s.internal_kb = 82;
    s.dma_kb = 75;

    char line[256];
    const size_t n = omnia_diag_format_line(&s, line, sizeof(line));
    assert(n > 0 && n == strlen(line));
    assert(strstr(line, "[DIAG] NET 512КБ 34% 42КБ/с READ") != NULL);
    assert(strstr(line, "DEC FLAC avg 3.1 max 6.7 мс n=24") != NULL);
    assert(strstr(line, "PCM 640/1500 мс OPEN u=2") != NULL);
    assert(strstr(line, "I2S 45 мс") != NULL);
    assert(strstr(line, "INTERNAL 82 КБ DMA 75 КБ") != NULL);
    /* Одна строка — компактно, без переносов. */
    assert(strchr(line, '\n') == NULL && strchr(line, '\r') == NULL);
    assert(n < 220);
    puts(line);
    puts("[OK] полная строка [DIAG] (NET/DEC/PCM/I2S)");
}

static void test_defaults_and_mp3(void)
{
    omnia_diag_snapshot_t s;
    memset(&s, 0, sizeof(s));
    /* Источник ещё не пушнул NET/DEC — тире вместо мусора. */
    s.pcm_gate = "REBUF";
    char line[256];
    (void)omnia_diag_format_line(&s, line, sizeof(line));
    assert(strstr(line, "NET 0КБ 0% 0КБ/с —") != NULL);
    assert(strstr(line, "DEC — avg 0.0 max 0.0 мс n=0") != NULL);
    assert(strstr(line, "PCM 0/0 мс REBUF u=0") != NULL);

    /* MP3-сессия: avg/max в десятых долях миллисекунды. */
    memset(&s, 0, sizeof(s));
    s.net_state = "WAIT";
    s.net_rate_kbs = 0;
    s.dec_codec = "MP3";
    s.dec_avg_us = 850;
    s.dec_max_us = 12400;
    s.dec_frames = 38;
    s.pcm_gate = "OPEN";
    (void)omnia_diag_format_line(&s, line, sizeof(line));
    assert(strstr(line, "MP3 avg 0.8 max 12.4 мс n=38") != NULL);
    assert(strstr(line, "WAIT") != NULL);
    puts("[OK] значения по умолчанию «—» и десятые миллисекунды");
}

static void test_truncation(void)
{
    omnia_diag_snapshot_t s;
    memset(&s, 0, sizeof(s));
    s.net_state = "READ";
    s.dec_codec = "OPUS";
    s.pcm_gate = "OPEN";
    char small[32];
    memset(small, 'X', sizeof(small));
    const size_t n = omnia_diag_format_line(&s, small, sizeof(small));
    assert(n == sizeof(small) - 1U);
    assert(strlen(small) == sizeof(small) - 1U); /* всегда NUL-терминирован */
    assert(small[0] == '[');
    /* Некорректные аргументы -> 0, буфер не трогаем. */
    assert(omnia_diag_format_line(NULL, small, sizeof(small)) == 0U);
    assert(omnia_diag_format_line(&s, NULL, 16U) == 0U);
    assert(omnia_diag_format_line(&s, small, 0U) == 0U);
    puts("[OK] обрезка в маленький буфер и NULL-защита");
}

int main(void)
{
    test_full_line();
    test_defaults_and_mp3();
    test_truncation();
    puts("[OK] Формат [DIAG] стабилен (хост-тест)");
    return 0;
}
