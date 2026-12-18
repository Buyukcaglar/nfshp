// Software mixer kernel (bSoftwareAudio.cpp): one voice's 16 output frames from one source
// buffer, for a span in which no frame reaches the buffer's end or its loop end (the
// general path handles those frames, a held input and partial spans).
//
// Why a second path: the general one keeps the source position in a double and tracks its
// integer part by comparisons, frame by frame, because the PPU moves a value between its
// integer and floating-point registers only through memory (a load-hit-store stall each
// time). That leaves one long dependent chain per frame (position, index, fraction,
// interpolation, gain, output), and the PPU, an in-order core, waits out every latency on
// it: about 400 cycles a voice for each output frame in runs 70-72 (115-175 ms of mixing a
// second while racing). Here the position is 32.32 fixed point, so each frame's index and
// fraction are integer operations; samples and fraction become floats through tables
// (loads, which do not stall); and the four frames of each step are independent, so their
// latencies overlap. Each frame interpolates as the SPU2 does (MixInputAt).
//
// Results: the general path's arithmetic, with the position advanced in fixed point (a
// step rounded to 2^-32 of a frame), which can move a frame's phase by one of 256 steps. Neither is audible; rsx_debug A on the PS3 mixes each span both ways and logs the
// largest difference (audio.mix check_worst).
#pragma once

#include <cstddef>
#include <cstdint>

