#include "oizys_dl3.h"
#include "oizys_profile.h"

#include <arm_neon.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Ridge colour strips use a three-level 8x8 Haar pyramid with unscaled integer
 * lifting steps.  The scan order, quantiser tables and rounding rules were
 * measured against the public oracle; the transform family and colour
 * arithmetic follow the public DisplayLink patent and Vino protocol notes.
 */

/*
 * Bits go out least-significant-first within each byte, ascending. Holding them in a
 * register and storing whole little-endian words is the same layout as ORing single bits
 * into zeroed memory, without the zeroing: the old writer memset 36 KB of worst-case
 * buffer per strip, 75 MB per 1080p surface, before a single bit was written.
 */
typedef struct {
    uint8_t *bytes;
    size_t capacity;
    size_t byte_count;
    uint64_t accumulator;
    unsigned held;
    int overflow;
} RidgeBits;

static const uint8_t kScanIndex[8][8] = {
    {0, 63, 2, 61, 8, 10, 55, 53},
    {1, 62, 3, 60, 12, 14, 51, 49},
    {4, 59, 6, 57, 9, 11, 54, 52},
    {5, 58, 7, 56, 13, 15, 50, 48},
    {16, 18, 47, 45, 24, 26, 39, 37},
    {20, 22, 43, 41, 28, 30, 35, 33},
    {17, 19, 46, 44, 25, 27, 38, 36},
    {21, 23, 42, 40, 29, 31, 34, 32},
};

static void ridge_bits_init(RidgeBits *bits, uint8_t *bytes, size_t capacity) {
    bits->bytes = bytes;
    bits->capacity = capacity;
    bits->byte_count = 0;
    bits->accumulator = 0;
    bits->held = 0;
    bits->overflow = 0;
}

/* make_symbol leaves every bit above count clear. At most 31 bits are held and
 * a symbol adds at most 21, so one 32-bit flush always suffices. */
static inline void ridge_put(RidgeBits *bits, uint32_t value, unsigned count) {
    bits->accumulator |= (uint64_t)value << bits->held;
    bits->held += count;
    if (bits->held >= 32) {
        if (bits->byte_count + 4 > bits->capacity) {
            bits->overflow = 1;
            bits->held -= 32;
            bits->accumulator >>= 32;
            return;
        }
        uint32_t word = (uint32_t)bits->accumulator;
        memcpy(bits->bytes + bits->byte_count, &word, sizeof(word));
        bits->byte_count += 4;
        bits->accumulator >>= 32;
        bits->held -= 32;
    }
}

/* Push the tail out of the register. Padding bits are zero because the accumulator is. */
static void ridge_bits_flush(RidgeBits *bits) {
    while (bits->held > 0) {
        if (bits->byte_count >= bits->capacity) {
            bits->overflow = 1;
            return;
        }
        bits->bytes[bits->byte_count++] = (uint8_t)bits->accumulator;
        bits->accumulator >>= 8;
        bits->held = bits->held > 8 ? bits->held - 8 : 0;
    }
}

/*
 * Signed symbol: a unary category prefix, the magnitude's low bits, then the
 * sign.  The prefix is capped per field; at the cap the terminating zero is
 * omitted because no longer category can follow.
 */
#ifndef OIZYS_CAP_SYNC
#define OIZYS_CAP_SYNC 7
#endif
#ifndef OIZYS_CAP_DC
#define OIZYS_CAP_DC 10
#endif
#ifndef OIZYS_CAP_AC
#define OIZYS_CAP_AC 10
#endif
/*
 * Luma AC stops one category below chroma.  At the maximum category the unary
 * prefix carries no terminating zero, so a luma coefficient coded with chroma's
 * ceiling emits a terminator the dock reads as an offset bit and the rest of the
 * half-strip decodes off by one.  Ridge: chroma 10, luma 9.
 */
#ifndef OIZYS_CAP_AC_LUMA
#define OIZYS_CAP_AC_LUMA 9
#endif

