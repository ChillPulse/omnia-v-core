/*
 * flac_decoder.cpp — быстрый целочисленный декодер FLAC (native frames +
 * STREAMINFO) на базе yoRadio/src/audioI2S/flac_decoder/ (Wolle / Nayuki FLAC).
 *
 * Все рабочие массивы и структуры состояния размещаются строго в Octal PSRAM
 * (ps_ptr -> MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) либо в EXT_RAM_BSS_ATTR.
 * Никаких std::vector / std::malloc / исключений / RTTI.
 */
#include "flac_decoder.h"

namespace {

/* По умолчанию резервируем 4608 сэмплов/канал (36 КиБ в PSRAM — оба канала
 * целиком помещаются в 64 КиБ L1 D-Cache ESP32-S3, покрывая 4096/4608). При
 * более крупном STREAMINFO/кадре буфер автоматически растёт в PSRAM до 65535. */
constexpr uint32_t kDefaultBlockCap = 4608U;

/* Метаданные и указатели на поканальные PSRAM-буферы. */
EXT_RAM_BSS_ATTR FLACMetadataBlock_t s_meta;
EXT_RAM_BSS_ATTR FLACFrameHeader_t   s_hdr;
ps_ptr<int32_t> s_samples[FLAC_MAX_CHANNELS];
uint32_t s_block_cap = 0U;
uint32_t s_valid_blocksize = 0U;

/* ── CRC-8 (полином 0x07) и CRC-16 (полином 0x8005) во flash DROM ──────── */
static const uint8_t kCrc8Table[256] = {
    0x00,0x07,0x0E,0x09,0x1C,0x1B,0x12,0x15,0x38,0x3F,0x36,0x31,0x24,0x23,0x2A,0x2D,
    0x70,0x77,0x7E,0x79,0x6C,0x6B,0x62,0x65,0x48,0x4F,0x46,0x41,0x54,0x53,0x5A,0x5D,
    0xE0,0xE7,0xEE,0xE9,0xFC,0xFB,0xF2,0xF5,0xD8,0xDF,0xD6,0xD1,0xC4,0xC3,0xCA,0xCD,
    0x90,0x97,0x9E,0x99,0x8C,0x8B,0x82,0x85,0xA8,0xAF,0xA6,0xA1,0xB4,0xB3,0xBA,0xBD,
    0xC7,0xC0,0xC9,0xCE,0xDB,0xDC,0xD5,0xD2,0xFF,0xF8,0xF1,0xF6,0xE3,0xE4,0xED,0xEA,
    0xB7,0xB0,0xB9,0xBE,0xAB,0xAC,0xA5,0xA2,0x8F,0x88,0x81,0x86,0x93,0x94,0x9D,0x9A,
    0x27,0x20,0x29,0x2E,0x3B,0x3C,0x35,0x32,0x1F,0x18,0x11,0x16,0x03,0x04,0x0D,0x0A,
    0x57,0x50,0x59,0x5E,0x4B,0x4C,0x45,0x42,0x6F,0x68,0x61,0x66,0x73,0x74,0x7D,0x7A,
    0x89,0x8E,0x87,0x80,0x95,0x92,0x9B,0x9C,0xB1,0xB6,0xBF,0xB8,0xAD,0xAA,0xA3,0xA4,
    0xF9,0xFE,0xF7,0xF0,0xE5,0xE2,0xEB,0xEC,0xC1,0xC6,0xCF,0xC8,0xDD,0xDA,0xD3,0xD4,
    0x69,0x6E,0x67,0x60,0x75,0x72,0x7B,0x7C,0x51,0x56,0x5F,0x58,0x4D,0x4A,0x43,0x44,
    0x19,0x1E,0x17,0x10,0x05,0x02,0x0B,0x0C,0x21,0x26,0x2F,0x28,0x3D,0x3A,0x33,0x34,
    0x4E,0x49,0x40,0x47,0x52,0x55,0x5C,0x5B,0x76,0x71,0x78,0x7F,0x6A,0x6D,0x64,0x63,
    0x3E,0x39,0x30,0x37,0x22,0x25,0x2C,0x2B,0x06,0x01,0x08,0x0F,0x1A,0x1D,0x14,0x13,
    0xAE,0xA9,0xA0,0xA7,0xB2,0xB5,0xBC,0xBB,0x96,0x91,0x98,0x9F,0x8A,0x8D,0x84,0x83,
    0xDE,0xD9,0xD0,0xD7,0xC2,0xC5,0xCC,0xCB,0xE6,0xE1,0xE8,0xEF,0xFA,0xFD,0xF4,0xF3,
};

static const uint16_t kCrc16Table[256] = {
    0x0000,0x8005,0x800F,0x000A,0x801B,0x001E,0x0014,0x8011,
    0x8033,0x0036,0x003C,0x8039,0x0028,0x802D,0x8027,0x0022,
    0x8063,0x0066,0x006C,0x8069,0x0078,0x807D,0x8077,0x0072,
    0x0050,0x8055,0x805F,0x005A,0x804B,0x004E,0x0044,0x8041,
    0x80C3,0x00C6,0x00CC,0x80C9,0x00D8,0x80DD,0x80D7,0x00D2,
    0x00F0,0x80F5,0x80FF,0x00FA,0x80EB,0x00EE,0x00E4,0x80E1,
    0x00A0,0x80A5,0x80AF,0x00AA,0x80BB,0x00BE,0x00B4,0x80B1,
    0x8093,0x0096,0x009C,0x8099,0x0088,0x808D,0x8087,0x0082,
    0x8183,0x0186,0x018C,0x8189,0x0198,0x819D,0x8197,0x0192,
    0x01B0,0x81B5,0x81BF,0x01BA,0x81AB,0x01AE,0x01A4,0x81A1,
    0x01E0,0x81E5,0x81EF,0x01EA,0x81FB,0x01FE,0x01F4,0x81F1,
    0x81D3,0x01D6,0x01DC,0x81D9,0x01C8,0x81CD,0x81C7,0x01C2,
    0x0140,0x8145,0x814F,0x014A,0x815B,0x015E,0x0154,0x8151,
    0x8173,0x0176,0x017C,0x8179,0x0168,0x816D,0x8167,0x0162,
    0x8123,0x0126,0x012C,0x8129,0x0138,0x813D,0x8137,0x0132,
    0x0110,0x8115,0x811F,0x011A,0x810B,0x010E,0x0104,0x8101,
    0x8303,0x0306,0x030C,0x8309,0x0318,0x831D,0x8317,0x0312,
    0x0330,0x8335,0x833F,0x033A,0x832B,0x032E,0x0324,0x8321,
    0x0360,0x8365,0x836F,0x036A,0x837B,0x037E,0x0374,0x8371,
    0x8353,0x0356,0x035C,0x8359,0x0348,0x834D,0x8347,0x0342,
    0x03C0,0x83C5,0x83CF,0x03CA,0x83DB,0x03DE,0x03D4,0x83D1,
    0x83F3,0x03F6,0x03FC,0x83F9,0x03E8,0x83ED,0x83E7,0x03E2,
    0x83A3,0x03A6,0x03AC,0x83A9,0x03B8,0x83BD,0x83B7,0x03B2,
    0x0390,0x8395,0x839F,0x039A,0x838B,0x038E,0x0384,0x8381,
    0x0280,0x8285,0x828F,0x028A,0x829B,0x029E,0x0294,0x8291,
    0x82B3,0x02B6,0x02BC,0x82B9,0x02A8,0x82AD,0x82A7,0x02A2,
    0x82E3,0x02E6,0x02EC,0x82E9,0x02F8,0x82FD,0x82F7,0x02F2,
    0x02D0,0x82D5,0x82DF,0x02DA,0x82CB,0x02CE,0x02C4,0x82C1,
    0x8243,0x0246,0x024C,0x8249,0x0258,0x825D,0x8257,0x0252,
    0x0270,0x8275,0x827F,0x027A,0x826B,0x026E,0x0264,0x8261,
    0x0220,0x8225,0x822F,0x022A,0x823B,0x023E,0x0234,0x8231,
    0x8213,0x0216,0x021C,0x8219,0x0208,0x820D,0x8207,0x0202,
};

static inline uint8_t crc8_calc(const uint8_t *p, size_t n)
{
    uint8_t c = 0U;
    for (size_t i = 0U; i < n; ++i) {
        c = kCrc8Table[c ^ p[i]];
    }
    return c;
}

static inline uint16_t crc16_calc(const uint8_t *p, size_t n)
{
    uint16_t c = 0U;
    size_t i = 0U;
    for (; i + 4U <= n; i += 4U) {
        c = static_cast<uint16_t>((c << 8) ^ kCrc16Table[(c >> 8) ^ p[i]]);
        c = static_cast<uint16_t>((c << 8) ^ kCrc16Table[(c >> 8) ^ p[i + 1U]]);
        c = static_cast<uint16_t>((c << 8) ^ kCrc16Table[(c >> 8) ^ p[i + 2U]]);
        c = static_cast<uint16_t>((c << 8) ^ kCrc16Table[(c >> 8) ^ p[i + 3U]]);
    }
    for (; i < n; ++i) {
        c = static_cast<uint16_t>((c << 8) ^ kCrc16Table[(c >> 8) ^ p[i]]);
    }
    return c;
}

/* ── 64-битный MSB BitReader (локальный на стеке, без глобалов и OOB) ──── */
struct BitReader {
    uint64_t       buf;
    const uint8_t *ptr;
    const uint8_t *end;
    uint32_t       bits;
    bool           eof;
};

static inline void br_init(BitReader &br, const uint8_t *data, size_t len)
{
    br.buf  = 0ULL;
    br.ptr  = data;
    br.end  = data + len;
    br.bits = 0U;
    br.eof  = false;
}

static inline uint32_t load_be32(const uint8_t *p)
{
    uint32_t w = 0U;
    std::memcpy(&w, p, sizeof(w));
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    return __builtin_bswap32(w);
#else
    return w;
#endif
}

static inline void br_refill(BitReader &br)
{
    if (br.bits <= 32U && static_cast<size_t>(br.end - br.ptr) >= 4U) {
        br.buf |= static_cast<uint64_t>(load_be32(br.ptr)) << (32U - br.bits);
        br.bits += 32U;
        br.ptr  += 4;
    }
    while (br.bits <= 56U && br.ptr < br.end) {
        br.buf |= static_cast<uint64_t>(*br.ptr++) << (56U - br.bits);
        br.bits += 8U;
    }
}

static inline uint32_t br_read_uint(BitReader &br, uint32_t n)
{
    if (n == 0U) return 0U;
    if (br.bits < n) {
        br_refill(br);
        if (br.bits < n) {
            br.eof = true;
            return 0U;
        }
    }
    const uint32_t val = static_cast<uint32_t>(br.buf >> (64U - n));
    br.bits -= n;
    br.buf   = (n < 64U) ? (br.buf << n) : 0ULL;
    return val;
}

static inline int32_t br_read_sint(BitReader &br, uint32_t n)
{
    if (n == 0U) return 0;
    const uint32_t u = br_read_uint(br, n);
    if (n >= 32U) return static_cast<int32_t>(u);
    const uint32_t shift = 32U - n;
    return static_cast<int32_t>(u << shift) >> shift;
}

static inline void br_align_byte(BitReader &br)
{
    const uint32_t rem = br.bits & 7U;
    if (rem != 0U) {
        br.buf  <<= rem;
        br.bits  -= rem;
    }
}

static inline size_t br_byte_pos(const BitReader &br, const uint8_t *base)
{
    return static_cast<size_t>(br.ptr - base) - static_cast<size_t>(br.bits >> 3);
}

static bool br_read_utf8_number(BitReader &br, uint32_t max_bytes)
{
    const uint32_t first = br_read_uint(br, 8U);
    if (br.eof) return false;
    if (first < 0x80U) return true;
    uint32_t total = 0U;
    if ((first & 0xE0U) == 0xC0U)      total = 2U;
    else if ((first & 0xF0U) == 0xE0U) total = 3U;
    else if ((first & 0xF8U) == 0xF0U) total = 4U;
    else if ((first & 0xFCU) == 0xF8U) total = 5U;
    else if ((first & 0xFEU) == 0xFCU) total = 6U;
    else if (first == 0xFEU)           total = 7U;
    else return false;
    if (total > max_bytes) return false;
    for (uint32_t i = 1U; i < total; ++i) {
        const uint32_t c = br_read_uint(br, 8U);
        if (br.eof || (c & 0xC0U) != 0x80U) return false;
    }
    return true;
}

/* ── Горячие функции декодирования (IRAM_ATTR, компактные) ─────────────── */

/* Быстрое чтение Rice-раздела: верхнее 32-битное слово буфера проверяется
 * через __builtin_clz (одна инструкция NSAU на Xtensa LX7), а сдвиг buf
 * выполняется один раз за итерацию. Возвращает false при нехватке байт. */
static IRAM_ATTR __attribute__((noinline)) bool
decode_rice_partition(BitReader &br,
                      int32_t * __restrict__ out,
                      uint32_t count,
                      uint32_t param)
{
    uint64_t       buf  = br.buf;
    const uint8_t *ptr  = br.ptr;
    const uint8_t *end  = br.end;
    const uint8_t * const safe_end = (static_cast<size_t>(end - ptr) >= 4U) ? (end - 4) : nullptr;
    uint32_t       bits = br.bits;
    const uint32_t shift_r = (param > 0U) ? (64U - param) : 0U;

    for (uint32_t i = 0U; i < count; ++i) {
        if (bits <= 32U && safe_end && ptr <= safe_end) {
            buf  |= static_cast<uint64_t>(load_be32(ptr)) << (32U - bits);
            bits += 32U;
            ptr  += 4;
        }
        const uint32_t top = static_cast<uint32_t>(buf >> 32);
        if (top != 0U) {
            const uint32_t q = static_cast<uint32_t>(__builtin_clz(top));
            const uint32_t need = q + 1U + param;
            if (need <= bits) {
                uint32_t rem = 0U;
                if (param != 0U) {
                    rem = static_cast<uint32_t>((buf << (q + 1U)) >> shift_r);
                }
                buf   = (need < 64U) ? (buf << need) : 0ULL;
                bits -= need;
                if (param <= 24U) {
                    const uint32_t u = (q << param) | rem;
                    out[i] = static_cast<int32_t>((u >> 1) ^ (0U - (u & 1U)));
                } else {
                    const uint64_t u = (static_cast<uint64_t>(q) << param) | static_cast<uint64_t>(rem);
                    out[i] = static_cast<int32_t>((u >> 1) ^ (0ULL - (u & 1ULL)));
                }
                continue;
            }
        }

        /* Медленный путь: длинный унарный префикс или хвост входного буфера. */
        uint64_t q = 0ULL;
        for (;;) {
            if (bits <= 56U) {
                while (bits <= 56U && ptr < end) {
                    buf  |= static_cast<uint64_t>(*ptr++) << (56U - bits);
                    bits += 8U;
                }
            }
            if (bits == 0U) {
                br.buf = buf; br.ptr = ptr; br.bits = bits; br.eof = true;
                return false;
            }
            if (buf != 0ULL) {
                const uint32_t lz = static_cast<uint32_t>(__builtin_clzll(buf));
                if (lz < bits) {
                    q    += lz;
                    buf   = (lz < 63U) ? (buf << (lz + 1U)) : 0ULL;
                    bits -= (lz + 1U);
                    break;
                }
            }
            q   += bits;
            buf  = 0ULL;
            bits = 0U;
            if (ptr >= end) {
                br.buf = buf; br.ptr = ptr; br.bits = bits; br.eof = true;
                return false;
            }
        }
        if (bits < param) {
            while (bits <= 56U && ptr < end) {
                buf  |= static_cast<uint64_t>(*ptr++) << (56U - bits);
                bits += 8U;
            }
            if (bits < param) {
                br.buf = buf; br.ptr = ptr; br.bits = bits; br.eof = true;
                return false;
            }
        }
        uint32_t rem = 0U;
        if (param > 0U) {
            rem   = static_cast<uint32_t>(buf >> (64U - param));
            buf  <<= param;
            bits  -= param;
        }
        /* Защита от переполнения на повреждённом потоке до проверки CRC-16. */
        const uint64_t u = (q << param) | static_cast<uint64_t>(rem);
        out[i] = static_cast<int32_t>((u >> 1) ^ (0ULL - (u & 1ULL)));
    }

    br.buf  = buf;
    br.ptr  = ptr;
    br.bits = bits;
    return true;
}

static inline void restore_fixed(int32_t * __restrict__ d, uint32_t n, uint32_t order)
{
    switch (order) {
    case 0U:
        return;
    case 1U: {
        uint32_t a = static_cast<uint32_t>(d[0]);
        for (uint32_t i = 1U; i < n; ++i) {
            a += static_cast<uint32_t>(d[i]);
            d[i] = static_cast<int32_t>(a);
        }
        return;
    }
    case 2U: {
        uint32_t b = static_cast<uint32_t>(d[0]);
        uint32_t a = static_cast<uint32_t>(d[1]);
        for (uint32_t i = 2U; i < n; ++i) {
            const uint32_t s = static_cast<uint32_t>(d[i]) + (a << 1) - b;
            d[i] = static_cast<int32_t>(s);
            b = a; a = s;
        }
        return;
    }
    case 3U: {
        uint32_t c = static_cast<uint32_t>(d[0]);
        uint32_t b = static_cast<uint32_t>(d[1]);
        uint32_t a = static_cast<uint32_t>(d[2]);
        for (uint32_t i = 3U; i < n; ++i) {
            const uint32_t s = static_cast<uint32_t>(d[i]) + 3U * (a - b) + c;
            d[i] = static_cast<int32_t>(s);
            c = b; b = a; a = s;
        }
        return;
    }
    case 4U: {
        uint32_t e = static_cast<uint32_t>(d[0]);
        uint32_t c = static_cast<uint32_t>(d[1]);
        uint32_t b = static_cast<uint32_t>(d[2]);
        uint32_t a = static_cast<uint32_t>(d[3]);
        for (uint32_t i = 4U; i < n; ++i) {
            const uint32_t s = static_cast<uint32_t>(d[i]) + 4U * (a + c) - 6U * b - e;
            d[i] = static_cast<int32_t>(s);
            e = c; c = b; b = a; a = s;
        }
        return;
    }
    default:
        return;
    }
}

/* 32-битное LPC-восстановление (когда eff_depth + prec + ceil_log2(order) <= 31).
 * Аккумулятор uint32_t исключает UB при переполнении на битых кадрах до CRC-16,
 * компилируясь в те же 1-тактовые MULL/ADD на Xtensa LX7. */
static IRAM_ATTR __attribute__((noinline)) void
restore_lpc_32(int32_t * __restrict__ d, uint32_t n,
               const int32_t * __restrict__ c,
               uint32_t order, uint32_t shift)
{
    if (order == 4U) {
        const uint32_t c0 = static_cast<uint32_t>(c[0]), c1 = static_cast<uint32_t>(c[1]);
        const uint32_t c2 = static_cast<uint32_t>(c[2]), c3 = static_cast<uint32_t>(c[3]);
        uint32_t h3 = static_cast<uint32_t>(d[0]), h2 = static_cast<uint32_t>(d[1]);
        uint32_t h1 = static_cast<uint32_t>(d[2]), h0 = static_cast<uint32_t>(d[3]);
        for (uint32_t i = 4U; i < n; ++i) {
            const uint32_t sum = h0 * c0 + h1 * c1 + h2 * c2 + h3 * c3;
            const uint32_t s = static_cast<uint32_t>(d[i]) +
                               static_cast<uint32_t>(static_cast<int32_t>(sum) >> shift);
            d[i] = static_cast<int32_t>(s);
            h3 = h2; h2 = h1; h1 = h0; h0 = s;
        }
        return;
    }
    if (order == 8U) {
        const uint32_t c0 = static_cast<uint32_t>(c[0]), c1 = static_cast<uint32_t>(c[1]);
        const uint32_t c2 = static_cast<uint32_t>(c[2]), c3 = static_cast<uint32_t>(c[3]);
        const uint32_t c4 = static_cast<uint32_t>(c[4]), c5 = static_cast<uint32_t>(c[5]);
        const uint32_t c6 = static_cast<uint32_t>(c[6]), c7 = static_cast<uint32_t>(c[7]);
        uint32_t h7 = static_cast<uint32_t>(d[0]), h6 = static_cast<uint32_t>(d[1]);
        uint32_t h5 = static_cast<uint32_t>(d[2]), h4 = static_cast<uint32_t>(d[3]);
        uint32_t h3 = static_cast<uint32_t>(d[4]), h2 = static_cast<uint32_t>(d[5]);
        uint32_t h1 = static_cast<uint32_t>(d[6]), h0 = static_cast<uint32_t>(d[7]);
        for (uint32_t i = 8U; i < n; ++i) {
            const uint32_t sum = h0 * c0 + h1 * c1 + h2 * c2 + h3 * c3 +
                                 h4 * c4 + h5 * c5 + h6 * c6 + h7 * c7;
            const uint32_t s = static_cast<uint32_t>(d[i]) +
                               static_cast<uint32_t>(static_cast<int32_t>(sum) >> shift);
            d[i] = static_cast<int32_t>(s);
            h7 = h6; h6 = h5; h5 = h4; h4 = h3;
            h3 = h2; h2 = h1; h1 = h0; h0 = s;
        }
        return;
    }
    const uint32_t order4 = order & ~3U;
    for (uint32_t i = order; i < n; ++i) {
        const int32_t * __restrict__ h = d + i - 1U;
        uint32_t sum = 0U;
        uint32_t j = 0U;
        for (; j < order4; j += 4U) {
            sum += static_cast<uint32_t>(h[0])  * static_cast<uint32_t>(c[j]);
            sum += static_cast<uint32_t>(h[-1]) * static_cast<uint32_t>(c[j + 1U]);
            sum += static_cast<uint32_t>(h[-2]) * static_cast<uint32_t>(c[j + 2U]);
            sum += static_cast<uint32_t>(h[-3]) * static_cast<uint32_t>(c[j + 3U]);
            h -= 4;
        }
        for (; j < order; ++j) {
            sum += static_cast<uint32_t>(*h--) * static_cast<uint32_t>(c[j]);
        }
        d[i] = static_cast<int32_t>(static_cast<uint32_t>(d[i]) +
               static_cast<uint32_t>(static_cast<int32_t>(sum) >> shift));
    }
}

/* 64-битное LPC-восстановление (lossless для 24-битного FLAC). */
static IRAM_ATTR __attribute__((noinline)) void
restore_lpc_64(int32_t * __restrict__ d, uint32_t n,
               const int32_t * __restrict__ c,
               uint32_t order, uint32_t shift)
{
    if (order == 8U) {
        const int32_t c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];
        const int32_t c4 = c[4], c5 = c[5], c6 = c[6], c7 = c[7];
        int32_t h7 = d[0], h6 = d[1], h5 = d[2], h4 = d[3];
        int32_t h3 = d[4], h2 = d[5], h1 = d[6], h0 = d[7];
        for (uint32_t i = 8U; i < n; ++i) {
            uint64_t sum = 0ULL;
            sum += static_cast<uint64_t>(static_cast<int64_t>(h0) * c0);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h1) * c1);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h2) * c2);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h3) * c3);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h4) * c4);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h5) * c5);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h6) * c6);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h7) * c7);
            const int32_t s = static_cast<int32_t>(static_cast<uint32_t>(d[i]) +
                              static_cast<uint32_t>(static_cast<int64_t>(sum) >> shift));
            d[i] = s;
            h7 = h6; h6 = h5; h5 = h4; h4 = h3;
            h3 = h2; h2 = h1; h1 = h0; h0 = s;
        }
        return;
    }
    const uint32_t order4 = order & ~3U;
    for (uint32_t i = order; i < n; ++i) {
        const int32_t * __restrict__ h = d + i - 1U;
        uint64_t sum = 0ULL;
        uint32_t j = 0U;
        for (; j < order4; j += 4U) {
            sum += static_cast<uint64_t>(static_cast<int64_t>(h[0])  * c[j]);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h[-1]) * c[j + 1U]);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h[-2]) * c[j + 2U]);
            sum += static_cast<uint64_t>(static_cast<int64_t>(h[-3]) * c[j + 3U]);
            h -= 4;
        }
        for (; j < order; ++j) {
            sum += static_cast<uint64_t>(static_cast<int64_t>(*h--) * c[j]);
        }
        d[i] = static_cast<int32_t>(static_cast<uint32_t>(d[i]) +
               static_cast<uint32_t>(static_cast<int64_t>(sum) >> shift));
    }
}

