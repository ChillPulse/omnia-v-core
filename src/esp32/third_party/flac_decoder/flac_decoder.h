/*
 * flac_decoder.h — быстрый целочисленный декодер FLAC (native frames +
 * STREAMINFO) для ESP32-S3 (Octal PSRAM, без Arduino.h и без std::vector).
 *
 * Базируется на flac_decoder из эталонного репозитория
 * ChillPulse/Youradio_Omnia_ESP32S3 (yoRadio/src/audioI2S/flac_decoder/,
 * адаптация Wolle / schreibfaul1 алгоритма Nayuki FLAC) с оптимизациями и
 * исправлениями для OMNIA:
 *   - 64-битный регистровый BitReader + подсчёт унарных нулей Rice через
 *     __builtin_clzll (без побитового цикла и без OOB-чтения на EOF);
 *   - развёрнутые циклы Fixed (0..4) и LPC (специализация 1..8 в регистрах,
 *     4x unroll для 9..32), 32-битный и 64-битный (для 24-бит без переполнения)
 *     аккумуляторы; горячие циклы вынесены в IRAM_ATTR;
 *   - полная lossless-выдача 32-bit int32 (16 -> <<16, 24 -> <<8, без усечения
 *     24->16);
 *   - исправлен разбор bitsPerSample в STREAMINFO (<< 4 вместо << 5);
 *   - строгая проверка CRC-8 заголовка кадра и CRC-16 всего кадра;
 *   - все рабочие буферы — строго в Octal PSRAM (psram_compat.hpp / ps_ptr,
 *     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT), 0 выделений во внутренней SRAM.
 */
#pragma once

#include "../psram_compat.hpp"

#define FLAC_MAX_CHANNELS    2U
#define FLAC_MAX_BLOCKSIZE   65535U
#define FLAC_MAX_LPC_ORDER   32U
#define FLAC_MAX_OGG_SEGMENT 65535U

enum FLACDecodeStatus : int8_t {
    FLAC_NONE      = 0,
    FLAC_NEED_MORE = 1,
    FLAC_ERR       = -1,
    FLAC_STOP      = -100,
};

typedef struct FLACMetadataBlock_t {
    uint16_t minblocksize;
    uint16_t maxblocksize;
    uint32_t minframesize;
    uint32_t maxframesize;
    uint32_t sampleRate;
    uint8_t  numChannels;
    uint8_t  bitsPerSample;
    uint64_t totalSamples;
    uint32_t audioDataLength;
} FLACMetadataBlock_t;

typedef struct FLACFrameHeader_t {
    uint8_t  blockingStrategy;
    uint8_t  blockSizeCode;
    uint8_t  sampleRateCode;
    uint8_t  chanAsgn;
    uint8_t  sampleSizeCode;
    uint8_t  numChannels;
    uint8_t  bitsPerSample;
    uint32_t sampleRate;
    uint32_t blockSize;
} FLACFrameHeader_t;

bool     FLACDecoder_AllocateBuffers(uint32_t max_blocksize = 0U);
void     FLACDecoder_ClearBuffer();
void     FLACDecoder_FreeBuffers();
void     FLACDecoder_setDefaults();
void     FLACDecoderReset();

int32_t  FLACFindSyncWord(const uint8_t *buf, int32_t nBytes);
bool     FLACParseStreamInfo(const uint8_t *data, size_t len, FLACMetadataBlock_t *out);
void     FLACSetStreamInfo(const FLACMetadataBlock_t *info);

/* Декодирует один полный FLAC-кадр (с проверкой CRC-8 и CRC-16) во внутренние
 * поканальные PSRAM-буферы. Не изменяет inbuf и при FLAC_NEED_MORE / FLAC_ERR
 * выставляет *bytes_consumed = 0, не ломая состояние декодера. */
int8_t   FLACDecodeFrame(const uint8_t *inbuf, size_t in_len,
                         size_t *bytes_consumed,
                         const FLACMetadataBlock_t *stream_info,
                         FLACFrameHeader_t *out_hdr,
                         uint32_t *out_blocksize);

/* Упаковывает count декодированных фреймов (начиная с offset) в чередующийся
 * int32 PCM (16 бит -> << 16, 24 бит -> << 8, lossless). */
size_t   FLACReadDecodedS32(uint32_t offset, uint32_t count,
                            uint8_t channels, uint8_t bits_per_sample,
                            int32_t *out);

uint64_t FLACGetTotalSamplesInStream();
uint8_t  FLACGetBitsPerSample();
uint8_t  FLACGetChannels();
uint32_t FLACGetSampRate();
uint16_t FLACGetMaxBlockSize();

#define FLAC_LOG_ERROR(fmt, ...)   log_e(fmt, ##__VA_ARGS__)
#define FLAC_LOG_WARN(fmt, ...)    log_w(fmt, ##__VA_ARGS__)
#define FLAC_LOG_INFO(fmt, ...)    log_i(fmt, ##__VA_ARGS__)
#define FLAC_LOG_DEBUG(fmt, ...)   log_d(fmt, ##__VA_ARGS__)
#define FLAC_LOG_VERBOSE(fmt, ...) log_v(fmt, ##__VA_ARGS__)