typedef struct {
    uint32_t word;
    unsigned count;
} Symbol;

static inline Symbol make_symbol(int32_t value, unsigned cap) {
    if (value == 0) {
        return (Symbol){0, 1};
    }
    uint32_t magnitude = (uint32_t)value;
    if (value < 0) {
        magnitude = 0u - magnitude;
    }
    unsigned category = 32u - (unsigned)__builtin_clz(magnitude);
    /* Saturate rather than fail.  A magnitude past the codebook would otherwise put
       cap+1 ones on the wire, and a decoder that stops counting at cap reads the extra
       one as an offset bit.  Clamping costs one tile its precision; overflowing costs
       the rest of the strip. */
    if (category > cap) {
        category = cap;
        magnitude = (1u << cap) - 1;
    }
    /* Prefix, offset and sign total at most 21 bits, so the whole symbol is one store.
       The offset goes out most-significant-first, which is the low bits of the reversed
       word; RBIT does that in a single instruction. */
    uint32_t word = (1u << category) - 1u;
    unsigned count = category < cap ? category + 1 : category;
    unsigned offset_bits = category - 1;
    if (offset_bits) {
        uint32_t offset = magnitude - (1u << (category - 1));
        word |= (__builtin_bitreverse32(offset) >> (32 - offset_bits)) << count;
        count += offset_bits;
    }
    word |= (uint32_t)(value > 0) << count;
    return (Symbol){word, count + 1};
}

static void ridge_symbol(RidgeBits *bits, int32_t value, unsigned cap) {
    Symbol s = make_symbol(value, cap);
    ridge_put(bits, s.word, s.count);
}

/* AC symbols dominate textured frames. Precompute the same saturated codewords
 * as the scalar writer, keeping luma and chroma ceilings separate. */
#define AC_MAX ((1 << OIZYS_CAP_AC) - 1)
static Symbol ac_table[2][2 * AC_MAX + 1];

static size_t ridge_bits_bytes(RidgeBits *bits) {
    ridge_bits_flush(bits);
    return bits->overflow ? 0 : bits->byte_count;
}

/*
 * Quantiser tables measured from the public oracle.  Row 0 covers the two
 * colour-difference planes, row 1 the luma-like plane.
 */
static const uint8_t kQuantShift[2][64] = {
    {12, 10, 10, 10, 10, 10, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11,
     11, 11, 11, 11, 11, 11, 11, 11, 12, 12, 12, 12, 12, 12, 12, 12,
     12, 12, 12, 12, 12, 12, 12, 12, 11, 11, 11, 11, 11, 11, 11, 11,
     11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 10, 10, 10, 10, 11, 10},
    {10, 10,  8,  8,  8,  8,  9,  9,  7,  7,  7,  7,  7,  7,  7,  7,
      7,  7,  7,  7,  7,  7,  7,  7,  8,  8,  8,  8,  8,  8,  8,  8,
      8,  8,  8,  8,  8,  8,  8,  8,  7,  7,  7,  7,  7,  7,  7,  7,
      7,  7,  7,  7,  7,  7,  7,  7,  9,  9,  8,  8,  8,  8, 11, 10},
};

/* Scan positions 8-23 and 40-55 are the mixed horizontal/vertical detail bands. */
static int mixed_band(unsigned scan) {
    return (scan >= 8 && scan <= 23) || (scan >= 40 && scan <= 55);
}

static int32_t quantize(unsigned plane, unsigned scan, int32_t value) {
    unsigned shift = kQuantShift[plane == 2][scan];
    /* Ridge rounds these coefficients, except that the luma plane's mixed
       detail bands truncate positives and round negatives. */
    int32_t bias = (plane == 2 && mixed_band(scan) && value >= 0) ? 0 : (1 << shift >> 1);
    return (value + bias) >> shift;
}

/* Quantize in the original 8x8 memory order. Rank is the one-based position
 * in the wire's alternating AC sequence (63, 1, 62, 2, ...). Zero is reserved
 * for the DC coefficient and also means there are no significant AC values. */
