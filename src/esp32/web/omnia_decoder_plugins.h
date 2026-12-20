/*
 * omnia_decoder_plugins.h — доступ к статическим ops-таблицам
 * FLAC/AAC-плагинов (Stage-2, §5.1a).
 *
 * Плагины лежат рядом с контроллером (src/esp32/web/), но собраны как
 * C++ (vendored flac_decoder / opus_decoder / vorbis_decoder / libfaad2). Контроллер (C) получает указатели
 * через extern "C"-доступники: один плагин на сессию, состояние живёт
 * в плагине до reset()/смены поколения.
 */
#ifndef OMNIA_DECODER_PLUGINS_H
#define OMNIA_DECODER_PLUGINS_H

#include "omnia_decoder.h"

#ifdef __cplusplus
extern "C" {
#endif

/* FLAC: native fLaC и Ogg-FLAC, 16/24 бит (flac_decoder + micro_ogg, PSRAM). */
const omnia_decoder_ops_t *omnia_flac_ops(void);
/* Мягкий сброс сессии ТОЙ ЖЕ станции (фоновый реконнект): битстрим/Ogg-
 * демуфер сбрасываются, STREAMINFO/format сохраняются — декодер продолжает
 * по первому sync-кадру 0xFFF8..0xFFFF без ожидания нового BOS/STREAMINFO.
 * Полный reset() (смена станции) по-прежнему зачищает заголовок. */
void omnia_flac_reset_session(void);

/* AAC / HE-AAC ADTS (libfaad2, GPLv2): 16 бит, SBR/PS-частота из кадра. */
const omnia_decoder_ops_t *omnia_aac_ops(void);

/* Ogg Opus (OpusHead, SILK/CELT/Hybrid, BSD-3-Clause): 48 кГц в 24/32-бит PCM,
 * все рабочие буферы — строго в Octal PSRAM. */
const omnia_decoder_ops_t *omnia_opus_ops(void);

/* Ogg Vorbis (\x01vorbis, fixed-point Tremor, BSD-3-Clause): 16-бит в int32 PCM,
 * все рабочие буферы — строго в Octal PSRAM. */
const omnia_decoder_ops_t *omnia_vorbis_ops(void);

#ifdef __cplusplus
}
#endif

#endif /* OMNIA_DECODER_PLUGINS_H */
