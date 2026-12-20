/**
 * @file    test_dsp_and_proto.c
 * @brief   Автоматические модульные тесты протокола OMNIA v2 (CRC16/парсер)
 *          и математического ядра 9-звенного студийного DSP (Bit-Perfect, AETHER, Limiter, DC Guard).
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omnia_crc16.h"
#include "omnia_protocol.h"
#include "omnia_dsp.h"
#include "omnia_asrc.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void test_crc16_ccitt_vector(void)
{
    const char *vec = "123456789";
    const uint16_t crc = omnia_crc16_ccitt(vec, 9U);
    assert(crc == 0x29B1U);
    printf("[OK] CRC-16/CCITT-FALSE эталонный вектор '123456789' == 0x%04X\n", crc);
}

static void test_protocol_framing_and_noise_recovery(void)
{
    uint8_t wire[512];
    omnia_aether_params_t tx_aether = {
        .enable           = 1U,
        .bass_keep_mono   = 1U,
        .side_hpf_en      = 1U,
        .crossfeed_en     = 0U,
        .master_blend     = 0.75f,
        .width            = 1.42f,
        .center_anchor_db = 0.80f,
        .bass_xover_hz    = 95.0f,
        .side_hpf_hz      = 140.0f,
        .air_gain_db      = 2.5f,
        .air_freq_hz      = 11500.0f,
        .air_q            = 0.72f,
        .de_harsh         = 0.40f,
        .depth_amount     = 0.25f,
        .stage_size_ms    = 6.8f,
        .triode_warmth    = 0.18f,
        .crossfeed_level  = 0.0f,
        .crossfeed_fc_hz  = 700.0f
    };

    /* Нельзя выдавать кадр с ненулевой длиной и NULL: это ранее включало
     * в отправку неинициализированное содержимое выходного буфера. */
    memset(wire, 0xA5, sizeof(wire));
    assert(omnia_proto_build_frame(wire, sizeof(wire), 0U, 1U,
                                   OMNIA_CMD_PING, NULL, 1U) == 0U);
    for (size_t i = 0; i < sizeof(wire); ++i) assert(wire[i] == 0xA5U);
    assert(omnia_proto_build_frame(wire, sizeof(wire), 0U, 1U,
                                   OMNIA_CMD_PING, NULL, 0U) == 9U);

    /* Мусорные байты на линии перед валидным кадром */
    wire[0] = 0x13U;
    wire[1] = 0x55U; /* Ложная полу-преамбула */
    wire[2] = 0x99U;

    const size_t flen = omnia_proto_build_frame(
        &wire[3], sizeof(wire) - 3U, OMNIA_FLAG_ACK_REQ, 42U,
        OMNIA_CMD_LOAD_AETHER, &tx_aether, sizeof(tx_aether));
    assert(flen == sizeof(omnia_frame_hdr_t) + sizeof(tx_aether) + 2U);

    omnia_proto_parser_t parser;
    omnia_proto_parser_init(&parser);

    bool got_valid = false;
    for (size_t i = 0; i < 3U + flen; ++i) {
        if (omnia_proto_parser_feed(&parser, wire[i])) {
            got_valid = true;
        }
    }
    assert(got_valid);
    assert(parser.crc_errors == 0U);
    assert(parser.hdr.seq == 42U);
    assert(parser.hdr.cmd == OMNIA_CMD_LOAD_AETHER);
    assert(memcmp(parser.payload, &tx_aether, sizeof(tx_aether)) == 0);

    /* Проверка детекции битого бита в полезной нагрузке */
    wire[3 + 8] ^= 0x01U;
    got_valid = false;
    for (size_t i = 3U; i < 3U + flen; ++i) {
        if (omnia_proto_parser_feed(&parser, wire[i])) {
            got_valid = true;
        }
    }
    assert(!got_valid);
    assert(parser.crc_errors == 1U);

    /* Следующий валидный кадр перезаписывает hdr, хотя счётчик CRC ещё не сброшен.
     * Поэтому по hdr после полного чтения нельзя отправлять NACK за прошлую ошибку. */
    uint8_t next[32];
    const size_t next_len = omnia_proto_build_frame(next, sizeof(next), OMNIA_FLAG_ACK_REQ,
                                                    77U, OMNIA_CMD_PING, NULL, 0U);
    bool next_ok = false;
    for (size_t i = 0; i < next_len; ++i) {
        if (omnia_proto_parser_feed(&parser, next[i])) next_ok = true;
    }
    assert(next_ok && parser.crc_errors == 1U);
    assert(parser.hdr.seq == 77U && parser.hdr.cmd == OMNIA_CMD_PING);
    printf("[OK] Протокол OMNIA v2: синхронизация после помех и отлов битого CRC проверены\n");
}