namespace hp2::audio {

// 16-bit PCM to float through two 256-entry tables: the high byte's value (a multiple of
// 1/128) plus the low byte's (a multiple of 1/32768) is x/32768, and both terms and their
// sum are exact floats, so this is bit for bit x*(1.0f/32768.0f). The PPU moves an integer
// into a floating-point register only through memory, a load-hit-store stall for every
// sample; table loads do not stall.
struct MixSampleScale {
    float high[256]{}, low[256]{};
    constexpr MixSampleScale() noexcept
    {
        for (int i = 0; i < 256; ++i) {
            high[i] = static_cast<float>(i < 128 ? i : i - 256) * (256.0f / 32768.0f);
            low[i] = static_cast<float>(i) * (1.0f / 32768.0f);
        }
    }
    float operator()(std::int16_t sample) const noexcept
    {
#if defined(__PPU__)
        const auto bits = static_cast<std::uint16_t>(sample);
        return high[bits >> 8] + low[bits & 0xffu];
#else
        // Elsewhere the conversion is one instruction, cheaper than two loads; same value.
        return static_cast<float>(sample) * (1.0f / 32768.0f);
#endif
    }
};
inline constexpr MixSampleScale kMixSampleScale{};

// Output frames per span: the general path's gain step (the envelope's gain is taken at
// each span's ends and ramps linearly between them).
inline constexpr std::size_t kMixSpanFrames = 16;

// The envelope's gain at the span's start and end, and the voice's NativeVoiceMix gains
// (input channel 0 or 1 to the left and right outputs).
struct MixSpanGains {
    float from, to, leftFrom0, rightFrom0, leftFrom1, rightFrom1;
};

struct MixInput {
    float channel0, channel1; // a mono source gives the same sample to both
};

// The PS2 SPU2's (and the PS1 SPU's) 4-tap Gaussian interpolation table, as the hardware
// holds it: 512 signed 16-bit entries, weights in units of 1/32768. Taken from DuckStation
// (src/core/spu.cpp, GenerateInterpolationCoefficients), whose values match psx-spx and
// hardware captures; the four weights of every phase sum to 0x7F7F-0x7F81, a check the
// table passes. The console resamples every voice through it at 48 kHz; the linear
// interpolation it replaces left images of 32 kHz sources above 16 kHz (harsh treble).
inline constexpr std::int16_t kSpuGaussTable[512] = {
    -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001,
    -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001, -0x001,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0001,
    0x0001, 0x0001, 0x0001, 0x0002, 0x0002, 0x0002, 0x0003, 0x0003,
    0x0003, 0x0004, 0x0004, 0x0005, 0x0005, 0x0006, 0x0007, 0x0007,
    0x0008, 0x0009, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E,
    0x000F, 0x0010, 0x0011, 0x0012, 0x0013, 0x0015, 0x0016, 0x0018,
    0x0019, 0x001B, 0x001C, 0x001E, 0x0020, 0x0021, 0x0023, 0x0025,
    0x0027, 0x0029, 0x002C, 0x002E, 0x0030, 0x0033, 0x0035, 0x0038,
    0x003A, 0x003D, 0x0040, 0x0043, 0x0046, 0x0049, 0x004D, 0x0050,
    0x0054, 0x0057, 0x005B, 0x005F, 0x0063, 0x0067, 0x006B, 0x006F,
    0x0074, 0x0078, 0x007D, 0x0082, 0x0087, 0x008C, 0x0091, 0x0096,
    0x009C, 0x00A1, 0x00A7, 0x00AD, 0x00B3, 0x00BA, 0x00C0, 0x00C7,
    0x00CD, 0x00D4, 0x00DB, 0x00E3, 0x00EA, 0x00F2, 0x00FA, 0x0101,
    0x010A, 0x0112, 0x011B, 0x0123, 0x012C, 0x0135, 0x013F, 0x0148,
    0x0152, 0x015C, 0x0166, 0x0171, 0x017B, 0x0186, 0x0191, 0x019C,
    0x01A8, 0x01B4, 0x01C0, 0x01CC, 0x01D9, 0x01E5, 0x01F2, 0x0200,
    0x020D, 0x021B, 0x0229, 0x0237, 0x0246, 0x0255, 0x0264, 0x0273,
    0x0283, 0x0293, 0x02A3, 0x02B4, 0x02C4, 0x02D6, 0x02E7, 0x02F9,
    0x030B, 0x031D, 0x0330, 0x0343, 0x0356, 0x036A, 0x037E, 0x0392,
    0x03A7, 0x03BC, 0x03D1, 0x03E7, 0x03FC, 0x0413, 0x042A, 0x0441,
    0x0458, 0x0470, 0x0488, 0x04A0, 0x04B9, 0x04D2, 0x04EC, 0x0506,
    0x0520, 0x053B, 0x0556, 0x0572, 0x058E, 0x05AA, 0x05C7, 0x05E4,
    0x0601, 0x061F, 0x063E, 0x065C, 0x067C, 0x069B, 0x06BB, 0x06DC,
    0x06FD, 0x071E, 0x0740, 0x0762, 0x0784, 0x07A7, 0x07CB, 0x07EF,
    0x0813, 0x0838, 0x085D, 0x0883, 0x08A9, 0x08D0, 0x08F7, 0x091E,
    0x0946, 0x096F, 0x0998, 0x09C1, 0x09EB, 0x0A16, 0x0A40, 0x0A6C,
    0x0A98, 0x0AC4, 0x0AF1, 0x0B1E, 0x0B4C, 0x0B7A, 0x0BA9, 0x0BD8,
    0x0C07, 0x0C38, 0x0C68, 0x0C99, 0x0CCB, 0x0CFD, 0x0D30, 0x0D63,
    0x0D97, 0x0DCB, 0x0E00, 0x0E35, 0x0E6B, 0x0EA1, 0x0ED7, 0x0F0F,
    0x0F46, 0x0F7F, 0x0FB7, 0x0FF1, 0x102A, 0x1065, 0x109F, 0x10DB,
    0x1116, 0x1153, 0x118F, 0x11CD, 0x120B, 0x1249, 0x1288, 0x12C7,
    0x1307, 0x1347, 0x1388, 0x13C9, 0x140B, 0x144D, 0x1490, 0x14D4,
    0x1517, 0x155C, 0x15A0, 0x15E6, 0x162C, 0x1672, 0x16B9, 0x1700,
    0x1747, 0x1790, 0x17D8, 0x1821, 0x186B, 0x18B5, 0x1900, 0x194B,
    0x1996, 0x19E2, 0x1A2E, 0x1A7B, 0x1AC8, 0x1B16, 0x1B64, 0x1BB3,
    0x1C02, 0x1C51, 0x1CA1, 0x1CF1, 0x1D42, 0x1D93, 0x1DE5, 0x1E37,
    0x1E89, 0x1EDC, 0x1F2F, 0x1F82, 0x1FD6, 0x202A, 0x207F, 0x20D4,
    0x2129, 0x217F, 0x21D5, 0x222C, 0x2282, 0x22DA, 0x2331, 0x2389,
    0x23E1, 0x2439, 0x2492, 0x24EB, 0x2545, 0x259E, 0x25F8, 0x2653,
    0x26AD, 0x2708, 0x2763, 0x27BE, 0x281A, 0x2876, 0x28D2, 0x292E,
    0x298B, 0x29E7, 0x2A44, 0x2AA1, 0x2AFF, 0x2B5C, 0x2BBA, 0x2C18,
    0x2C76, 0x2CD4, 0x2D33, 0x2D91, 0x2DF0, 0x2E4F, 0x2EAE, 0x2F0D,
    0x2F6C, 0x2FCC, 0x302B, 0x308B, 0x30EA, 0x314A, 0x31AA, 0x3209,
    0x3269, 0x32C9, 0x3329, 0x3389, 0x33E9, 0x3449, 0x34A9, 0x3509,
    0x3569, 0x35C9, 0x3629, 0x3689, 0x36E8, 0x3748, 0x37A8, 0x3807,
    0x3867, 0x38C6, 0x3926, 0x3985, 0x39E4, 0x3A43, 0x3AA2, 0x3B00,
    0x3B5F, 0x3BBD, 0x3C1B, 0x3C79, 0x3CD7, 0x3D35, 0x3D92, 0x3DEF,
    0x3E4C, 0x3EA9, 0x3F05, 0x3F62, 0x3FBD, 0x4019, 0x4074, 0x40D0,
    0x412A, 0x4185, 0x41DF, 0x4239, 0x4292, 0x42EB, 0x4344, 0x439C,
    0x43F4, 0x444C, 0x44A3, 0x44FA, 0x4550, 0x45A6, 0x45FC, 0x4651,
    0x46A6, 0x46FA, 0x474E, 0x47A1, 0x47F4, 0x4846, 0x4898, 0x48E9,
    0x493A, 0x498A, 0x49D9, 0x4A29, 0x4A77, 0x4AC5, 0x4B13, 0x4B5F,
    0x4BAC, 0x4BF7, 0x4C42, 0x4C8D, 0x4CD7, 0x4D20, 0x4D68, 0x4DB0,
    0x4DF7, 0x4E3E, 0x4E84, 0x4EC9, 0x4F0E, 0x4F52, 0x4F95, 0x4FD7,
    0x5019, 0x505A, 0x509A, 0x50DA, 0x5118, 0x5156, 0x5194, 0x51D0,
    0x520C, 0x5247, 0x5281, 0x52BA, 0x52F3, 0x532A, 0x5361, 0x5397,
    0x53CC, 0x5401, 0x5434, 0x5467, 0x5499, 0x54CA, 0x54FA, 0x5529,
    0x5558, 0x5585, 0x55B2, 0x55DE, 0x5609, 0x5632, 0x565B, 0x5684,
    0x56AB, 0x56D1, 0x56F6, 0x571B, 0x573E, 0x5761, 0x5782, 0x57A3,
    0x57C3, 0x57E2, 0x57FF, 0x581C, 0x5838, 0x5853, 0x586D, 0x5886,
    0x589E, 0x58B5, 0x58CB, 0x58E0, 0x58F4, 0x5907, 0x5919, 0x592A,
    0x593A, 0x5949, 0x5958, 0x5965, 0x5971, 0x597C, 0x5986, 0x598F,
    0x5997, 0x599E, 0x59A4, 0x59A9, 0x59AD, 0x59B0, 0x59B2, 0x59B3,
};

// One phase's four weights as floats (x/32768), oldest source frame first: the hardware's
// gauss[0xFF-p], gauss[0x1FF-p], gauss[0x100+p], gauss[p] for phase p (the top 8 bits of
// the position's fraction).
struct MixGaussian {
    float weight[256][4]{};
    constexpr MixGaussian() noexcept
    {
        for (int p = 0; p < 256; ++p) {
            weight[p][0] = static_cast<float>(kSpuGaussTable[0x0FF - p]) * (1.0f / 32768.0f);
            weight[p][1] = static_cast<float>(kSpuGaussTable[0x1FF - p]) * (1.0f / 32768.0f);
            weight[p][2] = static_cast<float>(kSpuGaussTable[0x100 + p]) * (1.0f / 32768.0f);
            weight[p][3] = static_cast<float>(kSpuGaussTable[p]) * (1.0f / 32768.0f);
        }
    }
};
inline constexpr MixGaussian kMixGaussian{};

// The interpolated value from four consecutive source frames (oldest first) and a phase's
// weights; the general path (bSoftwareAudio.cpp) uses the same expression.
inline float MixGauss(float a, float b, float c, float d, const float* w) noexcept
{
    return a * w[0] + b * w[1] + c * w[2] + d * w[3];
}

// One frame's input, as the SPU2 computes it: the source frames at index-3 .. index, all
// inside the buffer (the caller's span condition), weighted for the fraction's phase.
template<bool Stereo>
inline MixInput MixInputAt(const std::int16_t* __restrict samples, std::uint64_t position) noexcept
{
    const auto index = static_cast<std::size_t>(position >> 32);
    const float* w = kMixGaussian.weight[static_cast<std::uint32_t>(position) >> 24];
    if constexpr (Stereo) {
        const std::int16_t* frame = samples + (index - 3) * 2;
        return {MixGauss(kMixSampleScale(frame[0]), kMixSampleScale(frame[2]), kMixSampleScale(frame[4]),
                    kMixSampleScale(frame[6]), w),
            MixGauss(kMixSampleScale(frame[1]), kMixSampleScale(frame[3]), kMixSampleScale(frame[5]),
                kMixSampleScale(frame[7]), w)};
    } else {
        const std::int16_t* frame = samples + (index - 3);
        const float value = MixGauss(kMixSampleScale(frame[0]), kMixSampleScale(frame[1]),
            kMixSampleScale(frame[2]), kMixSampleScale(frame[3]), w);
        return {value, value};
    }
}

// Adds one span to interleaved stereo output: frame k (0-15) reads the source at
// position + k*step (32.32 source frames; Stereo: two samples a frame) and gets the gain
// from+((to-from)*(k+1))*(1/16); TwoChannels: the voice also mixes input channel 1.
// last: the final frame's input. Returns the position after the span.
template<bool Stereo, bool TwoChannels>
inline std::uint64_t MixSpan(const std::int16_t* __restrict samples, std::uint64_t position, std::uint64_t step,
    const MixSpanGains& gains, float* __restrict output, MixInput& last) noexcept
{
    const float delta = gains.to - gains.from;
    const std::uint64_t step2 = step * 2, step3 = step * 3, step4 = step * 4;
    float counted = 0.0f; // frames before this group, as the general path counts them
    for (std::size_t frame = 0; frame < kMixSpanFrames; frame += 4) {
        const MixInput in0 = MixInputAt<Stereo>(samples, position);
        const MixInput in1 = MixInputAt<Stereo>(samples, position + step);
        const MixInput in2 = MixInputAt<Stereo>(samples, position + step2);
        const MixInput in3 = MixInputAt<Stereo>(samples, position + step3);
        position += step4;
        const float gain0 = gains.from + (delta * (counted + 1.0f)) * (1.0f / 16.0f);
        const float gain1 = gains.from + (delta * (counted + 2.0f)) * (1.0f / 16.0f);
        const float gain2 = gains.from + (delta * (counted + 3.0f)) * (1.0f / 16.0f);
        const float gain3 = gains.from + (delta * (counted + 4.0f)) * (1.0f / 16.0f);
        counted += 4.0f;
        float* out = output + frame * 2;
        const float o0 = out[0], o1 = out[1], o2 = out[2], o3 = out[3];
        const float o4 = out[4], o5 = out[5], o6 = out[6], o7 = out[7];
        const auto left = [&](const MixInput& in) {
            float value = in.channel0 * gains.leftFrom0;
            if constexpr (TwoChannels) value += in.channel1 * gains.leftFrom1;
            return value;
        };
        const auto right = [&](const MixInput& in) {
            float value = in.channel0 * gains.rightFrom0;
            if constexpr (TwoChannels) value += in.channel1 * gains.rightFrom1;
            return value;
        };
        out[0] = o0 + left(in0) * gain0;
        out[1] = o1 + right(in0) * gain0;
        out[2] = o2 + left(in1) * gain1;
        out[3] = o3 + right(in1) * gain1;
        out[4] = o4 + left(in2) * gain2;
        out[5] = o5 + right(in2) * gain2;
        out[6] = o6 + left(in3) * gain3;
        out[7] = o7 + right(in3) * gain3;
    }
    // The last frame's input again, here and field by field: kept from the loop, GCC packs
    // the two floats into an integer register, which costs a trip through memory each step.
    const MixInput final = MixInputAt<Stereo>(samples, position - step);
    last.channel0 = final.channel0;
    last.channel1 = final.channel1;
    return position;
}

} // namespace hp2::audio