static uint8_t kInverseScan[64];   /* scan position -> offset within the 8x8 block */
static int32_t kNegShift[2][64];   /* negated, because SSHL shifts right on negatives */
static int32_t kBias[2][64];
static int32_t kMixedMask[64];     /* all ones where the luma plane truncates positives */
static uint8_t kScanAt[64], kOffsetAt[64];
static uint32_t kRank[64];

__attribute__((constructor)) static void build_scan_tables(void) {
    for (int i = -AC_MAX; i <= AC_MAX; ++i) {
        ac_table[0][i + AC_MAX] = make_symbol(i, OIZYS_CAP_AC);
        ac_table[1][i + AC_MAX] = make_symbol(i, OIZYS_CAP_AC_LUMA);
    }
    for (unsigned row = 0; row < 8; row++) {
        for (unsigned column = 0; column < 8; column++) {
            kInverseScan[kScanIndex[row][column]] = (uint8_t)(row * 8 + column);
        }
    }
    for (unsigned scan = 0; scan < 64; scan++) {
        unsigned offset = kInverseScan[scan];
        for (unsigned luma = 0; luma < 2; luma++) {
            unsigned shift = kQuantShift[luma][scan];
            kNegShift[luma][offset] = -(int32_t)shift;
            kBias[luma][offset] = (int32_t)(1u << shift) >> 1;
        }
        kMixedMask[offset] = mixed_band(scan) ? -1 : 0;
    }
    for (unsigned position = 0; position < 63; position++) {
        uint8_t scan = (uint8_t)((position & 1) ? (position + 1) / 2 : 63 - position / 2);
        kScanAt[position + 1] = scan;
        kOffsetAt[position + 1] = kInverseScan[scan];
        kRank[kInverseScan[scan]] = position + 1;
    }
}

/*
 * Test seam. The scalar quantiser above is the definition of correct; the derived tables
 * and their vector path below are an optimisation that has to agree with it exactly.
 * Exposed so the suite can check that agreement over the whole input range rather than
 * trusting that the tables were transcribed correctly.
 */
int32_t oizys_quantize_reference(unsigned plane, unsigned scan, int32_t value) {
    return (plane > 2 || scan > 63) ? 0 : quantize(plane, scan, value);
}

/* Scan order for a coefficient position, and the position ordering itself, both exposed
   for the same reason. */
unsigned oizys_scan_index(unsigned row, unsigned column) {
    return (row > 7 || column > 7) ? 0 : kScanIndex[row][column];
}

/* Quantize four contiguous coefficients at once. Mask out zero coefficients
 * and keep the largest remaining rank, avoiding a second backwards scan. */
static uint8_t quantize_block(unsigned plane, const int32_t *transformed, int32_t *out) {
    unsigned luma = plane == 2;
    const int32_t *negative_shift = kNegShift[luma];
    const int32_t *bias_table = kBias[luma];
    const int32x4_t zero = vdupq_n_s32(0);
    uint32x4_t last = vdupq_n_u32(0);
    for (unsigned offset = 0; offset < 64; offset += 4) {
        int32x4_t value = vld1q_s32(transformed + offset);
        int32x4_t bias = vld1q_s32(bias_table + offset);
        if (luma) {
            int32x4_t mixed = vld1q_s32(kMixedMask + offset);
            int32x4_t non_negative = vreinterpretq_s32_u32(vcgeq_s32(value, zero));
            bias = vbicq_s32(bias, vandq_s32(mixed, non_negative));
        }
        int32x4_t q = vshlq_s32(vaddq_s32(value, bias), vld1q_s32(negative_shift + offset));
        vst1q_s32(out + offset, q);
        uint32x4_t rank = vandq_u32(vtstq_s32(q, q), vld1q_u32(kRank + offset));
        last = vmaxq_u32(last, rank);
    }
    return (uint8_t)vmaxvq_u32(last);
}