static void test_parser_partial_timeout(void)
{
    omnia_proto_parser_t parser;
    omnia_proto_parser_init(&parser);
    assert(!omnia_proto_parser_feed(&parser, 0x55U));
    assert(parser.state == OMNIA_RX_SYNC_1);
    assert(!omnia_proto_parser_expire(&parser, 349U, 100U, 250U));
    assert(omnia_proto_parser_expire(&parser, 350U, 100U, 250U));
    assert(parser.state == OMNIA_RX_SYNC_0);
    assert(!omnia_proto_parser_expire(&parser, 500U, 100U, 250U));
    uint8_t frame[32];
    const size_t n = omnia_proto_build_frame(frame, sizeof(frame), OMNIA_FLAG_ACK_REQ,
                                              43U, OMNIA_CMD_PING, NULL, 0U);
    for (size_t i = 0; i < 5U; ++i) assert(!omnia_proto_parser_feed(&parser, frame[i]));
    assert(!omnia_proto_parser_expire(&parser, 10U, UINT32_MAX - 100U, 250U));
    assert(omnia_proto_parser_expire(&parser, 150U, UINT32_MAX - 100U, 250U));
    bool got = false;
    for (size_t i = 0; i < n; ++i) if (omnia_proto_parser_feed(&parser, frame[i])) got = true;
    assert(got && parser.hdr.seq == 43U && parser.hdr.cmd == OMNIA_CMD_PING);
    assert(parser.frames_ok == 1U && parser.crc_errors == 0U);
    assert(!omnia_proto_parser_expire(NULL, 1U, 0U, 1U));
    printf("[OK] Частичный кадр: тайм-аут обработки и переполнение часов\n");
}

static void test_bit_perfect_exact_passthrough(void)
{
    static omnia_dsp_delay_arena_t arena;
    static omnia_dsp_ctx_t dsp;

    omnia_dsp_init(&dsp, &arena, 48000U);
    omnia_dsp_set_mute(&dsp, false, 0U);
    omnia_dsp_set_volume(&dsp, 0.0f, 0.0f, 0.0f, 0U);
    omnia_dsp_set_bypass_mask(&dsp, OMNIA_DSP_ALL_BYPASSED, 0U);

    /* Даём сглаживателю усиления выйти ровно на 1.0 за короткий прогон */
    int32_t warmup[128] = {0};
    for (int k = 0; k < 64; ++k) {
        omnia_dsp_process_block_i32(&dsp, warmup, warmup, 64U);
    }

    int32_t in_pcm[128];
    int32_t out_pcm[128];
    for (int i = 0; i < 128; ++i) {
        in_pcm[i] = (int32_t)(0x7ABC1200 - i * 133371);
    }

    omnia_dsp_process_block_i32(&dsp, in_pcm, out_pcm, 64U);
    assert(dsp.bit_perfect_active);
    assert(memcmp(in_pcm, out_pcm, sizeof(in_pcm)) == 0);
    printf("[OK] Режим Bit-Perfect Direct: 100%% побитовое совпадение 32-bit сэмплов L/R\n");
}