static inline uint32_t ceil_log2_u32(uint32_t v)
{
    if (v <= 1U) return 0U;
    return 32U - static_cast<uint32_t>(__builtin_clz(v - 1U));
}

static bool decode_residuals(BitReader &br, uint32_t warmup, uint32_t blocksize,
                             int32_t * __restrict__ dst)
{
    const uint32_t method = br_read_uint(br, 2U);
    if (br.eof || method >= 2U) return false;
    const uint32_t param_bits = (method == 0U) ? 4U : 5U;
    const uint32_t esc_param  = (method == 0U) ? 15U : 31U;
    const uint32_t part_order = br_read_uint(br, 4U);
    if (br.eof) return false;
    const uint32_t num_parts = 1U << part_order;
    if ((blocksize & (num_parts - 1U)) != 0U) return false;
    const uint32_t part_size = blocksize >> part_order;
    if (part_size < warmup || (num_parts > 1U && part_size <= warmup)) return false;

    for (uint32_t p = 0U; p < num_parts; ++p) {
        const uint32_t start = p * part_size + ((p == 0U) ? warmup : 0U);
        const uint32_t count = (p + 1U) * part_size - start;
        const uint32_t param = br_read_uint(br, param_bits);
        if (br.eof) return false;
        if (param < esc_param) {
            if (!decode_rice_partition(br, dst + start, count, param)) return false;
        } else {
            const uint32_t nbits = br_read_uint(br, 5U);
            if (br.eof) return false;
            if (nbits == 0U) {
                if (count > 0U) std::memset(dst + start, 0, count * sizeof(int32_t));
            } else {
                for (uint32_t j = 0U; j < count; ++j) {
                    dst[start + j] = br_read_sint(br, nbits);
                }
                if (br.eof) return false;
            }
        }
    }
    return true;
}