/*
 * Test seam. Runs the vector quantiser and the scalar one over the same coefficients and
 * counts disagreements. The scalar version is the definition; the tables and NEON path
 * below are an optimisation, and this is what proves the optimisation did not change the
 * answer. Returns 0 when they agree everywhere.
 */
int oizys_encode_selftest(int32_t (*generate)(void *context, unsigned index), void *context,
                          unsigned rounds) {
    int mismatches = 0;
    for (unsigned round = 0; round < rounds; round++) {
        int32_t transformed[64], vector_result[64];
        for (unsigned i = 0; i < 64; i++) {
            transformed[i] = generate ? generate(context, i) : (int32_t)(i * 977) - 32768;
        }
        for (unsigned plane = 0; plane < 3; plane++) {
            uint8_t last = quantize_block(plane, transformed, vector_result);
            unsigned expected_last = 0;
            for (unsigned scan = 0; scan < 64; scan++) {
                int32_t expected = quantize(plane, scan, transformed[kInverseScan[scan]]);
                if (vector_result[kInverseScan[scan]] != expected) {
                    mismatches++;
                }
                unsigned rank = scan < 32 ? 2 * scan : 2 * (63 - scan) + 1;
                if (expected && rank > expected_last) expected_last = rank;
            }
            if (last != expected_last) mismatches++;
        }
    }
    return mismatches;
}

/* Test seam: the scan tables the vector path depends on. */
unsigned oizys_inverse_scan(unsigned scan) {
    return scan < 64 ? kInverseScan[scan] : 0;
}

static void haar_pyramid(int32_t values[64]) {
    int32_t scratch[8];
    for (unsigned size = 8; size >= 2; size >>= 1) {
        unsigned half = size >> 1;
        for (unsigned y = 0; y < size; y++) {
            for (unsigned x = 0; x < half; x++) {
                int32_t a = values[y * 8 + 2 * x];
                int32_t b = values[y * 8 + 2 * x + 1];
                scratch[x] = a + b;
                scratch[half + x] = a - b;
            }
            memcpy(values + y * 8, scratch, size * sizeof(*scratch));
        }
        for (unsigned x = 0; x < size; x++) {
            for (unsigned y = 0; y < half; y++) {
                int32_t a = values[(2 * y) * 8 + x];
                int32_t b = values[(2 * y + 1) * 8 + x];
                scratch[y] = a + b;
                scratch[half + y] = a - b;
            }
            for (unsigned y = 0; y < size; y++) {
                values[y * 8 + x] = scratch[y];
            }
        }
    }
}

static void put_u16le(uint8_t *bytes, uint16_t value) {
    memcpy(bytes, &value, sizeof(value));
}

static inline int uniform_plane(const int32_t *samples) {
    int32x4_t first = vdupq_n_s32(samples[0]);
    int32x4_t different = vdupq_n_s32(0);
    for (unsigned i = 0; i < 64; i += 4) {
        different = vorrq_s32(different, veorq_s32(vld1q_s32(samples + i), first));
    }
    return vmaxvq_u32(vreinterpretq_u32_s32(different)) == 0;
}

