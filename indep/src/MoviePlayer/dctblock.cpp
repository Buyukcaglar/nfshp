#include "DCTImage.h"
#include "MV3Codec.h"

#include <array>
#include <cstddef>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define HP2_MV3_NEON 1
#endif
#include <limits>
#include <stdexcept>

namespace hp2::movie {
DCTBlockState movieDctBlockState{2, 2, 0, 0};
namespace {

// R5900 integer butterflies wrap32-bit additions/products and perform signed
// shifts. Express those operations directly without host signed-overflow UB.
// GCC converts an out-of-range unsigned value to int32 modulo 2^32 and shifts negative values
// arithmetically (documented implementation-defined behaviour), so the plain operations below
// are the R5900's wrapped arithmetic exactly, without the branches the portable spellings
// cost on the PPU (run 129). Checked here, in the compiler that builds every port.
static_assert(static_cast<std::int32_t>(0xffffffffu) == -1 && (-5 >> 1) == -3 && (-1 >> 8) == -1,
    "MV3 transforms need modular conversion and arithmetic shifts");
inline std::int32_t signedWord(std::uint32_t word) noexcept {
    return static_cast<std::int32_t>(word);
}
inline std::int32_t sum(std::int32_t left, std::int32_t right) noexcept {
    return signedWord(static_cast<std::uint32_t>(left) + static_cast<std::uint32_t>(right));
}
inline std::int32_t difference(std::int32_t left, std::int32_t right) noexcept {
    return signedWord(static_cast<std::uint32_t>(left) - static_cast<std::uint32_t>(right));
}
inline std::int32_t product(std::int32_t left, std::int32_t right) noexcept {
    return signedWord(static_cast<std::uint32_t>(left) * static_cast<std::uint32_t>(right));
}
inline std::int32_t shifted(std::int32_t value, unsigned amount) noexcept {
    return value >> amount;
}

// Exactly the two-frequency butterfly used in both passes of IDCT4/Add4.
// Input coefficients are compact2x2; quantizers remain the full8x8 table.
std::array<std::int32_t, 8> twoFrequencies(std::int32_t dc, std::int32_t ac) noexcept {
    const auto cosine473 = shifted(product(ac, 473), 8);
    const auto cosine362 = shifted(product(ac, 362), 8);
    const auto cosine277 = shifted(product(ac, 277), 8);
    const auto first = difference(cosine473, ac);
    const auto second = difference(cosine362, first);
    const auto third = sum(difference(cosine277, cosine473), second);
    return {{sum(dc, ac), sum(dc, first), sum(dc, second), difference(dc, third),
              sum(dc, third), difference(dc, second), difference(dc, first), difference(dc, ac)}};
}

std::uint8_t clipped(std::int32_t value, bool centered) {
    // Both pointers borrow the SAME actual768-byte Codec-owned clamp array.
    // This is an inlined source table lookup, not a second clipping owner.
    // One unsigned index test replaces the 64-bit address arithmetic (PS3 run 128: the
    // movie decode's per-pixel cost); the same entries are read, the same values thrown.
    const auto& state = movieCodecShared;
    const auto* base = state.clamp.data();
    const auto index = ((centered ? state.dctClampZero : state.clampZero) - base) + static_cast<std::ptrdiff_t>(value);
    if (static_cast<std::size_t>(index) >= state.clamp.size())
        throw std::out_of_range("MV3 IDCT sample exceeds authored clamp storage");
    return base[index];
}

void requireBlock(const std::int16_t* coefficients, const std::int16_t* quantizer,
                   std::uint8_t* output, std::int32_t pitch) {
    if (coefficients == nullptr || quantizer == nullptr || output == nullptr || pitch < 8)
        throw std::invalid_argument("MV3 IDCT requires coefficients, quantizer and8-byte output rows");
}

std::array<std::array<std::int32_t, 2>, 8> firstPass(
    const std::int16_t* coefficients, const std::int16_t* quantizer) noexcept {
    std::array<std::array<std::int32_t, 2>, 8> intermediate;
    for (std::size_t column = 0; column < 2; ++column) {
        const auto dc = product(coefficients[column], quantizer[column]);
        const auto ac = product(coefficients[column + 2], quantizer[column + 8]);
        const auto transformed = twoFrequencies(dc, ac);
        for (std::size_t row = 0; row < 8; ++row)
            intermediate[row][column] = transformed[row];
    }
    return intermediate;
}

// Full8-frequency inverse butterfly from PAL233C68..233D9C and its second
// pass. Each rounding site is kept before the following sum/difference.
std::array<std::int32_t, 8> eightFrequencies(const std::array<std::int32_t, 8>& frequency) noexcept {
    const auto evenSum = sum(frequency[2], frequency[6]);
    const auto evenRotation = shifted(product(difference(frequency[2], frequency[6]), 362), 8);
    const auto evenDifference = difference(evenRotation, evenSum);
    const auto oddDifferenceA = difference(frequency[5], frequency[3]);
    const auto oddDifferenceB = difference(frequency[1], frequency[7]);
    const auto oddSumA = sum(frequency[5], frequency[3]);
    const auto oddSumB = sum(frequency[1], frequency[7]);
    const auto coupled = shifted(product(sum(oddDifferenceA, oddDifferenceB), 473), 8);
    const auto oddRotatedA = sum(shifted(product(oddDifferenceA, -669), 8), coupled);
    const auto oddRotatedB = difference(shifted(product(oddDifferenceB, 277), 8), coupled);
    const auto oddRotation = shifted(product(difference(oddSumB, oddSumA), 362), 8);
    const auto oddTotal = sum(oddSumA, oddSumB);
    const auto oddMiddleA = difference(oddRotatedA, oddTotal);
    const auto oddMiddleB = difference(oddRotation, oddMiddleA);
    const auto oddMiddleC = sum(oddRotatedB, oddMiddleB);
    const auto baseSum = sum(frequency[0], frequency[4]);
    const auto baseDifference = difference(frequency[0], frequency[4]);
    const auto even0 = sum(baseSum, evenSum);
    const auto even1 = sum(baseDifference, evenDifference);
    const auto even2 = difference(baseDifference, evenDifference);
    const auto even3 = difference(baseSum, evenSum);
    return {{sum(even0, oddTotal), sum(even1, oddMiddleA), sum(even2, oddMiddleB),
        difference(even3, oddMiddleC), sum(even3, oddMiddleC), difference(even2, oddMiddleB),
        difference(even1, oddMiddleA), difference(even0, oddTotal)}};
}

std::array<std::array<std::int32_t, 8>, 8> fullFirstPass(
    const std::int16_t* coefficients, const std::int16_t* quantizer) noexcept {
    std::array<std::array<std::int32_t, 8>, 8> intermediate;
    for (std::size_t column = 0; column < 8; ++column) {
        std::array<std::int32_t, 8> frequency;
        for (std::size_t row = 0; row < 8; ++row)
            frequency[row] = product(coefficients[row * 8 + column], quantizer[row * 8 + column]);
        const auto transformed = eightFrequencies(frequency);
        for (std::size_t row = 0; row < 8; ++row)
            intermediate[row][column] = transformed[row];
    }
    return intermediate;
}

std::int16_t signedHalf(std::uint32_t word) noexcept {
    const auto half = word & 0xffffu;
    return static_cast<std::int16_t>(half <= 0x7fffu ? static_cast<std::int32_t>(half) :
        static_cast<std::int32_t>(half) - 0x10000);
}

// The reference passes extract and sign-extend bits16..31 of EACH64-bit
// product, before the following sums. This is different from the AAN path's
// wrapped32-bit products followed by an8-bit arithmetic shift.
std::int32_t referenceProduct(std::int32_t value, std::int32_t cosine) noexcept {
    const auto wide = static_cast<std::int64_t>(value) * cosine;
    return signedHalf(static_cast<std::uint32_t>(static_cast<std::uint64_t>(wide) >> 16));
}

std::array<std::int32_t, 8> referenceFrequencies(const std::array<std::int32_t, 8>& x) noexcept {
    const auto h0 = referenceProduct(x[0], 23170);
    const auto h4 = referenceProduct(x[4], 23170);
    const auto evenPlus = sum(h0, h4);
    const auto evenMinus = difference(h0, h4);
    const auto a = sum(referenceProduct(x[2], 30274), referenceProduct(x[6], 12540));
    const auto b = difference(referenceProduct(x[6], 30274), referenceProduct(x[2], 12540));
    const auto p = sum(referenceProduct(x[1], 32138), referenceProduct(x[7], 6393));
    const auto q = sum(referenceProduct(x[3], 27246), referenceProduct(x[5], 18205));
    const auto r = difference(referenceProduct(x[5], 27246), referenceProduct(x[3], 18205));
    const auto s = difference(referenceProduct(x[7], 32138), referenceProduct(x[1], 6393));
    const auto rotatedP = referenceProduct(product(difference(p, q), 2), 23170);
    const auto rotatedR = referenceProduct(product(sum(r, s), 2), 23170);
    const auto oddSum = sum(p, q);
    const auto oddDifference = difference(s, r);
    const auto b0 = sum(evenPlus, a);
    const auto b1 = sum(evenMinus, rotatedP);
    const auto b2 = difference(evenMinus, rotatedP);
    const auto b3 = difference(evenPlus, a);
    const auto c0 = sum(rotatedR, b);
    const auto c1 = difference(b, rotatedR);
    return {{sum(b0, oddSum), difference(b1, c0), sum(b1, c0), difference(b3, oddDifference),
        sum(b3, oddDifference), sum(b2, c1), difference(b2, c1), difference(b0, oddSum)}};
}

struct ButterflyRange {
    std::int32_t minimum = std::numeric_limits<std::int32_t>::max();
    std::int32_t maximum = std::numeric_limits<std::int32_t>::min();
    void Include(std::int32_t value) noexcept {
        // The source's maximum test is in the ELSE path of the minimum test.
        // Keep that order, including the first/new-minimum observations.
        if (value < minimum) minimum = value;
        else if (maximum < value) maximum = value;
    }
};

// Mode0 observes the actual first-pass butterfly intermediates, in source
// order. These are persistent CPU diagnostics, not PS2 cache/transport work.
void recordButterflyRange(const std::array<std::int32_t, 8>& x,
                          const std::array<std::int32_t, 8>& transformed,
                          ButterflyRange& range) noexcept {
    for (auto i : {0u, 2u, 4u, 6u}) range.Include(x[i]);
    const auto baseSum = sum(x[0], x[4]);
    const auto baseDifference = difference(x[0], x[4]);
    range.Include(baseSum); range.Include(baseDifference);
    const auto evenSum = sum(x[2], x[6]);
    const auto evenDifference = difference(shifted(product(difference(x[2], x[6]), 362), 8), evenSum);
    range.Include(evenSum); range.Include(evenDifference);
    range.Include(sum(baseSum, evenSum)); range.Include(sum(baseDifference, evenDifference));
    range.Include(difference(baseDifference, evenDifference)); range.Include(difference(baseSum, evenSum));
    for (auto i : {1u, 3u, 5u, 7u}) range.Include(x[i]);
    const auto differenceA = difference(x[5], x[3]);
    const auto differenceB = difference(x[1], x[7]);
    const auto sumA = sum(x[5], x[3]);
    const auto sumB = sum(x[1], x[7]);
    range.Include(differenceA); range.Include(sumB); range.Include(differenceB); range.Include(sumA);
    const auto total = sum(sumA, sumB);
    const auto rotation = shifted(product(difference(sumB, sumA), 362), 8);
    range.Include(total); range.Include(rotation);
    const auto coupled = shifted(product(sum(differenceA, differenceB), 473), 8);
    const auto rotatedB = difference(shifted(product(differenceB, 277), 8), coupled);
    const auto rotatedA = sum(shifted(product(differenceA, -669), 8), coupled);
    range.Include(coupled); range.Include(rotatedB); range.Include(rotatedA);
    const auto middleA = difference(rotatedA, total);
    const auto middleB = difference(rotation, middleA);
    const auto middleC = sum(rotatedB, middleB);
    range.Include(middleC); range.Include(middleB); range.Include(middleA);
    for (auto value : transformed) range.Include(value);
}

#if HP2_MV3_NEON
// ARM NEON (PS Vita): the same full 8x8 transform, four columns or rows per vector. Every lane
// operation is the scalar one above: a wrapping 32-bit add/subtract (vadd/vsub), the low 32 bits
// of the product (vmul), an arithmetic shift (vshr), so the results are identical bit for bit.
struct Block32 {
    int32x4_t row[8][2]; // [row][columns 0-3, 4-7]
};
inline int32x4_t rotate(int32x4_t value, int32_t cosine) { return vshrq_n_s32(vmulq_n_s32(value, cosine), 8); }

// eightFrequencies over four independent lanes: f[0..7] in, t[0..7] out.
inline void eightFrequencies4(const int32x4_t f[8], int32x4_t t[8]) {
    const auto evenSum = vaddq_s32(f[2], f[6]);
    const auto evenRotation = rotate(vsubq_s32(f[2], f[6]), 362);
    const auto evenDifference = vsubq_s32(evenRotation, evenSum);
    const auto oddDifferenceA = vsubq_s32(f[5], f[3]);
    const auto oddDifferenceB = vsubq_s32(f[1], f[7]);
    const auto oddSumA = vaddq_s32(f[5], f[3]);
    const auto oddSumB = vaddq_s32(f[1], f[7]);
    const auto coupled = rotate(vaddq_s32(oddDifferenceA, oddDifferenceB), 473);
    const auto oddRotatedA = vaddq_s32(rotate(oddDifferenceA, -669), coupled);
    const auto oddRotatedB = vsubq_s32(rotate(oddDifferenceB, 277), coupled);
    const auto oddRotation = rotate(vsubq_s32(oddSumB, oddSumA), 362);
    const auto oddTotal = vaddq_s32(oddSumA, oddSumB);
    const auto oddMiddleA = vsubq_s32(oddRotatedA, oddTotal);
    const auto oddMiddleB = vsubq_s32(oddRotation, oddMiddleA);
    const auto oddMiddleC = vaddq_s32(oddRotatedB, oddMiddleB);
    const auto baseSum = vaddq_s32(f[0], f[4]);
    const auto baseDifference = vsubq_s32(f[0], f[4]);
    const auto even0 = vaddq_s32(baseSum, evenSum);
    const auto even1 = vaddq_s32(baseDifference, evenDifference);
    const auto even2 = vsubq_s32(baseDifference, evenDifference);
    const auto even3 = vsubq_s32(baseSum, evenSum);
    t[0] = vaddq_s32(even0, oddTotal); t[1] = vaddq_s32(even1, oddMiddleA);
    t[2] = vaddq_s32(even2, oddMiddleB); t[3] = vsubq_s32(even3, oddMiddleC);
    t[4] = vaddq_s32(even3, oddMiddleC); t[5] = vsubq_s32(even2, oddMiddleB);
    t[6] = vsubq_s32(even1, oddMiddleA); t[7] = vsubq_s32(even0, oddTotal);
}

// 4x4 transpose of a[0..3] in place.
inline void transpose4(int32x4_t& a0, int32x4_t& a1, int32x4_t& a2, int32x4_t& a3) {
    const auto p01 = vtrnq_s32(a0, a1), p23 = vtrnq_s32(a2, a3);
    a0 = vcombine_s32(vget_low_s32(p01.val[0]), vget_low_s32(p23.val[0]));
    a1 = vcombine_s32(vget_low_s32(p01.val[1]), vget_low_s32(p23.val[1]));
    a2 = vcombine_s32(vget_high_s32(p01.val[0]), vget_high_s32(p23.val[0]));
    a3 = vcombine_s32(vget_high_s32(p01.val[1]), vget_high_s32(p23.val[1]));
}

// Both passes of the full transform (fullFirstPass, then eightFrequencies of each row), then the
// >> 5 of both callers: out.row[r][h] holds row r, columns 4h..4h+3, already shifted.
inline void fullTransform4(const std::int16_t* coefficients, const std::int16_t* quantizer, Block32& out) {
    Block32 first;
    for (int half = 0; half < 2; ++half) {
        int32x4_t f[8], t[8];
        for (int row = 0; row < 8; ++row)
            f[row] = vmulq_s32(vmovl_s16(vld1_s16(coefficients + row * 8 + half * 4)),
                               vmovl_s16(vld1_s16(quantizer + row * 8 + half * 4)));
        eightFrequencies4(f, t);
        for (int row = 0; row < 8; ++row) first.row[row][half] = t[row];
    }
    // Second pass along each row: transpose so each vector holds one column of four rows.
    for (int rows = 0; rows < 8; rows += 4) {
        int32x4_t f[8], t[8];
        for (int half = 0; half < 2; ++half) {
            int32x4_t a0 = first.row[rows][half], a1 = first.row[rows + 1][half], a2 = first.row[rows + 2][half],
                      a3 = first.row[rows + 3][half];
            transpose4(a0, a1, a2, a3);
            f[half * 4] = a0; f[half * 4 + 1] = a1; f[half * 4 + 2] = a2; f[half * 4 + 3] = a3;
        }
        eightFrequencies4(f, t);
        for (int half = 0; half < 2; ++half) {
            int32x4_t a0 = vshrq_n_s32(t[half * 4], 5), a1 = vshrq_n_s32(t[half * 4 + 1], 5),
                      a2 = vshrq_n_s32(t[half * 4 + 2], 5), a3 = vshrq_n_s32(t[half * 4 + 3], 5);
            transpose4(a0, a1, a2, a3);
            out.row[rows][half] = a0; out.row[rows + 1][half] = a1;
            out.row[rows + 2][half] = a2; out.row[rows + 3][half] = a3;
        }
    }
}

// True when every value lies in [low, high]: the clamp table's range, outside which the scalar
// path throws.
inline bool withinClamp(const Block32& block, std::int32_t low, std::int32_t high) {
    int32x4_t minimum = block.row[0][0], maximum = block.row[0][0];
    for (int row = 0; row < 8; ++row)
        for (int half = 0; half < 2; ++half) {
            minimum = vminq_s32(minimum, block.row[row][half]);
            maximum = vmaxq_s32(maximum, block.row[row][half]);
        }
    const auto lo = vpmin_s32(vget_low_s32(minimum), vget_high_s32(minimum));
    const auto hi = vpmax_s32(vget_low_s32(maximum), vget_high_s32(maximum));
    return std::min(vget_lane_s32(lo, 0), vget_lane_s32(lo, 1)) >= low &&
           std::max(vget_lane_s32(hi, 0), vget_lane_s32(hi, 1)) <= high;
}

// The clamp table's entries, by saturation: index in range gives clamp(value, 0, 255).
inline uint8x8_t clampRow(int32x4_t low, int32x4_t high) {
    return vqmovun_s16(vcombine_s16(vmovn_s32(low), vmovn_s32(high)));
}
#endif
} // namespace

// PAL232498..2328B0. Every input and quantizer is read before the first
// in-place coefficient store, including the supported same-buffer case.
void DCTImage::IDCTRowReference(std::int16_t* coefficients, const std::int16_t* quantizer) const {
    if (coefficients == nullptr || quantizer == nullptr)
        throw std::invalid_argument("MV3 reference row requires8 coefficients and quantizers");
    std::array<std::int32_t, 8> frequency;
    for (std::size_t i = 0; i < 8; ++i) frequency[i] = product(coefficients[i], quantizer[i]);
    const auto transformed = referenceFrequencies(frequency);
    for (auto i : {7u, 0u, 1u, 2u, 3u, 4u, 5u, 6u})
        coefficients[i] = signedHalf(static_cast<std::uint32_t>(transformed[i]));
}

// PAL2328B0..232D5C. Source SRAV masks the current mutable shift to5bits;
// each pixel uses the same current centered clamp pointer.
void DCTImage::IDCTColReference(const std::int16_t* coefficients, std::uint8_t* output,
                               std::int32_t pitch) const {
    if (coefficients == nullptr || output == nullptr || pitch < 1)
        throw std::invalid_argument("MV3 reference column requires8 pitched output bytes");
    std::array<std::int32_t, 8> frequency;
    for (std::size_t i = 0; i < 8; ++i) frequency[i] = coefficients[i * 8];
    const auto transformed = referenceFrequencies(frequency);
    for (std::size_t i = 0; i < 8; ++i)
        output[i * static_cast<std::size_t>(pitch)] = clipped(shifted(transformed[i],
            static_cast<std::uint32_t>(movieDctBlockState.referenceShift) & 31u), true);
}

// PAL232D60..233950. Mode1 is the actual in-place reference implementation;
// all other modes use the integer8-frequency transform. Mode0's packed
// halfword products are the same64 signed products, with the original
// intermediate-range observations and persistent stores retained below.
void DCTImage::IDCT(std::int16_t* coefficients, const std::int16_t* quantizer,
                    std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
    const auto mode = movieDctBlockState.mode;
    if (mode == 1) {
        for (std::size_t row = 0; row < 8; ++row)
            IDCTRowReference(coefficients + row * 8, quantizer + row * 8);
        for (std::size_t column = 0; column < 8; ++column)
            IDCTColReference(coefficients + column, output + column, pitch);
        return;
    }
#if HP2_MV3_NEON
    if (mode != 0) {
        // Centered clamp: dctClampZero is clamp + 384, so the table covers [-384, 383] and maps v
        // to clamp(v + 128, 0, 255).
        Block32 block;
        fullTransform4(coefficients, quantizer, block);
        if (withinClamp(block, -384, 383)) {
            const auto bias = vdupq_n_s32(128);
            for (int row = 0; row < 8; ++row, output += pitch)
                vst1_u8(output, clampRow(vaddq_s32(block.row[row][0], bias), vaddq_s32(block.row[row][1], bias)));
            return;
        }
    }
#endif
    std::array<std::array<std::int32_t, 8>, 8> intermediate;
    ButterflyRange range;
    for (std::size_t column = 0; column < 8; ++column) {
        std::array<std::int32_t, 8> frequency;
        for (std::size_t row = 0; row < 8; ++row)
            frequency[row] = product(coefficients[row * 8 + column], quantizer[row * 8 + column]);
        const auto transformed = eightFrequencies(frequency);
        if (mode == 0) recordButterflyRange(frequency, transformed, range);
        for (std::size_t row = 0; row < 8; ++row) intermediate[row][column] = transformed[row];
    }
    if (mode == 0) {
        if (range.minimum < movieDctBlockState.observedMinimum) movieDctBlockState.observedMinimum = range.minimum;
        if (movieDctBlockState.observedMaximum < range.maximum) movieDctBlockState.observedMaximum = range.maximum;
    }
    for (const auto& row : intermediate) {
        const auto transformed = eightFrequencies(row);
        for (std::size_t column = 0; column < 8; ++column)
            output[column] = clipped(shifted(transformed[column], 5), true);
        output += pitch;
    }
}

// PAL233950..2339A4, one coded coefficient -> the actual centered constant8x8.
void DCTImage::IDCT1(const std::int16_t* coefficients, const std::int16_t* quantizer,
                     std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
    const auto dc = shifted(product(coefficients[0], quantizer[0]), 5);
    const std::uint8_t value = clipped(dc, true);
    for (std::size_t row = 0; row < 8; ++row) {
        for (std::size_t column = 0; column < 8; ++column)
            output[column] = value;
        output += pitch;
    }
}

// PAL2339A8..233C1C. Actual compact four coefficients, both integer passes;
// the current output plane is replaced through the centered clamp lookup.
void DCTImage::IDCT4(const std::int16_t* coefficients, const std::int16_t* quantizer,
                     std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
    const auto intermediate = firstPass(coefficients, quantizer);
    for (const auto& row : intermediate) {
        const auto pixels = twoFrequencies(row[0], row[1]);
        for (std::size_t column = 0; column < 8; ++column)
            output[column] = clipped(shifted(pixels[column], 5), true);
        output += pitch;
    }
}

// PAL233FA0..23408C. Add the signed DC residual to actual existing pixels;
// use the non-centered clamp pointer, not the neutral128 image initializer.
void DCTImage::IDCTAdd1(const std::int16_t* coefficients, const std::int16_t* quantizer,
                        std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
    const auto dc = shifted(product(coefficients[0], quantizer[0]), 5);
    for (std::size_t row = 0; row < 8; ++row) {
        for (std::size_t column = 0; column < 8; ++column)
            output[column] = clipped(sum(dc, output[column]), false);
        output += pitch;
    }
}

// PAL234090..2343D8. Same two-frequency transform, source residual rounding,
// and the existing previous/motion-compensated plane as the sole pixel input.
void DCTImage::IDCTAdd4(const std::int16_t* coefficients, const std::int16_t* quantizer,
                        std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
    const auto intermediate = firstPass(coefficients, quantizer);
    for (const auto& row : intermediate) {
        const auto residual = twoFrequencies(row[0], row[1]);
        for (std::size_t column = 0; column < 8; ++column) {
            const auto delta = shifted(residual[column], 5);
            output[column] = clipped(sum(delta, output[column]), false);
        }
        output += pitch;
    }
}

// PAL233C20..233F9C. Full64 coefficients, complete quantized two-pass inverse,
// then signed residuals added to the one existing decoded/motion plane.
void DCTImage::IDCTAdd(const std::int16_t* coefficients, const std::int16_t* quantizer,
                       std::uint8_t* output, std::int32_t pitch) const {
    requireBlock(coefficients, quantizer, output, pitch);
#if HP2_MV3_NEON
    {
        // Non-centered clamp: clampZero is clamp + 256, covering [-256, 511] as clamp(v, 0, 255).
        Block32 block;
        fullTransform4(coefficients, quantizer, block);
        for (int row = 0; row < 8; ++row) {
            const auto pixels = vmovl_u8(vld1_u8(output + static_cast<std::ptrdiff_t>(row) * pitch));
            block.row[row][0] = vaddq_s32(block.row[row][0], vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(pixels))));
            block.row[row][1] = vaddq_s32(block.row[row][1], vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(pixels))));
        }
        if (withinClamp(block, -256, 511)) {
            for (int row = 0; row < 8; ++row, output += pitch)
                vst1_u8(output, clampRow(block.row[row][0], block.row[row][1]));
            return;
        }
    }
#endif
    const auto intermediate = fullFirstPass(coefficients, quantizer);
    for (const auto& row : intermediate) {
        const auto residual = eightFrequencies(row);
        for (std::size_t column = 0; column < 8; ++column) {
            const auto delta = shifted(residual[column], 5);
            output[column] = clipped(sum(delta, output[column]), false);
        }
        output += pitch;
    }
}

} // namespace hp2::movie