static bool decode_subframe(BitReader &br, uint32_t sample_depth, uint32_t blocksize,
                            int32_t * __restrict__ dst)
{
    const uint32_t pad  = br_read_uint(br, 1U);
    const uint32_t type = br_read_uint(br, 6U);
    uint32_t wasted     = br_read_uint(br, 1U);
    if (br.eof || pad != 0U) return false;
    if (wasted == 1U) {
        while (br_read_uint(br, 1U) == 0U) {
            if (br.eof || wasted >= sample_depth) return false;
            ++wasted;
        }
        if (br.eof) return false;
    }
    if (wasted >= sample_depth || sample_depth - wasted > 32U) return false;
    const uint32_t eff_depth = sample_depth - wasted;

    if (type == 0U) {
        const int32_t val = br_read_sint(br, eff_depth);
        if (br.eof) return false;
        for (uint32_t i = 0U; i < blocksize; ++i) dst[i] = val;
    } else if (type == 1U) {
        for (uint32_t i = 0U; i < blocksize; ++i) {
            dst[i] = br_read_sint(br, eff_depth);
        }
        if (br.eof) return false;
    } else if (type >= 8U && type <= 12U) {
        const uint32_t order = type - 8U;
        if (order > blocksize) return false;
        for (uint32_t i = 0U; i < order; ++i) {
            dst[i] = br_read_sint(br, eff_depth);
        }
        if (br.eof) return false;
        if (!decode_residuals(br, order, blocksize, dst)) return false;
        restore_fixed(dst, blocksize, order);
    } else if (type >= 32U && type <= 63U) {
        const uint32_t order = type - 31U;
        if (order > blocksize) return false;
        for (uint32_t i = 0U; i < order; ++i) {
            dst[i] = br_read_sint(br, eff_depth);
        }
        const uint32_t prec = br_read_uint(br, 4U) + 1U;
        const int32_t shift = br_read_sint(br, 5U);
        if (br.eof || prec == 16U || shift < 0 || shift > 31) return false;
        int32_t coefs[FLAC_MAX_LPC_ORDER];
        for (uint32_t i = 0U; i < order; ++i) {
            coefs[i] = br_read_sint(br, prec);
        }
        if (br.eof) return false;
        if (!decode_residuals(br, order, blocksize, dst)) return false;
        const uint32_t ushift = static_cast<uint32_t>(shift);
        if (eff_depth + prec + ceil_log2_u32(order) <= 31U) {
            restore_lpc_32(dst, blocksize, coefs, order, ushift);
        } else {
            restore_lpc_64(dst, blocksize, coefs, order, ushift);
        }
    } else {
        return false;
    }

    if (wasted > 0U) {
        for (uint32_t i = 0U; i < blocksize; ++i) {
            dst[i] = static_cast<int32_t>(static_cast<uint32_t>(dst[i]) << wasted);
        }
    }
    return true;
}

} /* namespace */