static void test_sample_exact_mute_cosine_ramp(void)
{
    static omnia_dsp_delay_arena_t arena;
    static omnia_dsp_ctx_t dsp;
    const uint32_t sample_rates[] = { 44100U, 48000U };

    for (size_t rate_idx = 0U; rate_idx < sizeof(sample_rates) / sizeof(sample_rates[0]); ++rate_idx) {
        const uint32_t fs = sample_rates[rate_idx];
        const uint32_t ramp_frames = (fs * 50U) / 1000U;
        omnia_dsp_init(&dsp, &arena, fs);
        omnia_dsp_set_mute(&dsp, false, 0U);

        omnia_dsp_set_mute(&dsp, true, 50U);
        assert(!omnia_dsp_mute_ramp_complete(&dsp));
        assert(dsp.mute_ramp_total == ramp_frames);

        int32_t in[2] = { 0x10000000, 0x10000000 };
        int32_t out[2] = { 0, 0 };
        for (uint32_t i = 0U; i < ramp_frames / 2U; ++i) {
            omnia_dsp_process_block_i32(&dsp, in, out, 1U);
        }
        assert(!omnia_dsp_mute_ramp_complete(&dsp));
        assert(dsp.mute_gain_current > 0.45f && dsp.mute_gain_current < 0.55f);

        for (uint32_t i = ramp_frames / 2U; i + 1U < ramp_frames; ++i) {
            omnia_dsp_process_block_i32(&dsp, in, out, 1U);
        }
        assert(!omnia_dsp_mute_ramp_complete(&dsp));
        omnia_dsp_process_block_i32(&dsp, in, out, 1U);
        assert(omnia_dsp_mute_ramp_complete(&dsp));
        assert(dsp.mute_gain_current == 0.0f);
        assert(omnia_dsp_is_fully_muted(&dsp));
        assert(out[0] == 0 && out[1] == 0);

        omnia_dsp_set_mute(&dsp, false, 50U);
        assert(!omnia_dsp_mute_ramp_complete(&dsp));
        for (uint32_t i = 0U; i + 1U < ramp_frames; ++i) {
            omnia_dsp_process_block_i32(&dsp, in, out, 1U);
        }
        assert(!omnia_dsp_mute_ramp_complete(&dsp));
        omnia_dsp_process_block_i32(&dsp, in, out, 1U);
        assert(omnia_dsp_mute_ramp_complete(&dsp));
        assert(dsp.mute_gain_current == 1.0f);
    }
    printf("[OK] MUTE/UNMUTE cosine S-curve completes on exact 50-ms sample at 44.1/48 kHz\n");
}

static void test_full_dsp_aether_subbass_mono_and_limiter(void)
{
    static omnia_dsp_delay_arena_t arena;
    static omnia_dsp_ctx_t dsp;

    omnia_dsp_init(&dsp, &arena, 48000U);
    omnia_dsp_set_mute(&dsp, false, 1U);
    omnia_dsp_set_volume(&dsp, 0.0f, 0.0f, 0.0f, 1U);

    const omnia_aether_params_t aether = {
        .enable           = 1U,
        .bass_keep_mono   = 1U,
        .side_hpf_en      = 1U,
        .crossfeed_en     = 0U,
        .master_blend     = 1.0f,
        .width            = 1.75f,
        .center_anchor_db = 0.70f,
        .bass_xover_hz    = 100.0f,
        .side_hpf_hz      = 150.0f,
        .air_gain_db      = 2.5f,
        .air_freq_hz      = 11000.0f,
        .air_q            = 0.75f,
        .de_harsh         = 0.40f,
        .depth_amount     = 0.25f,
        .stage_size_ms    = 6.0f,
        .triode_warmth    = 0.18f,
        .crossfeed_level  = 0.0f,
        .crossfeed_fc_hz  = 700.0f
    };
    omnia_dsp_apply_aether(&dsp, &aether);

    omnia_dsp_set_bypass_mask(&dsp,
                              OMNIA_DSP_BIT_SUBSONIC_HPF |
                              OMNIA_DSP_BIT_HEADROOM |
                              OMNIA_DSP_BIT_USER_PEQ |
                              OMNIA_DSP_BIT_VBB_BASS |
                              OMNIA_DSP_BIT_AETHER |
                              OMNIA_DSP_BIT_LOUDNESS |
                              OMNIA_DSP_BIT_LIMITER,
                              1U);

    int32_t in_blk[128];
    int32_t out_blk[128];
    double max_abs_out = 0.0;

    /* Прогон 200 блоков (12800 сэмплов) перегруженного мульти-тона для проверки Look-Ahead лимитера */
    double phase_40 = 0.0, phase_1k = 0.0;
    for (int b = 0; b < 200; ++b) {
        for (int f = 0; f < 64; ++f) {
            const double s_low  = 0.40 * sin(phase_40);
            const double s_high = 0.95 * sin(phase_1k);
            phase_40 += 2.0 * M_PI * 40.0 / 48000.0;
            phase_1k += 2.0 * M_PI * 1000.0 / 48000.0;

            double l = s_low + s_high;
            double r = -s_low + 0.6 * s_high;
            if (l > 0.999)  l = 0.999;
            if (l < -0.999) l = -0.999;
            if (r > 0.999)  r = 0.999;
            if (r < -0.999) r = -0.999;

            in_blk[f * 2]     = (int32_t)(l * 2147483647.0);
            in_blk[f * 2 + 1] = (int32_t)(r * 2147483647.0);
        }
        omnia_dsp_process_block_i32(&dsp, in_blk, out_blk, 64U);

        if (b > 30) {
            for (int i = 0; i < 128; ++i) {
                const double norm = fabs((double)out_blk[i] / 2147483648.0);
                assert(!isnan(norm) && !isinf(norm));
                if (norm > max_abs_out) {
                    max_abs_out = norm;
                }
            }
        }
    }

    /* Потолок лимитера по умолчанию -0.8 dBFS (~0.912): проверяем отсутствие цифрового клиппинга */
    assert(max_abs_out > 0.15 && max_abs_out <= 0.985);
    assert(!dsp.dc_fault_tripped);
    printf("[OK] Студийный 9-звенный тракт (AETHER + VBB + ISO226 + Limiter): пик=%.4f (без клиппинга)\n",
           max_abs_out);
}

