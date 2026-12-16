// based on Xiph.Org Foundation celt decoder
#pragma once
//#pragma GCC optimize ("O3")
//#pragma GCC diagnostic ignored "-Wnarrowing"

#include <stdint.h>
#include <string.h>
#include <vector>
#include "../psram_compat.hpp"

extern __attribute__((weak)) void audio_info(const char*);

typedef struct _ofp2 {
    uint16_t firstFrameLength;
    uint16_t secondFrameLength;
} ofp2;

typedef struct _ofp3 { // opus_FramePacking_Code
    bool        firstCall = true;
    bool        v = false; // VBR indicator
    bool        p = false; // padding exists
    int16_t     fs = 0;    // frame size
    uint8_t     M = 0;     // nr of frames
    int32_t     spf = 0;   // samples per frame
    int32_t     paddingLength = 0;
    uint16_t    c1fs = 0;
    uint16_t    vfs[48];   // variable frame size
    uint32_t    idx;
} ofp3;

typedef struct _odp3 {
    int8_t configNr;
    uint16_t samplesPerFrame;
} odp3;

bool             OPUSDecoder_AllocateBuffers();
void             OPUSDecoder_FreeBuffers();
void             OPUSDecoder_ClearBuffers();
void             OPUSsetDefaults();
int32_t          OPUSDecode(uint8_t* inbuf, int32_t* bytesLeft, int16_t* outbuf);
int32_t          opusDecodePage0(uint8_t* inbuf, int32_t* bytesLeft, uint32_t segmentLength);
int32_t          opusDecodePage3(uint8_t* inbuf, int32_t* bytesLeft, uint32_t segmentLength, int16_t *outbuf);
int8_t           opus_FramePacking_Code0(uint8_t *inbuf, int32_t *bytesLeft, int16_t *outbuf, int32_t packetLen, uint16_t samplesPerFrame);
int8_t           opus_FramePacking_Code1(uint8_t *inbuf, int32_t *bytesLeft, int16_t *outbuf, int32_t packetLen, uint16_t samplesPerFrame, uint8_t* frameCount);
int8_t           opus_FramePacking_Code2(uint8_t *inbuf, int32_t *bytesLeft, int16_t *outbuf, int32_t packetLen, uint16_t samplesPerFrame, uint8_t* frameCount);
int8_t           opus_FramePacking_Code3(uint8_t *inbuf, int32_t *bytesLeft, int16_t *outbuf, int32_t packetLen, uint16_t samplesPerFrame, uint8_t* frameCount);
uint8_t          OPUSGetChannels();
uint32_t         OPUSGetSampRate();
uint8_t          OPUSGetBitsPerSample();
uint32_t         OPUSGetBitRate();
uint16_t         OPUSGetOutputSamps();
uint32_t         OPUSGetAudioDataStart();
const char*      OPUSgetStreamTitle();
uint16_t         OPUSgetMode();
std::vector<uint32_t> OPUSgetMetadataBlockPicture();
int32_t          OPUSFindSyncWord(unsigned char* buf, int32_t nBytes);
int32_t          OPUSparseOGG(uint8_t* inbuf, int32_t* bytesLeft);
int32_t          parseOpusHead(uint8_t* inbuf, int32_t nBytes);
int32_t          parseOpusComment(uint8_t* inbuf, int32_t nBytes);
int8_t           parseOpusTOC(uint8_t TOC_Byte);
int32_t          opus_packet_get_samples_per_frame(const uint8_t* data, int32_t Fs);

// some helper functions
int32_t OPUS_specialIndexOf(uint8_t* base, const char* str, int32_t baselen, bool exact = false);


enum : int8_t { OPUS_END = 120,
                OPUS_CONTINUE = 10,
                OPUS_PARSE_OGG_DONE = 100,
                OPUS_NONE = 0,
                OPUS_ERR = -1
};
enum {MODE_NONE = 0, MODE_SILK_ONLY = 1000, MODE_HYBRID = 1001,  MODE_CELT_ONLY = 1002};

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
    // 📌📌📌  L O G G I N G   📌📌📌
extern __attribute__((weak)) void audio_info(const char*);

#define OPUS_LOG_ERROR(fmt, ...)   log_e(fmt, ##__VA_ARGS__)
#define OPUS_LOG_WARN(fmt, ...)    log_w(fmt, ##__VA_ARGS__)
#define OPUS_LOG_INFO(fmt, ...)    log_i(fmt, ##__VA_ARGS__)
#define OPUS_LOG_DEBUG(fmt, ...)   log_d(fmt, ##__VA_ARGS__)
#define OPUS_LOG_VERBOSE(fmt, ...) log_v(fmt, ##__VA_ARGS__)

/* Пакетный интерфейс для потокового micro_ogg::OggDemuxer (omnia_opus_decoder.cpp). */
uint8_t OPUSGetFrameCount();
void    OPUSResetPacketState();