bool FLACDecoder_AllocateBuffers(uint32_t max_blocksize)
{
    uint32_t want = (max_blocksize > kDefaultBlockCap) ? max_blocksize : kDefaultBlockCap;
    if (want > FLAC_MAX_BLOCKSIZE) want = FLAC_MAX_BLOCKSIZE;
    if (s_block_cap >= want && s_samples[0] && s_samples[1]) {
        return true;
    }
    for (uint32_t ch = 0U; ch < FLAC_MAX_CHANNELS; ++ch) {
        s_samples[ch].alloc(static_cast<size_t>(want) * sizeof(int32_t));
        if (!s_samples[ch]) {
            FLAC_LOG_ERROR("FLAC: не удалось выделить %u Б в Octal PSRAM",
                           static_cast<unsigned>(want * sizeof(int32_t)));
            FLACDecoder_FreeBuffers();
            return false;
        }
    }
    s_block_cap = want;
    s_valid_blocksize = 0U;
    return true;
}

void FLACDecoder_ClearBuffer()
{
    std::memset(&s_meta, 0, sizeof(s_meta));
    std::memset(&s_hdr, 0, sizeof(s_hdr));
    s_valid_blocksize = 0U;
}

void FLACDecoder_FreeBuffers()
{
    for (uint32_t ch = 0U; ch < FLAC_MAX_CHANNELS; ++ch) {
        s_samples[ch].reset();
    }
    s_block_cap = 0U;
    s_valid_blocksize = 0U;
    FLACDecoder_ClearBuffer();
}