static void test_room_speaker_delay_and_phase(void)
{
    static omnia_dsp_delay_arena_t arena;
    static omnia_dsp_ctx_t dsp;

    omnia_dsp_init(&dsp, &arena, 48000U);
    omnia_dsp_set_mute(&dsp, false, 0U);
    omnia_dsp_set_volume(&dsp, 0.0f, 0.0f, 0.0f, 0U);
    dsp.limiter_cfg.enable        = 0U;
    dsp.limiter_cfg.tpdf_dither_en = 0U;

    /* Настраиваем рум-коррекцию: задержка левой АС = 0.25 мс (ровно 12.0 сэмплов @ 48 кГц),
     * правая АС = 0.00 мс, но с переворотом фазы 180° (invert_phase_r = 1).
     * Тайм-алайн с v2.3.0 — отдельный блок OMNIA_DSP_BIT_ROOM_DELAY (независимо от Room PEQ). */
    omnia_room_peq_t room = {0};
    room.enable         = 1U;
    room.band_count     = 0U;
    room.delay_l_ms     = 0.25f;
    room.delay_r_ms     = 0.00f;
    room.invert_phase_l = 0U;
    room.invert_phase_r = 1U;
    omnia_dsp_apply_room_peq(&dsp, &room);
    omnia_dsp_set_bypass_mask(&dsp, OMNIA_DSP_BIT_ROOM_DELAY, 0U);

    /* Даём параметрам задержки и фазы плавно установиться на тишине */
    int32_t zero_blk[128] = {0};
    for (int k = 0; k < 150; ++k) {
        omnia_dsp_process_block_i32(&dsp, zero_blk, zero_blk, 64U);
    }

    /* Подаём единичный импульс в сэмпле #0 на оба канала L и R */
    int32_t in_imp[128]  = {0};
    int32_t out_imp[128] = {0};
    in_imp[0] =  1000000000; /* L[0] = +0.4656 */
    in_imp[1] =  1000000000; /* R[0] = +0.4656 */

    omnia_dsp_process_block_i32(&dsp, in_imp, out_imp, 64U);

    /* Правый канал (0 мс, фаза 180°) должен выдать отрицательный импульс сразу в сэмпле #0,
     * а левый канал (0.25 мс = 12 сэмплов, фаза 0°) — положительный импульс ровно в сэмпле #12! */
    assert(out_imp[1] < -990000000);
    assert(abs(out_imp[0]) < 1000);
    assert(out_imp[12 * 2] > 990000000);
    printf("[OK] Рум-коррекция АС: суб-сэмпловая задержка (0.25 мс -> сэмпл #12) и инверсия фазы 180° точны!\n");
}