size_t oizys_video_colour_strip_planes(uint8_t *out, size_t capacity, uint16_t x, uint16_t y,
                                       const int32_t *planes) {
    if (!out || !planes || capacity < 54) {
        return 0;
    }

    /* A constant plane has only a DC coefficient, the sum of all 64 samples.
       This is common even over detailed text, where both colour differences are flat.
       last == 0 prevents the writer from reading any uninitialized AC coefficients. */
    int32_t coefficients[16][3][64];
    uint8_t last[16][3];
    for (unsigned block = 0; block < 16; block++) {
        for (unsigned plane = 0; plane < 3; plane++) {
            const int32_t *samples = planes + (block * 3 + plane) * 64;
            if (uniform_plane(samples)) {
                coefficients[block][plane][0] = quantize(plane, 0, samples[0] * 64);
                last[block][plane] = 0;
                continue;
            }
            int32_t transformed[64];
            memcpy(transformed, samples, sizeof(transformed));
            OIZYS_PROFILE_BEGIN(haar, OIZYS_ZONE_HAAR);
            haar_pyramid(transformed);
            OIZYS_PROFILE_END(haar, OIZYS_ZONE_HAAR);
            OIZYS_PROFILE_BEGIN(quant, OIZYS_ZONE_QUANTIZE);
            last[block][plane] = quantize_block(plane, transformed, coefficients[block][plane]);
            OIZYS_PROFILE_END(quant, OIZYS_ZONE_QUANTIZE);
        }
    }

    OIZYS_PROFILE_BEGIN(entropy, OIZYS_ZONE_ENTROPY);
    /* 48 sync/DC pairs at most 15 + 21 bits each, then 24 planes per row
       with at most 63 AC symbols of 21 bits each (216 and 3969 bytes). */
    uint8_t main_bytes[256];
    uint8_t row_bytes[2][4096];
    RidgeBits main;
    RidgeBits rows[2];
    ridge_bits_init(&main, main_bytes, sizeof(main_bytes));
    ridge_bits_init(&rows[0], row_bytes[0], sizeof(row_bytes[0]));
    ridge_bits_init(&rows[1], row_bytes[1], sizeof(row_bytes[1]));

    for (unsigned block = 0; block < 16; block++) {
        for (unsigned plane = 0; plane < 3; plane++) {
            int value = kScanAt[last[block][plane]];
            if (plane == 2) {
                value -= 32;
            } else if (value >= 32) {
                value -= 64;
            }
            ridge_symbol(&main, value, OIZYS_CAP_SYNC);
        }
    }

    int32_t previous[3] = {0, 0, 0};
    for (unsigned block = 0; block < 16; block++) {
        for (unsigned plane = 0; plane < 3; plane++) {
            int32_t dc = coefficients[block][plane][0];
            ridge_symbol(&main, dc - previous[plane], OIZYS_CAP_DC);
            previous[plane] = dc;
        }
    }

    for (unsigned block = 0; block < 16; block++) {
        RidgeBits *row = &rows[block / 8];
        for (unsigned plane = 0; plane < 3; plane++) {
            if (last[block][plane] == 0) {
                continue;
            }
            const Symbol *table = ac_table[plane == 2] + AC_MAX;
            for (unsigned position = 1; position <= last[block][plane]; position++) {
                int32_t value = coefficients[block][plane][kOffsetAt[position]];
                int index = value > AC_MAX ? AC_MAX : value < -AC_MAX ? -AC_MAX : value;
                Symbol symbol = table[index];
                ridge_put(row, symbol.word, symbol.count);
            }
        }
    }

    size_t main_length = ridge_bits_bytes(&main);
    size_t row0_length = ridge_bits_bytes(&rows[0]);
    size_t row1_length = ridge_bits_bytes(&rows[1]);
    if (!main_length || rows[0].overflow || rows[1].overflow) {
        return 0;
    }
    size_t main_padded = (main_length + 1) & ~(size_t)1;
    size_t row0_padded = (row0_length + 1) & ~(size_t)1;
    size_t row1_padded = (row1_length + 1) & ~(size_t)1;
    size_t main_end = 16 + main_padded + 2;
    size_t second_row = main_end + row0_padded;
    size_t length = second_row + row1_padded;
    if (length > capacity || length > UINT16_MAX) {
        return 0;
    }

    memset(out, 0, length);
    out[0] = 0x01;
    out[1] = 0x28;
    put_u16le(out + 2, x);
    put_u16le(out + 4, y);
    put_u16le(out + 10, (uint16_t)main_end);
    put_u16le(out + 12, (uint16_t)second_row);
    memcpy(out + 16, main_bytes, main_length);
    memcpy(out + main_end, row_bytes[0], row0_length);
    memcpy(out + second_row, row_bytes[1], row1_length);
    OIZYS_PROFILE_END(entropy, OIZYS_ZONE_ENTROPY);
    return length;
}