void FLACDecoder_setDefaults()
{
    s_valid_blocksize = 0U;
}

void FLACDecoderReset()
{
    FLACDecoder_setDefaults();
    FLACDecoder_ClearBuffer();
}

int32_t FLACFindSyncWord(const uint8_t *buf, int32_t nBytes)
{
    if (!buf || nBytes < 2) return -1;
    for (int32_t i = 0; i + 1 < nBytes; ++i) {
        if (buf[i] == 0xFFU && (buf[i + 1] & 0xFEU) == 0xF8U) {
            return i;
        }
    }
    return -1;
}

bool FLACParseStreamInfo(const uint8_t *data, size_t len, FLACMetadataBlock_t *out)
{
    if (!data || len < 34U || !out) return false;
    FLACMetadataBlock_t info{};
    info.minblocksize = static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) | data[1]);
    info.maxblocksize = static_cast<uint16_t>((static_cast<uint16_t>(data[2]) << 8) | data[3]);
    info.minframesize = (static_cast<uint32_t>(data[4]) << 16) |
                        (static_cast<uint32_t>(data[5]) << 8) | data[6];
    info.maxframesize = (static_cast<uint32_t>(data[7]) << 16) |
                        (static_cast<uint32_t>(data[8]) << 8) | data[9];
    info.sampleRate   = (static_cast<uint32_t>(data[10]) << 12) |
                        (static_cast<uint32_t>(data[11]) << 4) |
                        (static_cast<uint32_t>(data[12] & 0xF0U) >> 4);
    info.numChannels  = static_cast<uint8_t>(((data[12] & 0x0EU) >> 1) + 1U);
    /* RFC 9639 §8.2: 5-битное поле (1 бит из data[12] + 4 бита из data[13]). */
    info.bitsPerSample = static_cast<uint8_t>((((data[12] & 0x01U) << 4) |
                                               ((data[13] & 0xF0U) >> 4)) + 1U);
    info.totalSamples  = (static_cast<uint64_t>(data[13] & 0x0FU) << 32) |
                         (static_cast<uint64_t>(data[14]) << 24) |
                         (static_cast<uint64_t>(data[15]) << 16) |
                         (static_cast<uint64_t>(data[16]) << 8) |
                         static_cast<uint64_t>(data[17]);
    if (info.sampleRate == 0U || info.numChannels < 1U || info.numChannels > 8U) {
        return false;
    }
    if (info.minblocksize < 16U || info.maxblocksize < info.minblocksize) {
        return false;
    }
    if (info.bitsPerSample < 4U || info.bitsPerSample > 32U) {
        return false;
    }
    *out = info;
    return true;
}