static void test_farrow_asrc_24bit_sine_and_drift_servo(void)
{
    static omnia_asrc_t asrc;
    omnia_asrc_init(&asrc, 44100U, 48000U);

    /* Симулируем приём Bluetooth 44.1 кГц + дрейф кварца +300 ppm на выходную сетку 48.0 кГц */
    double phase = 0.0;
    double in_accum = 0.0;
    const double true_ratio = (44100.0 * 1.0003) / 48000.0;
    double max_steady_amp = 0.0;

    for (int blk = 0; blk < 120; ++blk) {
        in_accum += 64.0 * true_ratio;
        uint32_t in_frames = (uint32_t)in_accum;
        in_accum -= (double)in_frames;

        int32_t in_lr[160];
        for (uint32_t i = 0; i < in_frames; ++i) {
            const double s = 0.5 * sin(phase);
            phase += 2.0 * M_PI * 1000.0 / 44100.0;
            const int32_t q31 = (int32_t)(s * 2147483520.0);
            in_lr[i * 2U + 0U] = q31;
            in_lr[i * 2U + 1U] = -q31;
        }
        omnia_asrc_push_interleaved(&asrc, in_lr, in_frames);

        int32_t out_lr[128];
        omnia_asrc_pull_interleaved(&asrc, out_lr, 64U);

        if (blk > 20) {
            assert(asrc.primed);
            for (int k = 0; k < 128; ++k) {
                const double a = fabs((double)out_lr[k] / 2147483648.0);
                if (a > max_steady_amp) {
                    max_steady_amp = a;
                }
            }
        }
    }

    assert(asrc.overrun_count == 0U);
    assert(asrc.underrun_count == 0U);
    assert(omnia_asrc_level(&asrc) > 180U && omnia_asrc_level(&asrc) < 340U);
    assert(max_steady_amp > 0.48 && max_steady_amp < 0.52);
    printf("[OK] Farrow Cubic ASRC (BT 44.1k+300ppm -> 48k 24-bit): буфер=%u кадров, пик=%.4f, 0 срывов!\n",
           (unsigned)omnia_asrc_level(&asrc), max_steady_amp);
}

static void test_usb_trigger_and_bt_meta_protocol(void)
{
    omnia_proto_parser_t parser;
    omnia_proto_parser_init(&parser);

    /* 1. Проверяем упаковку и CRC16 команды настройки Триггера звуковой карты USB-DAC */
    const omnia_usb_trigger_cfg_t trig_tx = {
        .enable_auto_switch   = 1U,
        .wake_from_standby    = 1U,
        .auto_return_prev_src = 1U,
        .prefer_vbus_pin      = 1U,
        .debounce_on_ms       = 150U,
        .debounce_off_ms      = 800U
    };
    uint8_t wire[OMNIA_PROTO_MAX_FRAME_SIZE];
    const size_t n1 = omnia_proto_build_frame(
        wire, sizeof(wire), OMNIA_FLAG_ACK_REQ, 0x42U,
        OMNIA_CMD_USB_TRIGGER_CFG, &trig_tx, sizeof(trig_tx));
    assert(n1 > 0U);

    bool got1 = false;
    for (size_t i = 0; i < n1; ++i) {
        if (omnia_proto_parser_feed(&parser, wire[i])) {
            got1 = true;
        }
    }
    assert(got1 && parser.hdr.cmd == OMNIA_CMD_USB_TRIGGER_CFG);
    omnia_usb_trigger_cfg_t trig_rx;
    memcpy(&trig_rx, parser.payload, sizeof(trig_rx));
    assert(trig_rx.enable_auto_switch == 1U && trig_rx.debounce_off_ms == 800U);

    /* 2. Проверяем упаковку и CRC16 события метаданных Bluetooth aptX-HD 24-bit с кириллицей UTF-8 */
    omnia_bt_meta_evt_t meta_tx;
    memset(&meta_tx, 0, sizeof(meta_tx));
    meta_tx.connected      = 1U;
    meta_tx.playing        = 1U;
    meta_tx.codec_id       = OMNIA_BT_CODEC_APTX_HD;
    meta_tx.bit_depth      = 24U;
    meta_tx.sample_rate_hz = 48000U;
    strcpy(meta_tx.artist, "Кино");
    strcpy(meta_tx.title, "Спокойная ночь (24-bit Remaster)");

    const size_t n2 = omnia_proto_build_frame(
        wire, sizeof(wire), 0U, 0x43U, OMNIA_EVT_BT_META, &meta_tx, sizeof(meta_tx));
    assert(n2 > 0U);

    bool got2 = false;
    for (size_t i = 0; i < n2; ++i) {
        if (omnia_proto_parser_feed(&parser, wire[i])) {
            got2 = true;
        }
    }
    assert(got2 && parser.hdr.cmd == OMNIA_EVT_BT_META);
    omnia_bt_meta_evt_t meta_rx;
    memcpy(&meta_rx, parser.payload, sizeof(meta_rx));
    assert(meta_rx.codec_id == OMNIA_BT_CODEC_APTX_HD && meta_rx.bit_depth == 24U);
    assert(strcmp(meta_rx.artist, "Кино") == 0);
    printf("[OK] Протокол 24-Bit Direct: Триггер USB-DAC (+5V) и метаданные BT aptX-HD (UTF-8) проверены!\n");
}