/* Widen eight int16 lanes to int32 and scale by 64, the encoder's fixed-point step. */
static inline void store_scaled(int32_t *out, int16x8_t value) {
    vst1q_s32(out, vshlq_n_s32(vmovl_s16(vget_low_s16(value)), 6));
    vst1q_s32(out + 4, vshlq_n_s32(vmovl_s16(vget_high_s16(value)), 6));
}

/*
 * Brightness scales from black -- out = in * g -- so unity is its ceiling and every value
 * below it darkens. Contrast pivots on mid-grey instead: out = (in - 128) * c + 128, which
 * has to be able to go both ways to mean anything, so that one runs either side of unity.
 * Above it, highlights clip and shadows crush, which is what raising contrast on a monitor
 * does too.
 */
static int g_gain_q8 = 256;
static int g_contrast_q8 = 256;
/* Night-light style warmth, 0..100 percent. Only green and blue are pulled down, so it is
   a tint rather than a brightness change. */
static int g_warmth_pct = 0;

/*
 * Per-channel correction, as three 256-entry tables.
 *
 * A per-channel correction does not commute with the plane transform -- blue_delta is B
 * minus G, so scaling B and G differently is not a scaling of blue_delta -- so it has to
 * happen on the pixels, before the transform. That is what this is.
 *
 * NULL until a calibration is installed, and then the tables are read-only for the life of
 * the frame: they are swapped between frames, never during one.
 */
static const uint8_t (*g_channel_lut)[256];

/*
 * Brightness and contrast live here too, composed into the same tables.
 *
 * They used to be applied afterwards, as a scale and a lift on the three planes. That is
 * algebraically the same transform -- the planes are linear in R, G and B -- right up to the
 * point where a value leaves 0..255, and then it is not the same at all. A real monitor
 * clips per channel: raise contrast and a bright red clips its red and keeps its green and
 * blue. Clamping planes clips a channel *difference* and a luma independently of each other,
 * which is not any RGB triple, so the reconstruction on the far side of the dock came back
 * as blocks of wrong colour. Brightness alone was safe; anything that pushed a channel out
 * of range was not, which is why this looked like it half worked.
 *
 * Done on the pixels it is exact and it is free: the LUT pass already existed for the
 * calibration, and this composes into it, so a head with both set costs one table lookup
 * rather than a lookup and a per-plane multiply.
 */
static uint8_t g_tone_lut[3][256];
/* What the converter actually reads: the calibration alone, the composed table, or NULL. */
static const uint8_t (*g_active_lut)[256];

/* Contrast about mid-grey, then brightness from black -- the same order, and the same
   arithmetic, as DisplayTint's gamma ramp, so a head and a Sidecar iPad set to the same two
   numbers look the same. */
static uint8_t tone_map(int level) {
    int shaped = 128 + (((level - 128) * g_contrast_q8 + 128) >> 8);
    shaped = shaped < 0 ? 0 : shaped > 255 ? 255 : shaped;
    int lit = (shaped * g_gain_q8 + 128) >> 8;
    return (uint8_t)(lit < 0 ? 0 : lit > 255 ? 255 : lit);
}

static void rebuild_active_lut(void) {
    if (g_gain_q8 == 256 && g_contrast_q8 == 256 && g_warmth_pct == 0) {
        /* Unity has to stay byte-for-byte free, so no table is installed for it. */
        g_active_lut = g_channel_lut;
        return;
    }
    /* Red, green, blue. At 100% green keeps ~82% and blue ~52%, about full Night Shift. */
    const int warm_q8[3] = {256, 256 - g_warmth_pct * 46 / 100, 256 - g_warmth_pct * 123 / 100};
    for (int channel = 0; channel < 3; channel++) {
        for (int level = 0; level < 256; level++) {
            int toned = tone_map(g_channel_lut ? g_channel_lut[channel][level] : level);
            g_tone_lut[channel][level] = (uint8_t)((toned * warm_q8[channel] + 128) >> 8);
        }
    }
    g_active_lut = (const uint8_t (*)[256])g_tone_lut;
}