void FLACSetStreamInfo(const FLACMetadataBlock_t *info)
{
    if (info) s_meta = *info;
    else std::memset(&s_meta, 0, sizeof(s_meta));
}

int8_t FLACDecodeFrame(const uint8_t *inbuf, size_t in_len,
                       size_t *bytes_consumed,
                       const FLACMetadataBlock_t *stream_info,
                       FLACFrameHeader_t *out_hdr,
                       uint32_t *out_blocksize)
{
    if (bytes_consumed) *bytes_consumed = 0U;
    if (out_blocksize)  *out_blocksize  = 0U;
    if (!inbuf || in_len < 6U) return FLAC_NEED_MORE;
    if (inbuf[0] != 0xFFU || (inbuf[1] & 0xFEU) != 0xF8U) return FLAC_ERR;

    const FLACMetadataBlock_t *si = stream_info ? stream_info : &s_meta;

    BitReader br;
    br_init(br, inbuf, in_len);

    (void)br_read_uint(br, 14U); /* sync code */
    const uint32_t res_bit = br_read_uint(br, 1U);
    if (res_bit != 0U) return FLAC_ERR;

    FLACFrameHeader_t hdr{};
    hdr.blockingStrategy = static_cast<uint8_t>(br_read_uint(br, 1U));
    hdr.blockSizeCode    = static_cast<uint8_t>(br_read_uint(br, 4U));
    hdr.sampleRateCode   = static_cast<uint8_t>(br_read_uint(br, 4U));
    hdr.chanAsgn         = static_cast<uint8_t>(br_read_uint(br, 4U));
    hdr.sampleSizeCode   = static_cast<uint8_t>(br_read_uint(br, 3U));
    const uint32_t res2  = br_read_uint(br, 1U);
    if (br.eof) return FLAC_NEED_MORE;
    if (res2 != 0U || hdr.blockSizeCode == 0U || hdr.sampleRateCode == 15U) {
        return FLAC_ERR;
    }

    if (hdr.chanAsgn == 0U) {
        hdr.numChannels = 1U;
    } else if (hdr.chanAsgn == 1U || (hdr.chanAsgn >= 8U && hdr.chanAsgn <= 10U)) {
        hdr.numChannels = 2U;
    } else {
        return FLAC_ERR;
    }

    static const uint8_t kBpsTable[8] = {0U, 8U, 12U, 0U, 16U, 20U, 24U, 0U};
    if (hdr.sampleSizeCode == 0U) {
        hdr.bitsPerSample = si->bitsPerSample;
    } else if (hdr.sampleSizeCode == 3U || hdr.sampleSizeCode == 7U) {
        return FLAC_ERR;
    } else {
        hdr.bitsPerSample = kBpsTable[hdr.sampleSizeCode];
    }
    if (hdr.bitsPerSample < 8U || hdr.bitsPerSample > 32U) return FLAC_ERR;

    if (!br_read_utf8_number(br, hdr.blockingStrategy ? 7U : 6U)) {
        return br.eof ? FLAC_NEED_MORE : FLAC_ERR;
    }

    uint32_t bs = 0U;
    if (hdr.blockSizeCode == 1U) {
        bs = 192U;
    } else if (hdr.blockSizeCode <= 5U) {
        bs = 576U << (hdr.blockSizeCode - 2U);
    } else if (hdr.blockSizeCode == 6U) {
        bs = br_read_uint(br, 8U) + 1U;
    } else if (hdr.blockSizeCode == 7U) {
        bs = br_read_uint(br, 16U) + 1U;
    } else {
        bs = 256U << (hdr.blockSizeCode - 8U);
    }
    if (br.eof) return FLAC_NEED_MORE;
    if (bs == 0U || bs > FLAC_MAX_BLOCKSIZE) return FLAC_ERR;
    hdr.blockSize = bs;

    static const uint32_t kRateTable[12] = {
        0U, 88200U, 176400U, 192000U, 8000U, 16000U,
        22050U, 24000U, 32000U, 44100U, 48000U, 96000U
    };
    if (hdr.sampleRateCode == 0U) {
        hdr.sampleRate = si->sampleRate;
    } else if (hdr.sampleRateCode <= 11U) {
        hdr.sampleRate = kRateTable[hdr.sampleRateCode];
    } else if (hdr.sampleRateCode == 12U) {
        hdr.sampleRate = br_read_uint(br, 8U) * 1000U;
    } else if (hdr.sampleRateCode == 13U) {
        hdr.sampleRate = br_read_uint(br, 16U);
    } else {
        hdr.sampleRate = br_read_uint(br, 16U) * 10U;
    }
    if (br.eof) return FLAC_NEED_MORE;
    if (hdr.sampleRate == 0U) return FLAC_ERR;

    const size_t crc8_pos = br_byte_pos(br, inbuf);
    const uint32_t want_crc8 = br_read_uint(br, 8U);
    if (br.eof) return FLAC_NEED_MORE;
    if (crc8_calc(inbuf, crc8_pos) != static_cast<uint8_t>(want_crc8)) {
        return FLAC_ERR;
    }

    if (bs > s_block_cap && !FLACDecoder_AllocateBuffers(bs)) {
        return FLAC_STOP;
    }

    int32_t * __restrict__ ch0 = s_samples[0].get();
    int32_t * __restrict__ ch1 = s_samples[1].get();
    if (!ch0 || (hdr.numChannels == 2U && !ch1)) return FLAC_STOP;

    const uint32_t depth0 = static_cast<uint32_t>(hdr.bitsPerSample) +
                            ((hdr.chanAsgn == 9U) ? 1U : 0U);
    const uint32_t depth1 = static_cast<uint32_t>(hdr.bitsPerSample) +
                            ((hdr.chanAsgn == 8U || hdr.chanAsgn == 10U) ? 1U : 0U);

    if (!decode_subframe(br, depth0, bs, ch0)) {
        return br.eof ? FLAC_NEED_MORE : FLAC_ERR;
    }
    if (hdr.numChannels == 2U) {
        if (!decode_subframe(br, depth1, bs, ch1)) {
            return br.eof ? FLAC_NEED_MORE : FLAC_ERR;
        }
    }

    br_align_byte(br);
    const size_t crc16_pos = br_byte_pos(br, inbuf);
    const uint32_t want_crc16 = br_read_uint(br, 16U);
    if (br.eof) return FLAC_NEED_MORE;
    if (crc16_calc(inbuf, crc16_pos) != static_cast<uint16_t>(want_crc16)) {
        return FLAC_ERR;
    }

    /* Декорреляция стерео только после успешной проверки CRC-16. */
    if (hdr.chanAsgn == 8U) {
        for (uint32_t i = 0U; i < bs; ++i) {
            ch1[i] = static_cast<int32_t>(static_cast<uint32_t>(ch0[i]) -
                                          static_cast<uint32_t>(ch1[i]));
        }
    } else if (hdr.chanAsgn == 9U) {
        for (uint32_t i = 0U; i < bs; ++i) {
            ch0[i] = static_cast<int32_t>(static_cast<uint32_t>(ch0[i]) +
                                          static_cast<uint32_t>(ch1[i]));
        }
    } else if (hdr.chanAsgn == 10U) {
        for (uint32_t i = 0U; i < bs; ++i) {
            const int32_t side  = ch1[i];
            const uint32_t right = static_cast<uint32_t>(ch0[i]) -
                                   static_cast<uint32_t>(side >> 1);
            ch1[i] = static_cast<int32_t>(right);
            ch0[i] = static_cast<int32_t>(right + static_cast<uint32_t>(side));
        }
    }

    s_hdr = hdr;
    s_valid_blocksize = bs;
    if (out_hdr)        *out_hdr        = hdr;
    if (out_blocksize)  *out_blocksize  = bs;
    if (bytes_consumed) *bytes_consumed = crc16_pos + 2U;
    return FLAC_NONE;
}