static void test_amp_control_protocol(void)
{
    const omnia_amp_ctrl_cfg_t cfg = {
        .mute_pin_mode = OMNIA_AMP_MUTE_ACTIVE_LOW_OD,
        .amp_pwr_active_high = 1, .amp_pwr_auto_standby = 1,
        .warmup_delay_ms = 500, .mute_to_pwr_off_ms = 80
    };
    uint8_t wire[OMNIA_PROTO_MAX_FRAME_SIZE];
    omnia_proto_parser_t parser;
    omnia_proto_parser_init(&parser);
    size_t n = omnia_proto_build_frame(wire, sizeof(wire), OMNIA_FLAG_ACK_REQ, 11,
                                       OMNIA_CMD_AMP_CTRL_CFG, &cfg, sizeof(cfg));
    assert(n > 0);
    bool got = false;
    for (size_t i = 0; i < n; ++i) if (omnia_proto_parser_feed(&parser, wire[i])) got = true;
    assert(got && parser.hdr.cmd == 0x24 && parser.hdr.payload_len == sizeof(cfg));
    omnia_amp_ctrl_cfg_t received;
    memcpy(&received, parser.payload, sizeof(received));
    assert(received.mute_pin_mode == OMNIA_AMP_MUTE_ACTIVE_LOW_OD);
    assert(received.warmup_delay_ms == 500 && received.mute_to_pwr_off_ms == 80);
    omnia_at32_status_t st = {0}, st2;
    st.amp_pwr_enabled = 1; st.amp_mute_mode = OMNIA_AMP_MUTE_ACTIVE_HIGH_PP;
    n = omnia_proto_build_frame(wire, sizeof(wire), 0, 12, OMNIA_EVT_STATUS, &st, sizeof(st));
    omnia_proto_parser_init(&parser); got = false;
    for (size_t i = 0; i < n; ++i) if (omnia_proto_parser_feed(&parser, wire[i])) got = true;
    assert(got && parser.hdr.cmd == OMNIA_EVT_STATUS && parser.hdr.payload_len == sizeof(st));
    memcpy(&st2, parser.payload, sizeof(st2));
    assert(st2.amp_pwr_enabled == 1 && st2.amp_mute_mode == OMNIA_AMP_MUTE_ACTIVE_HIGH_PP);
    printf("[OK] AMP_CTRL_CFG и статус усилителя: framing + CRC + поля\n");
}