void oizys_video_set_channel_lut(const uint8_t (*tables)[256]) {
    g_channel_lut = tables;
    rebuild_active_lut();
}

const uint8_t (*oizys_video_active_lut(void))[256] {
    return g_active_lut;
}

/* The calibration's own presence, not the composed table's: brightness is not a calibration
   and must not read as one. */
int oizys_video_has_channel_lut(void) {
    return g_channel_lut != NULL;
}

void oizys_video_set_gain(int gain_q8) {
    g_gain_q8 = gain_q8 < 0 ? 0 : gain_q8 > 256 ? 256 : gain_q8;
    rebuild_active_lut();
}

int oizys_video_gain(void) {
    return g_gain_q8;
}

void oizys_video_set_contrast(int contrast_q8) {
    g_contrast_q8 = contrast_q8 < 128 ? 128 : contrast_q8 > 384 ? 384 : contrast_q8;
    rebuild_active_lut();
}

int oizys_video_contrast(void) {
    return g_contrast_q8;
}

void oizys_video_set_warmth(int percent) {
    g_warmth_pct = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    rebuild_active_lut();
}

int oizys_video_warmth(void) {
    return g_warmth_pct;
}

/*
 * Eight bytes through a 256-entry table.
 *
 * vqtbl4q_u8 looks up 64 entries and yields zero for any index at or above 64, so four of
 * them cover the range: each one is offset by 64 and the wrap-around puts every index
 * outside its own quarter above 64, where it reads as zero. Exactly one quarter answers for
 * any index, so an OR combines them without a select.
 */
static inline uint8x8_t table_lookup(const uint8x16x4_t *table, uint8x8_t index) {
    uint8x16_t wide = vcombine_u8(index, index);
    uint8x16_t out = vqtbl4q_u8(table[0], wide);
    out = vorrq_u8(out, vqtbl4q_u8(table[1], vsubq_u8(wide, vdupq_n_u8(64))));
    out = vorrq_u8(out, vqtbl4q_u8(table[2], vsubq_u8(wide, vdupq_n_u8(128))));
    out = vorrq_u8(out, vqtbl4q_u8(table[3], vsubq_u8(wide, vdupq_n_u8(192))));
    return vget_low_u8(out);
}

static inline void load_table(uint8x16x4_t *out, const uint8_t *source) {
    for (int quarter = 0; quarter < 4; quarter++) {
        out[quarter] = vld1q_u8_x4(source + quarter * 64);
    }
}

/*
 * Eight BGRA pixels to the three planes. vld4 deinterleaves the channels in the load, which
 * is the whole reason this is worth vectorising: the scalar version re-read each pixel's
 * bytes one at a time. Everything stays in int16 — the widest intermediate is
 * green + ((red_delta + blue_delta) >> 2), which spans -128..382.
 */
static inline void convert_pixel_row(const uint8_t *pixels, int32_t *blue_plane,
                                     int32_t *red_plane, int32_t *luma_plane,
                                     const uint8x16x4_t *tables) {
    uint8x8x4_t bgra = vld4_u8(pixels);
    if (tables) {
        /* vld4 has already separated the channels, so this is the cheapest point in the
         * frame at which a per-channel table can be applied. */
        bgra.val[0] = table_lookup(tables + 8, bgra.val[0]);   /* blue  */
        bgra.val[1] = table_lookup(tables + 4, bgra.val[1]);   /* green */
        bgra.val[2] = table_lookup(tables + 0, bgra.val[2]);   /* red   */
    }
    int16x8_t blue = vreinterpretq_s16_u16(vmovl_u8(bgra.val[0]));
    int16x8_t green = vreinterpretq_s16_u16(vmovl_u8(bgra.val[1]));
    int16x8_t red = vreinterpretq_s16_u16(vmovl_u8(bgra.val[2]));
    int16x8_t red_delta = vsubq_s16(red, green);
    int16x8_t blue_delta = vsubq_s16(blue, green);
    store_scaled(blue_plane, blue_delta);
    store_scaled(red_plane, red_delta);
    store_scaled(luma_plane,
                 vaddq_s16(green, vshrq_n_s16(vaddq_s16(red_delta, blue_delta), 2)));
}

