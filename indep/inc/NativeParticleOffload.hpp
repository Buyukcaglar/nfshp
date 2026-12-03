// Particle projection by the host (run 86): the PS3 host projects RenderWorldParticles' groups on
// its SPUs (src/host/ps3/ps3_spu_particles.cpp). The engine hands it the view's and each group's
// constants, worked out exactly as for its own projection; the host projects every particle as
// projectGroup does, with the same results bit for bit, and passes each group's quads back in
// group order. A host that cannot (an error, a non-finite value) returns false before passing
// any group back, and the engine projects the view itself.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

struct WorldParticle;

namespace hp2 {

struct EcstasyParticleQuad;
struct EcstasyParticleSpan;

struct NativeParticleJobView {
    float worldToClip[16];
    float worldToView[16];
    float pixelScale;
    float projection0, projection5, projection11, projection15;
    float depth0, depth1;
    bool keepOffCenter;
};

struct NativeParticleJobGroup {
    const WorldParticle* first;
    float inverseLifetime;
    float maximum;
    float interestDistance;
    float du, dv;
    std::uint32_t widthPower, heightPower;
    const float* sizeCurve;   // 16 floats
    const float* colorCurve;  // 16 floats
};

struct NativeParticleJobResult {
    const EcstasyParticleSpan* spans;  // the group's quads in order; valid during the callback only
    std::uint32_t spanCount;
    std::uint32_t count;               // quads in all spans
    float depth;
    std::uint32_t particles, centerClipped, sizeClipped, distanceClipped;
};

using NativeParticleGroupSink = void (*)(void* context, std::size_t index, const NativeParticleJobResult& result);
using NativeParticleProjector = bool (*)(const NativeParticleJobView& view, const NativeParticleJobGroup* groups,
    std::size_t count, NativeParticleGroupSink sink, void* context);

inline std::atomic<NativeParticleProjector> nativeParticleProjector{nullptr};
// Views with fewer live particles stay on the engine's own projection (the hand-off costs more).
inline std::atomic<std::uint32_t> nativeParticleProjectorMinimum{64};

// The particle step by the host (run 107): worldParticlesAdvance gathers its live particles
// (the fields advanceParticleGrouped reads and writes) and their groups' constants; the host
// advances every record in place exactly as advanceParticleGrouped does, bit for bit, or
// returns false having changed nothing the engine keeps (the engine then steps them itself).
// The layouts are the PS3 SPU program's (src/host/ps3/spu/particle_job.h).
struct alignas(16) NativeParticleStepRecord {
    float position[3];
    std::int16_t remainingTicks;
    std::uint16_t speed;
    std::int8_t direction[3];
    std::uint8_t atlasFrame;
    std::uint8_t carMotionScale;
    std::uint8_t pad;
    std::uint16_t group;      // never decreasing along the records
    std::uint32_t pad2[2];
};
struct alignas(16) NativeParticleStepGroup {
    std::uint32_t animated;
    std::int32_t period;      // not 0 when animated
    std::uint32_t cellMask;
    std::uint32_t follows;
    float drag, gravity;
    float follow[3];
    std::uint32_t pad[3];
};
// While the host's workers run, the calling thread may take ranges of records for the engine
// itself (run 109): help, when not null, steps the particles of records [first, first + count)
// in place (not their records) and marks those records (pad = 1); the host touches no record
// of a range it gave to help.
using NativeParticleStepHelp = void (*)(void* context, std::size_t first, std::size_t count);
using NativeParticleStepper = bool (*)(NativeParticleStepRecord* records, std::size_t count,
    const NativeParticleStepGroup* groups, std::size_t groupCount, float elapsed, std::int32_t ticks,
    NativeParticleStepHelp help, void* context);

inline std::atomic<NativeParticleStepper> nativeParticleStepper{nullptr};
// Systems with fewer live particles are stepped by the engine (the hand-off costs more).
inline std::atomic<std::uint32_t> nativeParticleStepperMinimum{256};

} // namespace hp2
