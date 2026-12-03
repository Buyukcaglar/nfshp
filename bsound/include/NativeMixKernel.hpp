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
// latencies overlap.
//
// Results: the general path's arithmetic, with the fraction cut to 16 bits (1/65536 of a
// source frame) and the position advanced in fixed point (a step rounded to 2^-32 of a
// frame). Neither is audible; rsx_debug A on the PS3 mixes each span both ways and logs the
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
        const auto bits = static_cast<std::uint16_t>(sample);
        return high[bits >> 8] + low[bits & 0xffu];
    }
};
inline constexpr MixSampleScale kMixSampleScale{};

// The fraction of a 32.32 position as a float, from its top 16 bits through two 256-entry
// tables (a multiple of 1/256 plus one of 1/65536: exact).
struct MixFraction {
    float high[256]{}, low[256]{};
    constexpr MixFraction() noexcept
    {
        for (int i = 0; i < 256; ++i) {
            high[i] = static_cast<float>(i) * (1.0f / 256.0f);
            low[i] = static_cast<float>(i) * (1.0f / 65536.0f);
        }
    }
    float operator()(std::uint64_t position) const noexcept
    {
        const auto bits = static_cast<std::uint32_t>(position) >> 16;
        return high[bits >> 8] + low[bits & 0xffu];
    }
};
inline constexpr MixFraction kMixFraction{};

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

// One frame's input: linear interpolation between the samples at the position's index and
// the next index, both inside the buffer (the caller's span condition).
template<bool Stereo>
inline MixInput MixInputAt(const std::int16_t* __restrict samples, std::uint64_t position) noexcept
{
    const auto index = static_cast<std::size_t>(position >> 32);
    const float fraction = kMixFraction(position);
    if constexpr (Stereo) {
        const std::int16_t* frame = samples + index * 2;
        const float a0 = kMixSampleScale(frame[0]), a1 = kMixSampleScale(frame[1]);
        const float b0 = kMixSampleScale(frame[2]), b1 = kMixSampleScale(frame[3]);
        return {a0 + (b0 - a0) * fraction, a1 + (b1 - a1) * fraction};
    } else {
        const float a = kMixSampleScale(samples[index]), b = kMixSampleScale(samples[index + 1]);
        const float value = a + (b - a) * fraction;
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