/*
 * One strip, converted through whatever table is installed and encoded.
 *
 * Brightness, contrast and the calibration are all one table lookup here, applied to the
 * pixels before the transform. They dim the signal Oizys sends. None of them is the
 * monitor's backlight, which lives behind the panel's own controls and is not reachable over
 * a DisplayLink output.
 */
size_t oizys_video_colour_strip_bgra(uint8_t *out, size_t capacity, uint16_t x, uint16_t y,
                                     const uint8_t *bgra, size_t stride, uint32_t width,
                                     uint32_t height) {
    /* Keep the public wrapper's trust-boundary checks here: every caller (driver, tests,
       and future bindings) gets the same safe failure instead of descending into memset. */
    if (!out || !bgra || !width || !height || x >= width || y >= height ||
        stride < (size_t)width * 4) {
        return 0;
    }
    OIZYS_PROFILE_BEGIN(strip, OIZYS_ZONE_STRIP);
    OIZYS_PROFILE_BEGIN(convert, OIZYS_ZONE_CONVERT);
    int32_t planes[16][3][64];
    /* Twelve vector registers' worth, loaded once per strip rather than once per row. */
    uint8x16x4_t tables[12];
    const uint8x16x4_t *active = NULL;
    if (g_active_lut) {
        load_table(tables + 0, g_active_lut[0]);
        load_table(tables + 4, g_active_lut[1]);
        load_table(tables + 8, g_active_lut[2]);
        active = tables;
    }
    if ((size_t)x + OIZYS_STRIP_W <= width && (size_t)y + OIZYS_STRIP_H <= height) {
        /* Whole strip inside the surface: every sample is written, so no clearing pass. */
        for (unsigned block = 0; block < 16; block++) {
            const uint8_t *rows =
                bgra + (size_t)(y + (block / 8) * 8) * stride + (size_t)(x + (block % 8) * 8) * 4;
            for (unsigned py = 0; py < 8; py++) {
                convert_pixel_row(rows + (size_t)py * stride, &planes[block][0][py * 8],
                                  &planes[block][1][py * 8], &planes[block][2][py * 8], active);
            }
        }
    } else {
        memset(planes, 0, sizeof(planes));
        for (unsigned block = 0; block < 16; block++) {
            unsigned block_x = block % 8;
            unsigned block_y = block / 8;
            for (unsigned py = 0; py < 8; py++) {
                uint32_t source_y = (uint32_t)y + block_y * 8 + py;
                for (unsigned px = 0; px < 8; px++) {
                    uint32_t source_x = (uint32_t)x + block_x * 8 + px;
                    if (source_x >= width || source_y >= height) {
                        continue;
                    }
                    const uint8_t *pixel = bgra + (size_t)source_y * stride + (size_t)source_x * 4;
                    int blue = pixel[0];
                    int green = pixel[1];
                    int red = pixel[2];
                    if (g_active_lut) {
                        red = g_active_lut[0][red];
                        green = g_active_lut[1][green];
                        blue = g_active_lut[2][blue];
                    }
                    int red_delta = red - green;
                    int blue_delta = blue - green;
                    unsigned sample = py * 8 + px;
                    planes[block][0][sample] = 64 * blue_delta;
                    planes[block][1][sample] = 64 * red_delta;
                    planes[block][2][sample] =
                        64 * green + 64 * ((red_delta + blue_delta) >> 2);
                }
            }
        }
    }
    OIZYS_PROFILE_END(convert, OIZYS_ZONE_CONVERT);
    size_t encoded = oizys_video_colour_strip_planes(out, capacity, x, y, &planes[0][0][0]);
    OIZYS_PROFILE_END(strip, OIZYS_ZONE_STRIP);
    return encoded;
}
