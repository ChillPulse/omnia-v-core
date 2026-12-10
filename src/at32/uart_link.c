/**
 * @file    uart_link.c
 * @brief   Высокоскоростной канал связи AT32F403 (USART1 PA9/PA10, 921600 бод, круговой DMA RX)
 *          и полный обработчик команд управления от мастера ESP32-S3.
 */

#include "omnia_at32.h"
#include "omnia_control_policy.h"
#include "omnia_dsp_validation.h"
#include "omnia_fw_version.h"
#include <string.h>

#define UART_RX_DMA_RING_SIZE   1024U
#define UART_RX_PARTIAL_TIMEOUT_MS 250U /* experimental; measured processing gap, not wire timing */
#define OMNIA_MUTE_FADE_MS 50U
#define OMNIA_MUTE_WAIT_TIMEOUT_MS 100U

static uint8_t              g_uart_rx_ring[UART_RX_DMA_RING_SIZE];
static uint16_t             g_uart_rx_rd_idx = 0U;
static uint8_t              g_uart_tx_buf[OMNIA_PROTO_MAX_FRAME_SIZE];
static uint8_t              g_tx_seq         = 0U;
static uint32_t             g_last_hb_ms     = 0U;
static uint32_t             g_last_meter_ms  = 0U;
static uint32_t             g_last_rx_byte_ms = 0U;
static bool                 g_have_rx_byte = false;

/* UART Watchdog: если от ESP32 не приходят кадры дольше таймаута — аварийный мут
 * аудио-тракта (DSP mute + PB0/XSMT=LOW + реле линейного выхода + силовая реле УМЗЧ K2). */
#define OMNIA_UART_WATCHDOG_TIMEOUT_MS 3000U
static uint32_t             g_uart_last_frame_ms = 0U;
static bool                 g_uart_have_frame = false;
static bool                 g_uart_watchdog_tripped = false;

/* Повторы команд с тем же SEQ не должны исполняться дважды (например, после потери
 * ACK на линии и повторной отправки ESP). Запоминаем последние 8 ответов.
 * GET_SYS_INFO исключён: он без побочных эффектов и повторяет себя сам. */
#define OMNIA_DEDUP_SLOTS 8U

/* Dedup-кэш: расширенный ключ (seq, cmd, CRC16 полезной нагрузки) с временем жизни слота,
 * чтобы повторные команды после истечения TTL исполнялись, а не игнорировались без NRST. */
#define OMNIA_DEDUP_TTL_MS 2000U
static uint16_t             g_dedup_crc[OMNIA_DEDUP_SLOTS];
static uint32_t             g_dedup_ms[OMNIA_DEDUP_SLOTS];

static omnia_proto_parser_t g_parser;
static omnia_dsp_ctx_t     *g_dsp            = NULL;

static uint8_t g_dedup_seq[OMNIA_DEDUP_SLOTS];
static uint8_t g_dedup_cmd[OMNIA_DEDUP_SLOTS];
static uint8_t g_dedup_res[OMNIA_DEDUP_SLOTS];
static uint8_t g_dedup_next      = 0U;
static bool    g_dedup_full      = false;