size_t FLACReadDecodedS32(uint32_t offset, uint32_t count,
                          uint8_t channels, uint8_t bits_per_sample,
                          int32_t * __restrict__ out)
{
    if (!out || count == 0U || offset >= s_valid_blocksize) return 0U;
    const uint32_t avail = s_valid_blocksize - offset;
    const uint32_t n = (count < avail) ? count : avail;
    const uint32_t shift = (bits_per_sample < 32U) ? (32U - bits_per_sample) : 0U;
    const int32_t * __restrict__ l = s_samples[0].get() + offset;

    if (channels == 1U) {
        for (uint32_t i = 0U; i < n; ++i) {
            out[i] = static_cast<int32_t>(static_cast<uint32_t>(l[i]) << shift);
        }
        return n;
    }
    const int32_t * __restrict__ r = s_samples[1].get() + offset;
    for (uint32_t i = 0U; i < n; ++i) {
        out[i * 2U]      = static_cast<int32_t>(static_cast<uint32_t>(l[i]) << shift);
        out[i * 2U + 1U] = static_cast<int32_t>(static_cast<uint32_t>(r[i]) << shift);
    }
    return n;
}

uint64_t FLACGetTotalSamplesInStream() { return s_meta.totalSamples; }
uint8_t  FLACGetBitsPerSample()        { return s_meta.bitsPerSample; }
uint8_t  FLACGetChannels()             { return s_meta.numChannels; }
uint32_t FLACGetSampRate()             { return s_meta.sampleRate; }
uint16_t FLACGetMaxBlockSize()         { return s_meta.maxblocksize; }