/* Статус 2.5.0+: 30 байт с mclk_en и target_vol_db; старые 25/26 байт поддерживаются. */
static void test_status_length_compat_and_mclk(void)
{
    omnia_at32_status_t st = {0}, out;
    bool known = false;

    st.sample_rate_hz = 44100U;
    st.muted = 1U;
    st.mclk_en = 1U;
    st.amp_mute_mode = OMNIA_AMP_MUTE_ACTIVE_HIGH_PP;

    st.target_vol_db = -23.5f;
    _Static_assert(sizeof(omnia_at32_status_t) == OMNIA_AT32_STATUS_LEN_TARGET, "status size");
    assert(omnia_at32_status_len_is_compatible(OMNIA_AT32_STATUS_LEN_LEGACY));
    assert(omnia_at32_status_len_is_compatible(OMNIA_AT32_STATUS_LEN_MCLK));
    assert(omnia_at32_status_len_is_compatible(OMNIA_AT32_STATUS_LEN_TARGET));
    assert(!omnia_at32_status_len_is_compatible(24U));
    assert(!omnia_at32_status_len_is_compatible(27U));

    /* Новый статус: mclk_en доходит, признак известности = true. */
    assert(omnia_at32_status_from_wire(&st, sizeof(st), &out, &known));
    assert(known && out.mclk_en == 1U && out.sample_rate_hz == 44100U && out.muted == 1U);
    assert(out.target_vol_db == -23.5f);

    /* Старый 25-байтный статус: остальные поля читаются, mclk_en неизвестен. */
    assert(omnia_at32_status_from_wire(&st, OMNIA_AT32_STATUS_LEN_LEGACY, &out, &known));
    assert(!known && out.amp_mute_mode == OMNIA_AMP_MUTE_ACTIVE_HIGH_PP);
    assert(out.target_vol_db == OMNIA_STATUS_TARGET_VOL_UNKNOWN_DB);

    /* Мусорная длина не должна «утекать» в кэш статуса. */
    assert(!omnia_at32_status_from_wire(&st, 40U, &out, &known));

    /* Команда MCLK: ровно один байт, иначе AT32 ответит ERR_INVALID_ARG. */
    _Static_assert(sizeof(omnia_mclk_cmd_t) == 1, "mclk cmd size");
    printf("[OK] Совместимость EVT_STATUS 25/26/30 байт + mclk и target volume\n");
}

/* Холодный старт без сохранённого значения громкости (NVS на ESP32, команда
 * SET_VOLUME приходит позже): мастер-громкость ДОЛЖНА быть безопасной
 * -30 дБ, а не 0.0 дБ — иначе автозапуск радио «орёт» на всю (выстрел на
 * TPA3221 без линии MUTE). */
static void test_safe_boot_volume_default(void)
{
    static omnia_dsp_delay_arena_t arena;
    static omnia_dsp_ctx_t dsp;

    omnia_dsp_init(&dsp, &arena, 48000U);
    assert(dsp.target_vol_db == -30.0f);
    assert(dsp.current_vol_db == -30.0f);
    assert(dsp.muted);   /* старт в mute до явного UNMUTE */

    /* Явная команда пользователя по-прежнему работает как раньше. */
    omnia_dsp_set_volume(&dsp, -12.5f, 0.0f, 0.0f, 0U);
    assert(dsp.target_vol_db == -12.5f);
    printf("[OK] Безопасный старт громкости -30 дБ (без сохранённого значения)\n");
}

int main(void)
{
    printf("=== Запуск модульных тестов OMNIA v2.2 (24-Bit Direct) ===\n");
    test_crc16_ccitt_vector();
    test_protocol_framing_and_noise_recovery();
    test_parser_partial_timeout();
    test_bit_perfect_exact_passthrough();
    test_sample_exact_mute_cosine_ramp();
    test_full_dsp_aether_subbass_mono_and_limiter();
    test_room_speaker_delay_and_phase();
    test_farrow_asrc_24bit_sine_and_drift_servo();
    test_usb_trigger_and_bt_meta_protocol();
    test_amp_control_protocol();
    test_status_length_compat_and_mclk();
    test_safe_boot_volume_default();
    printf("=== ВСЕ 10 НАБОРОВ ТЕСТОВ УСПЕШНО ПРОЙДЕНЫ ===\n");
    return 0;
}