/* CRC-16/CCITT (0x1021) полезной нагрузки для ключа dedup. */
static uint16_t dedup_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (uint8_t b = 0; b < 8; ++b) {
            if (crc & 0x8000U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

/* Аварийный мут аудио-тракта при срабатывании UART watchdog: глушим DSP, ЦАП (PB0),
 * линейное реле (PB8) и силовую реле УМЗЧ K2 (PB2). */
static void uart_watchdog_trip(void)
{
    if (g_uart_watchdog_tripped) {
        return;
    }
    g_uart_watchdog_tripped = true;
    if (g_dsp) {
        omnia_dsp_set_mute(g_dsp, true, 25U);
    }
    omnia_hw_set_dac_xsmt(false);   /* PB0 = LOW -> PCM5102A XSMT mute */
    omnia_hw_set_relay(false);      /* PB8 = LOW -> линейное реле K1 разомкнуто */
    omnia_hw_set_amp_pwr(false);    /* PB2 = LOW -> силовая реле УМЗЧ K2 выключено */
}

static bool dedup_lookup(uint8_t seq, uint8_t cmd, const uint8_t *pay, size_t len,
                         uint32_t now_ms, uint8_t *out_res)
{
    const uint8_t n = g_dedup_full ? OMNIA_DEDUP_SLOTS : g_dedup_next;
    const uint16_t crc = dedup_crc16(pay, len);
    for (uint8_t i = 0U; i < n; ++i) {
        if (g_dedup_seq[i] == seq && g_dedup_cmd[i] == cmd && g_dedup_crc[i] == crc &&
            (now_ms - g_dedup_ms[i]) < OMNIA_DEDUP_TTL_MS) {
            if (out_res) {
                *out_res = g_dedup_res[i];
            }
            return true;
        }
    }
    return false;
}

static void dedup_store(uint8_t seq, uint8_t cmd, const uint8_t *pay, size_t len,
                        uint8_t res, uint32_t now_ms)
{
    g_dedup_seq[g_dedup_next] = seq;
    g_dedup_cmd[g_dedup_next] = cmd;
    g_dedup_crc[g_dedup_next] = dedup_crc16(pay, len);
    g_dedup_res[g_dedup_next] = res;
    g_dedup_ms[g_dedup_next] = now_ms;
    g_dedup_next = (uint8_t)((g_dedup_next + 1U) % OMNIA_DEDUP_SLOTS);
    if (g_dedup_next == 0U) {
        g_dedup_full = true;
    }
}

static void uart1_write_blocking(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        while (usart_flag_get(USART1, USART_TDBE_FLAG) == RESET) {}
        usart_data_transmit(USART1, data[i]);
    }
    while (usart_flag_get(USART1, USART_TDC_FLAG) == RESET) {}
}

static void send_frame(uint8_t flags, uint8_t seq, uint8_t cmd, const void *payload, uint16_t len)
{
    const size_t n = omnia_proto_build_frame(
        g_uart_tx_buf, sizeof(g_uart_tx_buf), flags, seq, cmd, payload, len);
    if (n > 0U) {
        uart1_write_blocking(g_uart_tx_buf, n);
    }
}

static void send_ack(uint8_t req_seq, uint8_t acked_cmd, omnia_err_code_t code)
{
    omnia_ack_payload_t ack = {
        .acked_cmd   = acked_cmd,
        .status_code = (uint8_t)code
    };
    const uint8_t fl = (code == OMNIA_STATUS_OK) ? OMNIA_FLAG_IS_ACK : OMNIA_FLAG_IS_NACK;
    send_frame(fl, req_seq, OMNIA_EVT_ACK_NACK, &ack, sizeof(ack));
}

void omnia_uart_send_status_now(void)
{
    if (!g_dsp) {
        return;
    }
    omnia_usb_trigger_cfg_t trig;
    omnia_usb_trigger_get_cfg(&trig);

    omnia_amp_ctrl_cfg_t amp_cfg;
    omnia_hw_get_amp_ctrl_cfg(&amp_cfg);

    omnia_at32_status_t st;
    memset(&st, 0, sizeof(st));
    st.sample_rate_hz    = omnia_i2s_get_current_fs();
    st.active_dsp_mask   = g_dsp->active_mask;
    st.muted             = g_dsp->muted ? 1U : 0U;
    st.bit_perfect_mode  = g_dsp->bit_perfect_active ? 1U : 0U;
    st.active_i2s_src    = (uint8_t)omnia_i2s_get_source_mode();
    st.usb_vbus_detected = omnia_usb_dac_is_vbus_present() ? 1U : 0U;
    st.usb_active_port   = (omnia_i2s_get_source_mode() == OMNIA_SRC_USB_DAC_UAC1) ? 1U : 0U;
    st.ab_compare_bypass = g_dsp->ab_compare_bypass ? 1U : 0U;
    st.cpu_load_percent  = omnia_i2s_get_cpu_load_pct();
    st.dc_fault_tripped  = g_dsp->dc_fault_tripped ? 1U : 0U;
    st.clip_events       = g_dsp->clip_events;
    st.current_vol_db    = g_dsp->current_vol_db;  /* Фактическое сглаженное значение */
    st.target_vol_db     = g_dsp->target_vol_db;   /* Цель для подтверждения команды UI */
    st.usb_streaming     = omnia_usb_dac_is_streaming() ? 1U : 0U;
    st.bt_codec_id       = omnia_bt_receiver_get_codec();
    st.usb_trigger_en    = trig.enable_auto_switch;
    st.amp_pwr_enabled   = omnia_hw_is_amp_pwr_on() ? 1U : 0U;
    st.amp_mute_mode     = amp_cfg.mute_pin_mode;
    /* Фактическое состояние выхода MCLK (а не последняя запрошенная команда):
     * важно для тумблера MCLK (PA3) в Web-UI и на TFT. */
    st.mclk_en           = omnia_i2s_is_mclk_enabled() ? 1U : 0U;

    send_frame(0U, g_tx_seq++, OMNIA_EVT_STATUS, &st, sizeof(st));
}

void omnia_uart_send_bt_meta(const omnia_bt_meta_evt_t *meta)
{
    if (meta) {
        send_frame(0U, g_tx_seq++, OMNIA_EVT_BT_META, meta, (uint16_t)sizeof(*meta));
    }
}

void omnia_uart_send_usb_trigger_evt(const omnia_usb_trigger_evt_t *evt)
{
    if (evt) {
        send_frame(0U, g_tx_seq++, OMNIA_EVT_USB_TRIGGER, evt, (uint16_t)sizeof(*evt));
    }
}

static void send_sys_info(uint8_t seq)
{
    const omnia_spi_flash_info_t *fl = omnia_ext_flash_get_info();
    omnia_sys_info_t info;
    memset(&info, 0, sizeof(info));
    info.fw_major          = (uint8_t)OMNIA_FW_MAJOR;
    info.fw_minor          = (uint8_t)OMNIA_FW_MINOR;
    info.fw_patch          = (uint8_t)OMNIA_FW_PATCH;
    /* OMNIA_FW_GIT_DESCRIBE/OMNIA_FW_GIT_BUILD: git-derived диагностика (pio_fw_version.py),
     * по проводу не уходит; wire format SYS_INFO не меняем. */
    info.ext_flash_present = (fl && fl->present) ? 1U : 0U;  /* 0/1-флаг присутствия, не bus_type! */
    info.sram_size_kb      = omnia_get_sram_size_kb();
    info.sysclk_hz         = system_core_clock;
    info.ext_flash_jedec   = fl ? fl->jedec_id : 0U;
    info.ext_flash_bytes   = fl ? fl->capacity_bytes : 0U;

    send_frame(OMNIA_FLAG_IS_ACK, seq, OMNIA_EVT_SYS_INFO, &info, sizeof(info));
}


/* Ожидаем именно счётчик обработанных DSP-сэмплов, а не истечение delay.
 * ISR продолжает выдавать звук, пока основной цикл ждёт; timeout оставляет тракт безопасным. */
static bool wait_for_mute_ramp(void)
{
    const uint32_t started = omnia_millis();
    while (!omnia_dsp_mute_ramp_complete(g_dsp)) {
        if ((uint32_t)(omnia_millis() - started) >= OMNIA_MUTE_WAIT_TIMEOUT_MS) {
            return false;
        }
        omnia_delay_ms(1U);
    }
    return true;
}

static bool restore_mute_after_fs(bool was_muted)
{
    if (was_muted) {
        omnia_hw_set_dac_xsmt(false);
        return true;
    }
    if (g_dsp->dc_fault_tripped || omnia_hw_has_fault()) return false;
    omnia_hw_set_dac_xsmt(true);
    omnia_delay_ms(5U);
    omnia_dsp_set_mute(g_dsp, false, OMNIA_MUTE_FADE_MS);
    if (wait_for_mute_ramp()) return true;
    omnia_dsp_set_mute(g_dsp, true, 0U);
    omnia_hw_set_dac_xsmt(false);
    return false;
}

static omnia_err_code_t switch_fs_preserving_mute(uint32_t new_fs_hz)
{
    if (!omnia_policy_sample_rate(new_fs_hz)) return OMNIA_STATUS_ERR_INVALID_ARG;

    const bool was_muted = g_dsp->muted;
    const uint32_t old_fs = omnia_i2s_get_current_fs();
    const bool old_mclk = omnia_i2s_is_mclk_enabled();

    if (!was_muted) {
        omnia_dsp_set_mute(g_dsp, true, OMNIA_MUTE_FADE_MS);
        if (!wait_for_mute_ramp()) {
            omnia_dsp_set_mute(g_dsp, true, 0U);
            omnia_hw_set_dac_xsmt(false);
            return OMNIA_STATUS_ERR_INVALID_ARG;
        }
    }
    /* PB0 low only once the last fade-out sample has left the DSP. */
    omnia_hw_set_dac_xsmt(false);

    if (!omnia_i2s_reconfigure_fs(new_fs_hz, old_mclk)) {
        /* Revert the clock if a future HAL implementation fails after partial work. */
        (void)omnia_i2s_reconfigure_fs(old_fs, old_mclk);
        (void)restore_mute_after_fs(was_muted);
        return OMNIA_STATUS_ERR_INVALID_ARG;
    }

    return restore_mute_after_fs(was_muted)
        ? OMNIA_STATUS_OK : OMNIA_STATUS_ERR_INVALID_ARG;
}

static omnia_err_code_t execute_fs_switch(const omnia_cmd_set_fs_t *f)
{
    if (!omnia_policy_word_bits(f->word_bits)) return OMNIA_STATUS_ERR_INVALID_ARG;
    return switch_fs_preserving_mute(f->sample_rate_hz);
}

/* Source changes can stop/restart an I2S peripheral (and USB selection may also
 * change Fs), so treat them like clock changes: fade to zero on DSP samples,
 * hold DAC XSMT low during the reconfiguration, then restore the prior mute state. */
static omnia_err_code_t switch_source_preserving_mute(const omnia_cmd_source_t *s)
{
    const omnia_i2s_source_t src = (omnia_i2s_source_t)s->source;
    /* Validate source/parameters independently of current mute state; this
     * function supplies the required sample-gated mute sequence itself. */
    const omnia_err_code_t valid = omnia_policy_source(s, true,
                                                       OMNIA_ENABLE_BT != 0,
                                                       OMNIA_ENABLE_USB_DAC != 0);
    if (valid != OMNIA_STATUS_OK) return valid;

    const bool was_muted = g_dsp->muted;
    const omnia_i2s_source_t old_src = omnia_i2s_get_source_mode();
    const uint32_t old_fs = omnia_i2s_get_current_fs();
    const bool old_mclk = omnia_i2s_is_mclk_enabled();
    if (src == old_src) return OMNIA_STATUS_OK;

    if (!was_muted) {
        omnia_dsp_set_mute(g_dsp, true, OMNIA_MUTE_FADE_MS);
        if (!wait_for_mute_ramp()) {
            omnia_dsp_set_mute(g_dsp, true, 0U);
            omnia_hw_set_dac_xsmt(false);
            return OMNIA_STATUS_ERR_INVALID_ARG;
        }
    }
    omnia_hw_set_dac_xsmt(false);

    if (src == OMNIA_SRC_USB_DAC_UAC1) {
        const uint32_t usb_fs = omnia_usb_dac_get_host_rate();
        if (usb_fs != omnia_i2s_get_current_fs() &&
            !omnia_i2s_reconfigure_fs(usb_fs, old_mclk)) {
            (void)omnia_i2s_reconfigure_fs(old_fs, old_mclk);
            (void)restore_mute_after_fs(was_muted);
            return OMNIA_STATUS_ERR_INVALID_ARG;
        }
    }

    omnia_i2s_set_source_mode(src, s->tone_freq_hz, s->tone_level_dbfs);
    omnia_usb_trigger_notify_manual_source(src);
    return restore_mute_after_fs(was_muted)
        ? OMNIA_STATUS_OK : OMNIA_STATUS_ERR_INVALID_ARG;
}

bool omnia_uart_switch_fs_safely(uint32_t new_fs_hz)
{
    return g_dsp && switch_fs_preserving_mute(new_fs_hz) == OMNIA_STATUS_OK;
}

static bool command_changes_state(uint8_t cmd)
{
    switch (cmd) {
    case OMNIA_CMD_MUTE:
    case OMNIA_CMD_UNMUTE:
    case OMNIA_CMD_SET_VOLUME:
    case OMNIA_CMD_SET_FS:
    case OMNIA_CMD_SET_I2S_SOURCE:
    case OMNIA_CMD_AB_COMPARE:
    case OMNIA_CMD_LOAD_HPF_HEADROOM:
    case OMNIA_CMD_LOAD_ROOM_PEQ:
    case OMNIA_CMD_LOAD_USER_PEQ:
    case OMNIA_CMD_LOAD_ANTI_AD:
    case OMNIA_CMD_LOAD_VBB:
    case OMNIA_CMD_LOAD_AETHER:
    case OMNIA_CMD_LOAD_LOUDNESS:
    case OMNIA_CMD_LOAD_LIMITER:
    case OMNIA_CMD_SET_BYPASS_MASK:
    case OMNIA_CMD_USB_TRIGGER_CFG:
    case OMNIA_CMD_BT_CTRL:
    case OMNIA_CMD_AMP_CTRL_CFG:
    case OMNIA_CMD_POWER_STATE:
    case OMNIA_CMD_MCLK_CFG:
    case OMNIA_CMD_RESET_DC_FAULT:
    case OMNIA_CMD_LOAD_FACTORY_AETHER:
        return true;
    default:
        return false;
    }
}

static void dispatch_rx_frame(const omnia_frame_hdr_t *hdr, const uint8_t *pay, uint32_t now_ms)
{
    omnia_err_code_t res = OMNIA_STATUS_OK;
    const uint16_t   len = hdr->payload_len;
    const bool want_ack = (OMNIA_GET_FLAGS(hdr->ver_flags) & OMNIA_FLAG_ACK_REQ) != 0U;

    if (want_ack && hdr->cmd != OMNIA_CMD_GET_SYS_INFO) {
        uint8_t prev_res = 0U;
        if (dedup_lookup(hdr->seq, hdr->cmd, pay, len, now_ms, &prev_res)) {
            send_ack(hdr->seq, hdr->cmd, (omnia_err_code_t)prev_res);  /* Повтор: отвечаем кэшированным результатом */
            if (prev_res == OMNIA_STATUS_OK && command_changes_state(hdr->cmd)) {
                omnia_uart_send_status_now();
            }
            return;
        }
    }

    switch (hdr->cmd) {
    case OMNIA_CMD_MUTE: {
        omnia_cmd_mute_t m;
        if (!omnia_policy_decode_mute(pay, len, &m)) {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
            break;
        }
        (void)m; /* Legacy ramp/hard flags cannot bypass the fixed safe hardware sequence. */
        omnia_dsp_set_mute(g_dsp, true, OMNIA_MUTE_FADE_MS);
        if (!wait_for_mute_ramp()) {
            omnia_dsp_set_mute(g_dsp, true, 0U);
            omnia_hw_set_dac_xsmt(false);
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        } else {
            omnia_hw_set_dac_xsmt(false);
        }
        break;
    }
    case OMNIA_CMD_UNMUTE: {
        omnia_cmd_mute_t m;
        if (!omnia_policy_decode_mute(pay, len, &m) || g_dsp->dc_fault_tripped || omnia_hw_has_fault()) {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
            break;
        }
        (void)m;
        omnia_hw_set_dac_xsmt(true);
        omnia_delay_ms(5U);
        omnia_dsp_set_mute(g_dsp, false, OMNIA_MUTE_FADE_MS);
        if (!wait_for_mute_ramp()) {
            omnia_dsp_set_mute(g_dsp, true, 0U);
            omnia_hw_set_dac_xsmt(false);
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;
    }

    case OMNIA_CMD_SET_VOLUME:
        if (len == sizeof(omnia_cmd_volume_t)) {
            omnia_cmd_volume_t v;
            memcpy(&v, pay, sizeof(v));
            if (!omnia_policy_volume(&v)) res = OMNIA_STATUS_ERR_INVALID_ARG;
            else omnia_dsp_set_volume(g_dsp, v.volume_db, v.replaygain_db, v.balance, v.ramp_ms);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_SET_FS:
        if (len == sizeof(omnia_cmd_set_fs_t)) {
            omnia_cmd_set_fs_t f;
            memcpy(&f, pay, sizeof(f));
            res = execute_fs_switch(&f);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_SET_I2S_SOURCE:
        if (len == sizeof(omnia_cmd_source_t)) {
            omnia_cmd_source_t source;
            memcpy(&source, pay, sizeof(source));
            res = switch_source_preserving_mute(&source);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_AB_COMPARE:
        if (len == sizeof(omnia_cmd_ab_compare_t)) {
            const omnia_cmd_ab_compare_t *ab = (const omnia_cmd_ab_compare_t *)pay;
            omnia_dsp_set_ab_compare(g_dsp, ab->compare_bypass_en != 0U);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_LOAD_HPF_HEADROOM:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_hpf_headroom(g_dsp, (const omnia_hpf_headroom_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_ROOM_PEQ:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_room_peq(g_dsp, (const omnia_room_peq_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_USER_PEQ:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_user_peq(g_dsp, (const omnia_user_peq_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_ANTI_AD:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_anti_ad(g_dsp, (const omnia_anti_ad_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_VBB:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_vbb(g_dsp, (const omnia_vbb_params_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_AETHER:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_aether(g_dsp, (const omnia_aether_params_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_LOUDNESS:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_loudness(g_dsp, (const omnia_loudness_params_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_LOAD_LIMITER:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            omnia_dsp_apply_limiter(g_dsp, (const omnia_limiter_params_t *)pay);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_SET_BYPASS_MASK:
        if (len == sizeof(omnia_bypass_mask_t)) {
            const omnia_bypass_mask_t *bm = (const omnia_bypass_mask_t *)pay;
            omnia_dsp_set_bypass_mask(g_dsp, bm->active_mask, bm->ramp_ms);
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_PRESET_OP:
        /* Хранилище намеренно отключено: никакого стирания до защиты разделов. */
        res = len == sizeof(omnia_preset_op_t) ? OMNIA_STATUS_ERR_UNSUPPORTED : OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_USB_TRIGGER_CFG:
        if (len == sizeof(omnia_usb_trigger_cfg_t)) {
            omnia_usb_trigger_cfg_t cfg;
            memcpy(&cfg, pay, sizeof(cfg));
            omnia_usb_trigger_set_cfg(&cfg);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_BT_CTRL:
        if (!OMNIA_ENABLE_BT) {
            res = OMNIA_STATUS_ERR_UNSUPPORTED;
        } else if (len == sizeof(omnia_bt_ctrl_cmd_t)) {
            omnia_bt_ctrl_cmd_t bcmd;
            memcpy(&bcmd, pay, sizeof(bcmd));
            omnia_bt_receiver_exec_cmd(&bcmd);
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_AMP_CTRL_CFG:
        if (len == sizeof(omnia_amp_ctrl_cfg_t)) {
            omnia_amp_ctrl_cfg_t acfg;
            memcpy(&acfg, pay, sizeof(acfg));
            if (omnia_hw_is_amp_pwr_on() || acfg.mute_pin_mode > OMNIA_AMP_MUTE_ACTIVE_HIGH_PP ||
                acfg.amp_pwr_active_high != 1U || acfg.amp_pwr_auto_standby > 1U ||
                acfg.warmup_delay_ms < 50U || acfg.warmup_delay_ms > 5000U ||
                acfg.mute_to_pwr_off_ms < 20U || acfg.mute_to_pwr_off_ms > 2000U) {
                res = OMNIA_STATUS_ERR_INVALID_ARG;
            } else {
                omnia_hw_apply_amp_ctrl_cfg(&acfg);
            }
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_POWER_STATE:
        if (len == sizeof(omnia_power_cmd_t)) {
            const omnia_power_cmd_t *p = (const omnia_power_cmd_t *)pay;
            if (p->power_mode > OMNIA_PWR_STANDBY ||
                (p->power_mode == OMNIA_PWR_ACTIVE && (g_dsp->dc_fault_tripped || !omnia_hw_amp_cfg_ready()))) {
                res = OMNIA_STATUS_ERR_INVALID_ARG;
            } else {
                omnia_hw_enter_standby(p->power_mode == OMNIA_PWR_STANDBY);
            }
        } else res = OMNIA_STATUS_ERR_INVALID_ARG;
        break;

    case OMNIA_CMD_MCLK_CFG:
        if (len != sizeof(omnia_mclk_cmd_t)) {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        } else if (!g_dsp->muted) {
            res = OMNIA_STATUS_ERR_NOT_MUTED;
        } else {
            const omnia_mclk_cmd_t *mc = (const omnia_mclk_cmd_t *)pay;
            omnia_hw_set_dac_xsmt(false);
            if (mc->mclk_enable > 1U ||
                !omnia_i2s_reconfigure_fs(omnia_i2s_get_current_fs(), mc->mclk_enable != 0U))
                res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_RESET_DC_FAULT:
        /* Сервисная команда: снять защёлкнутую защиту от постоянки и счётчик клипов.
         * Громкость сама не поднимается: цели пересчитаются с текущим muted. */
        if (len != 0U) {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        } else {
            omnia_dsp_reset_dc_fault(g_dsp);
        }
        break;

    case OMNIA_CMD_LOAD_FACTORY_AETHER:
        if (omnia_dsp_validate_payload(hdr->cmd, pay, len)) {
            const omnia_factory_aether_t *fa = (const omnia_factory_aether_t *)pay;
            if (!omnia_dsp_load_aether_factory(g_dsp, fa->slot)) {
                res = OMNIA_STATUS_ERR_INVALID_ARG;
            }
        } else {
            res = OMNIA_STATUS_ERR_INVALID_ARG;
        }
        break;

    case OMNIA_CMD_GET_SYS_INFO:
        send_sys_info(hdr->seq);
        return;

    case OMNIA_CMD_PING:
        break;

    default:
        res = OMNIA_STATUS_ERR_UNSUPPORTED;
        break;
    }

    if (want_ack) {
        dedup_store(hdr->seq, hdr->cmd, pay, len, (uint8_t)res, now_ms);
        send_ack(hdr->seq, hdr->cmd, res);
    }
    if (res == OMNIA_STATUS_OK && command_changes_state(hdr->cmd)) {
        omnia_uart_send_status_now();
    }
}

void omnia_uart_link_init(omnia_dsp_ctx_t *dsp_ctx)
{
    gpio_init_type gpio_cfg;
    dma_init_type  dma_cfg;

    g_dsp = dsp_ctx;
    g_uart_last_frame_ms = 0U;
    g_uart_have_frame = false;
    g_uart_watchdog_tripped = false;
    omnia_proto_parser_init(&g_parser);

    crm_periph_clock_enable(CRM_GPIOA_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_DMA1_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_USART1_PERIPH_CLOCK, TRUE);

    /* PA9 = USART1_TX, PA10 = USART1_RX */
    gpio_default_para_init(&gpio_cfg);
    gpio_cfg.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
    gpio_cfg.gpio_out_type       = GPIO_OUTPUT_PUSH_PULL;
    gpio_cfg.gpio_mode           = GPIO_MODE_MUX;
    gpio_cfg.gpio_pull           = GPIO_PULL_NONE;
    gpio_cfg.gpio_pins           = GPIO_PINS_9;
    gpio_init(GPIOA, &gpio_cfg);

    gpio_cfg.gpio_mode = GPIO_MODE_INPUT;
    gpio_cfg.gpio_pull = GPIO_PULL_UP;
    gpio_cfg.gpio_pins = GPIO_PINS_10;
    gpio_init(GPIOA, &gpio_cfg);

    /* Круговой DMA приём на DMA1 Channel 5 без риска потери байт во время аудио-прерываний */
    dma_reset(DMA1_CHANNEL5);
    dma_default_para_init(&dma_cfg);
    dma_cfg.buffer_size           = UART_RX_DMA_RING_SIZE;
    dma_cfg.direction             = DMA_DIR_PERIPHERAL_TO_MEMORY;
    dma_cfg.memory_base_addr      = (uint32_t)g_uart_rx_ring;
    dma_cfg.memory_data_width     = DMA_MEMORY_DATA_WIDTH_BYTE;
    dma_cfg.memory_inc_enable     = TRUE;
    dma_cfg.peripheral_base_addr  = (uint32_t)&(USART1->dt);
    dma_cfg.peripheral_data_width = DMA_PERIPHERAL_DATA_WIDTH_BYTE;
    dma_cfg.peripheral_inc_enable = FALSE;
    dma_cfg.priority              = DMA_PRIORITY_MEDIUM;
    dma_cfg.loop_mode_enable      = TRUE;
    dma_init(DMA1_CHANNEL5, &dma_cfg);
    dma_flexible_config(DMA1, FLEX_CHANNEL5, DMA_FLEXIBLE_UART1_RX);
    dma_channel_enable(DMA1_CHANNEL5, TRUE);

    usart_init(USART1, OMNIA_UART_DEFAULT_BAUD, USART_DATA_8BITS, USART_STOP_1_BIT);
    usart_parity_selection_config(USART1, USART_PARITY_NONE);
    usart_transmitter_enable(USART1, TRUE);
    usart_receiver_enable(USART1, TRUE);
    usart_dma_receiver_enable(USART1, TRUE);
    usart_enable(USART1, TRUE);

    g_uart_rx_rd_idx = 0U;
    g_have_rx_byte = false;
}

void omnia_uart_link_poll(uint32_t now_ms)
{
    /* Вычитываем все новые байты из кругового DMA-кольца USART1 */
    /* При нулевом счётчике DMA позиция уже равна началу кольца, а не 1024. */
    const uint16_t wr_idx = (uint16_t)((UART_RX_DMA_RING_SIZE - dma_data_number_get(DMA1_CHANNEL5)) % UART_RX_DMA_RING_SIZE);
    if (g_have_rx_byte) {
        (void)omnia_proto_parser_expire(&g_parser, now_ms, g_last_rx_byte_ms, UART_RX_PARTIAL_TIMEOUT_MS);
    }
    if (g_uart_rx_rd_idx != wr_idx) {
        g_last_rx_byte_ms = now_ms;
        g_have_rx_byte = true;
    }
    while (g_uart_rx_rd_idx != wr_idx) {
        const uint8_t b = g_uart_rx_ring[g_uart_rx_rd_idx];
        g_uart_rx_rd_idx = (uint16_t)((g_uart_rx_rd_idx + 1U) % UART_RX_DMA_RING_SIZE);
        if (omnia_proto_parser_feed(&g_parser, b)) {
            omnia_hw_led_toggle();
            g_uart_last_frame_ms = now_ms;
            g_uart_have_frame = true;
            g_uart_watchdog_tripped = false;
            dispatch_rx_frame(&g_parser.hdr, g_parser.payload, now_ms);
        }
    }

    /* При CRC-ошибке заголовок недостоверен; после чтения нескольких кадров
     * он может уже относиться к следующему валидному кадру. Не посылать NACK
     * по такому seq/cmd: отправитель обнаруживает потерю ответа по тайм-ауту. */
    g_parser.crc_errors = 0U;

    /* Пиковые уровни для аналоговых стрелочных индикаторов VU (25 Гц = каждые 40 мс) */
    if ((now_ms - g_last_meter_ms) >= 40U && g_dsp && !g_dsp->muted) {
        g_last_meter_ms = now_ms;
        omnia_signal_meters_t meters;
        omnia_dsp_read_and_reset_meters(g_dsp, &meters);
        send_frame(0U, g_tx_seq++, OMNIA_EVT_SIGNAL_METERS, &meters, sizeof(meters));
    }

    /* Периодический Heartbeat + статус раз в 1000 мс */
    if ((now_ms - g_last_hb_ms) >= 1000U) {
        g_last_hb_ms = now_ms;
        omnia_uart_send_status_now();
    }

    /* UART Watchdog: молчание ESP32 дольше таймаута -> аварийный мут аудио-тракта. */
    if (g_uart_have_frame && !g_uart_watchdog_tripped &&
        (now_ms - g_uart_last_frame_ms) >= OMNIA_UART_WATCHDOG_TIMEOUT_MS) {
        uart_watchdog_trip();
    }
}
