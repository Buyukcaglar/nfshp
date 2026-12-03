// Particle projection on the SPUs (runs 86-87); the protocol is in spu/particle_job.h and the SPU
// program in spu/particle_spu.c. Ps3SpuParticlesStart starts one SPU thread group for the whole
// session and installs the engine's projector (indep/inc/NativeParticleOffload.hpp).
#include "src/host/ps3/ps3_spu_particles.hpp"

#include "indep/inc/AcidFX.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/FlailerChunks.hpp"
#include "indep/inc/NativeParticleOffload.hpp"
#include "indep/inc/Texture.hpp"
#include "src/render/common/draw_digest.h"
#include "src/host/ps3/spu/particle_job.h"
#include "particle_spu_program.h"

// PSL1GHT's sys/spu.h declares register variables, which C++17 rejects.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wregister"
#include <sys/spu.h>
#pragma GCC diagnostic pop
#include <sys/systime.h>

#include <malloc.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

static_assert(sizeof(hp2::EcstasyParticleQuad) == sizeof(Hp2SpuParticleQuad), "EcstasyParticleQuad layout");
static_assert(offsetof(hp2::EcstasyParticleQuad, depth) == offsetof(Hp2SpuParticleQuad, depth), "quad depth");
static_assert(offsetof(hp2::EcstasyParticleQuad, color) == offsetof(Hp2SpuParticleQuad, color), "quad color");
static_assert(sizeof(Hp2SpuParticleControl) == 128, "one lock line");
static_assert(sizeof(Hp2SpuParticleRecord) == 20, "four records are 16-byte aligned");
static_assert(sizeof(Hp2SpuParticleGroup) % 16 == 0 && sizeof(Hp2SpuParticleChunk) == 16 &&
    sizeof(Hp2SpuParticleChunkResult) == 16, "DMA sizes");

namespace {

// The particle pool holds 2,400 particles and 600 groups (AcidFXRuntime::Storage); a view with
// more than these gives the projection back to the PPU.
constexpr std::size_t kSlots = 4608;   // particles, each group padded to a multiple of 4
constexpr std::size_t kGroups = 1024;
constexpr std::size_t kChunks = 1024;

struct GroupSpan {
    std::uint32_t firstChunk, chunkCount, particles;
};

Hp2SpuParticleControl g_control;
Hp2SpuParticleView g_view;
Hp2SpuParticleGroup* g_groups = nullptr;
Hp2SpuParticleChunk* g_chunks = nullptr;
Hp2SpuParticleChunkResult* g_results = nullptr;
Hp2SpuParticleRecord* g_records = nullptr;
Hp2SpuParticleQuad* g_quads = nullptr;
float* g_depths = nullptr;
GroupSpan* g_spans = nullptr;
hp2::EcstasyParticleSpan* g_pieces = nullptr; // one group's pieces (at most kChunks)
std::uint32_t g_threads = 0;
sys_spu_group_t g_group = 0;
sysSpuImage g_image{};
void* g_program = nullptr;
std::mutex g_lock;
bool g_broken = false;
Ps3SpuLog g_log = nullptr;

std::uint64_t Ea(const void* pointer) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)); }

void Log(const char* event, const char* detail)
{
    if (g_log) g_log(event, detail);
}

bool Project(const hp2::NativeParticleJobView& view, const hp2::NativeParticleJobGroup* groups, std::size_t count,
    hp2::NativeParticleGroupSink sink, void* context)
{
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_broken || count > kGroups) return false;
    if (!count) return true;
    // The groups' particles in list order, one record each, and the chunks over them.
    std::size_t slots = 0, chunks = 0;
    for (std::size_t index = 0; index < count; ++index) {
        const auto& source = groups[index];
        auto& group = g_groups[index];
        group.inverseLifetime = source.inverseLifetime;
        group.maximum = source.maximum;
        group.interestDistance = source.interestDistance;
        group.du = source.du;
        group.dv = source.dv;
        group.widthPower = source.widthPower;
        group.heightPower = source.heightPower;
        std::memcpy(group.sizeCurve, source.sizeCurve, sizeof(group.sizeCurve));
        std::memcpy(group.colorCurve, source.colorCurve, sizeof(group.colorCurve));
        slots = (slots + HP2_SPU_PARTICLE_GROUP_ALIGN - 1) & ~static_cast<std::size_t>(HP2_SPU_PARTICLE_GROUP_ALIGN - 1);
        const std::size_t start = slots;
        for (const WorldParticle* particle = source.first; particle; particle = particle->next) {
            // A retired particle in the list: the PPU's projection reports it.
            if (!particle->occupied || slots + HP2_SPU_PARTICLE_GROUP_ALIGN > kSlots) return false;
            auto& record = g_records[slots++];
            record.position[0] = particle->position[0];
            record.position[1] = particle->position[1];
            record.position[2] = particle->position[2];
            record.remainingTicks = particle->remainingTicks;
            record.rotation = particle->rotation;
            record.atlasFrame = particle->atlasFrame;
        }
        auto& span = g_spans[index];
        span.firstChunk = static_cast<std::uint32_t>(chunks);
        span.particles = static_cast<std::uint32_t>(slots - start);
        for (std::size_t at = start; at < slots; at += HP2_SPU_PARTICLE_CHUNK) {
            if (chunks == kChunks) return false;
            auto& chunk = g_chunks[chunks++];
            chunk.start = static_cast<std::uint32_t>(at);
            chunk.count = static_cast<std::uint32_t>(slots - at < HP2_SPU_PARTICLE_CHUNK ? slots - at : HP2_SPU_PARTICLE_CHUNK);
            chunk.group = static_cast<std::uint32_t>(index);
        }
        span.chunkCount = static_cast<std::uint32_t>(chunks) - span.firstChunk;
    }
    if (chunks) {
        std::memcpy(g_view.worldToClip, view.worldToClip, sizeof(g_view.worldToClip));
        std::memcpy(g_view.worldToView, view.worldToView, sizeof(g_view.worldToView));
        g_view.pixelScale = view.pixelScale;
        g_view.projection0 = view.projection0;
        g_view.projection5 = view.projection5;
        g_view.projection11 = view.projection11;
        g_view.projection15 = view.projection15;
        g_view.depth0 = view.depth0;
        g_view.depth1 = view.depth1;
        g_view.keepOffCenter = view.keepOffCenter ? 1u : 0u;

        // Hand the job over: every field first, then the generation the SPUs wait for.
        volatile Hp2SpuParticleControl& control = g_control;
        control.job = 0;
        control.nextChunk = 0;
        control.done = 0;
        control.chunkCount = static_cast<std::uint32_t>(chunks);
        __sync_synchronize();
        control.generation = control.generation + 1;
        __sync_synchronize();

        // Wait at low SMT priority (the other hardware thread keeps the core).
        std::uint64_t started = 0;
        for (std::uint32_t spins = 0; control.done < g_threads; ++spins) {
            __asm__ volatile("or 1,1,1");
            if ((spins & 4095u) == 4095u) {
                const std::uint64_t now = sysGetSystemTime();
                if (!started) started = now;
                else if (now - started > 500000) {
                    __asm__ volatile("or 2,2,2");
                    g_broken = true; // the SPUs may still write: their buffers stay as they are
                    hp2::nativeParticleProjector.store(nullptr, std::memory_order_relaxed);
                    hp2::nativeParticleStepper.store(nullptr, std::memory_order_relaxed);
                    Log("spu.particles.timeout", nullptr);
                    return false;
                }
            }
        }
        __asm__ volatile("or 2,2,2");
        __sync_synchronize();

        for (std::size_t index = 0; index < chunks; ++index) {
            const auto& result = g_results[index];
            if (result.error || result.drawn > g_chunks[index].count) {
                static std::atomic<int> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    char detail[96];
                    std::snprintf(detail, sizeof(detail), "error=%u chunk=%u", static_cast<unsigned>(result.error),
                        static_cast<unsigned>(index));
                    Log("spu.particles.giveback", detail);
                }
                return false;
            }
        }
    }
    for (std::size_t index = 0; index < count; ++index) {
        const auto& span = g_spans[index];
        hp2::NativeParticleJobResult group{};
        group.spans = g_pieces;
        group.particles = span.particles;
        // projectGroup's depth: the drawn quads' terms summed in list order, over their number.
        float depthSum = 0.0f;
        for (std::uint32_t piece = 0; piece < span.chunkCount; ++piece) {
            const auto& chunk = g_chunks[span.firstChunk + piece];
            const auto& result = g_results[span.firstChunk + piece];
            g_pieces[piece].quads = reinterpret_cast<const hp2::EcstasyParticleQuad*>(g_quads + chunk.start);
            g_pieces[piece].count = result.drawn;
            const float* terms = g_depths + chunk.start;
            for (std::uint32_t quad = 0; quad < result.drawn; ++quad) depthSum = depthSum + terms[quad];
            group.count += result.drawn;
            group.centerClipped += result.centerClipped;
            group.sizeClipped += result.sizeClipped;
            group.distanceClipped += result.distanceClipped;
        }
        group.spanCount = span.chunkCount;
        group.depth = group.count ? depthSum / static_cast<float>(group.count) : 0.0f;
        sink(context, index, group);
    }
    return true;
}

template <class T> bool Allocate(T*& pointer, std::size_t count)
{
    pointer = static_cast<T*>(memalign(128, (count * sizeof(T) + 127) & ~static_cast<std::size_t>(127)));
    if (pointer) std::memset(static_cast<void*>(pointer), 0, count * sizeof(T));
    return pointer != nullptr;
}

// ---- Draw-command digests (run 88; src/render/common/draw_digest.h, spu/digest_spu.c) ----

Hp2DrawDigestJob g_digestJob;
Hp2DrawDigest* g_digestRecords = nullptr;
Hp2DrawDigestChunk* g_digestChunks = nullptr;
float (*g_digestMatrices)[16] = nullptr;
std::uint8_t* g_digestExtras = nullptr;
constexpr std::size_t kDigestExtraBytes = 768 * 1024; // the blocks of the commands that are not solid strips
std::size_t g_digestCapacity = 0; // commands
bool g_digestLayout = false;

static_assert(sizeof(Hp2DrawDigest) == 144 && sizeof(Hp2DrawDigestChunk) == 16, "digest DMA sizes");
static_assert(sizeof(void*) == sizeof(std::size_t), "one size for the game's pointers and counts");
// The SPU program's buffers (MAX_COMMAND, MAX_STRIP, MAX_TEXTURE in spu/digest_spu.c).
static_assert(sizeof(hp2::EcstasyDrawCommand) <= 768, "draw command larger than the SPU's buffer");
static_assert(sizeof(EditorMarkerSolidGeometry::Strip) <= 512, "strip larger than the SPU's buffer");
static_assert(sizeof(hp2::TextureInfo) <= 256, "texture larger than the SPU's buffer");
static_assert(sizeof(std::array<float, 3>) == 12 && sizeof(std::array<float, 2>) == 8, "strip vector elements");

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
// The layout the SPUs read the game's objects with; false when an object is not laid out as
// the SPU program assumes (a vector as begin and end pointers, a shared_ptr's pointer first).
bool FillDigestLayout(Hp2DrawDigestLayout& layout)
{
    using Command = hp2::EcstasyDrawCommand;
    using Strip = EditorMarkerSolidGeometry::Strip;
    using Texture = hp2::TextureInfo;
    {
        std::vector<std::uint16_t> probe(3);
        const std::uint16_t* ends[2];
        std::memcpy(ends, &probe, sizeof(ends));
        if (sizeof(probe) < sizeof(ends) || ends[0] != probe.data() || ends[1] != probe.data() + 3) return false;
        const auto shared = std::make_shared<const int>(1);
        const int* held = nullptr;
        std::memcpy(&held, &shared, sizeof(held));
        if (held != shared.get()) return false;
    }
    const auto at = [](std::size_t offset) { return static_cast<std::uint16_t>(offset); };
    layout.commandSize = sizeof(Command);
    layout.stripSize = sizeof(Strip);
    layout.textureSize = offsetof(Texture, drawFlag4Enabled) + 1;
    layout.solidKinds[0] = static_cast<std::uint32_t>(hp2::EcstasyDrawKind::SolidStrip);
    layout.solidKinds[1] = static_cast<std::uint32_t>(hp2::EcstasyDrawKind::SolidReflectionStrip);
    layout.solidKinds[2] = static_cast<std::uint32_t>(hp2::EcstasyDrawKind::SolidSpecularStrip);
    layout.kind = at(offsetof(Command, kind));
    layout.kindSize = sizeof(hp2::EcstasyDrawKind);
    layout.nativeRenderEggState = at(offsetof(Command, nativeRenderEggState));
    layout.strip = at(offsetof(Command, strip));
    layout.texture = at(offsetof(Command, texture));
    layout.orderingTexture = at(offsetof(Command, orderingTexture));
    layout.lightMaterial = at(offsetof(Command, lightMaterial));
    layout.lightContext = at(offsetof(Command, lightContext));
    layout.target = at(offsetof(Command, target));
    layout.sampledTarget = at(offsetof(Command, sampledTarget));
    layout.sampledPreviousFrame = at(offsetof(Command, sampledPreviousFrame));
    layout.showcaseEnvironmentBlend = at(offsetof(Command, showcaseEnvironmentBlend));
    layout.overlay = at(offsetof(Command, overlay));
    layout.localToClip = at(offsetof(Command, localToClip));
    layout.clipToScreen = at(offsetof(Command, clipToScreen));
    layout.rasterState = at(offsetof(Command, rasterState));
    layout.alphaScale = at(offsetof(Command, alphaScale));
    layout.textureQScale = at(offsetof(Command, textureQScale));
    layout.drawFlags = at(offsetof(Command, drawFlags));
    layout.depthSorted = at(offsetof(Command, depthSorted));
    layout.zWriteEnabled = at(offsetof(Command, zWriteEnabled));
    layout.positions = at(offsetof(Strip, positions));
    layout.normals = at(offsetof(Strip, normals));
    layout.textureCoordinates = at(offsetof(Strip, textureCoordinates));
    layout.colors = at(offsetof(Strip, colors));
    layout.triangleOrder = at(offsetof(Strip, nativeTriangleOrder));
    layout.topologyCount = at(offsetof(Strip, nativeTopologyCount));
    layout.topologyMask = at(offsetof(Strip, nativeTopologyMask));
    layout.drawDisableMask = at(offsetof(Strip, drawDisableMask));
    layout.revision = at(offsetof(Strip, nativeVertexRevision));
    layout.residencyRevision = at(offsetof(Strip, residency) + offsetof(Strip::BackendResidency, revision));
    layout.residencyGeneration = at(offsetof(Strip, residency) + offsetof(Strip::BackendResidency, generation));
    layout.residencyIndexOffset = at(offsetof(Strip, residency) + offsetof(Strip::BackendResidency, indexOffset));
    layout.residencyIndexCount = at(offsetof(Strip, residency) + offsetof(Strip::BackendResidency, indexCount));
    layout.autoK = at(offsetof(Strip, autoK));
    layout.descriptor = at(offsetof(Texture, descriptor));
    layout.requiresDepthSort = at(offsetof(Texture, requiresDepthSort));
    layout.drawFlag4Enabled = at(offsetof(Texture, drawFlag4Enabled));
    layout.authoredRecord = at(offsetof(EditorMarkerTexture, authoredRecord));
    layout.pointerSize = sizeof(void*);
    layout.polygon = at(offsetof(Command, polygon));
    layout.particleGroup = at(offsetof(Command, particleGroup));
    layout.worldStrip = at(offsetof(Command, worldStrip));
    layout.polygonSize = sizeof(hp2::frontend::FlailerPoly);
    layout.stripVertexSize = sizeof(hp2::frontend::FlailerPolyVertex);
    using Kind = hp2::EcstasyDrawKind;
    const Kind polygonKinds[6] = {Kind::FlailerPolygon, Kind::WorldPolygon, Kind::RenderTargetPolygon,
        Kind::MirrorOverlayPolygon, Kind::ScreenFilterPolygon, Kind::ScreenPolygon};
    for (int index = 0; index < 6; ++index) layout.polygonKinds[index] = static_cast<std::uint32_t>(polygonKinds[index]);
    layout.particleKind = static_cast<std::uint32_t>(Kind::ParticleGroup);
    layout.stripKinds[0] = static_cast<std::uint32_t>(Kind::WorldStrip);
    layout.stripKinds[1] = static_cast<std::uint32_t>(Kind::RenderTargetStrip);
    {
        // The SPUs make up the vectors a packed command points at: three pointers, as here.
        std::vector<hp2::EcstasyParticleQuad> quads(2);
        const hp2::EcstasyParticleQuad* ends[3];
        if (sizeof(quads) != sizeof(ends)) return false;
        std::memcpy(ends, &quads, sizeof(ends));
        if (ends[0] != quads.data() || ends[1] != quads.data() + 2) return false;
    }
    // The SPU program's buffers (digest_spu.c).
    return layout.commandSize <= 768 && layout.stripSize <= 512 && layout.textureSize <= 256 &&
        sizeof(hp2::EcstasyDrawCommand::kind) == 4 && sizeof(Strip::nativeTopologyCount) == sizeof(void*) &&
        sizeof(hp2::EcstasyDrawCommand::sampledPreviousFrame) == 1;
}
#pragma GCC diagnostic pop

// Waits for the SPUs to finish the job in the control line; false after half a second.
bool WaitForSpus(volatile Hp2SpuParticleControl& control)
{
    std::uint64_t started = 0;
    for (std::uint32_t spins = 0; control.done < g_threads; ++spins) {
        __asm__ volatile("or 1,1,1");
        if ((spins & 4095u) == 4095u) {
            const std::uint64_t now = sysGetSystemTime();
            if (!started) started = now;
            else if (now - started > 500000) {
                __asm__ volatile("or 2,2,2");
                return false;
            }
        }
    }
    __asm__ volatile("or 2,2,2");
    __sync_synchronize();
    return true;
}

void SpusBroken(const char* event)
{
    g_broken = true; // the SPUs may still read and write: their buffers stay as they are
    hp2::nativeParticleProjector.store(nullptr, std::memory_order_relaxed);
    hp2::render::drawDigestBegin.store(nullptr, std::memory_order_relaxed);
    hp2::nativeParticleStepper.store(nullptr, std::memory_order_relaxed);
    Log(event, nullptr);
}

// ---- The particle step (run 107; NativeParticleOffload.hpp, spu/particle_job.h) ----
static_assert(sizeof(hp2::NativeParticleStepRecord) == sizeof(Hp2SpuStepRecord) && sizeof(Hp2SpuStepRecord) == 32 &&
        offsetof(hp2::NativeParticleStepRecord, group) == offsetof(Hp2SpuStepRecord, group) &&
        offsetof(hp2::NativeParticleStepRecord, speed) == offsetof(Hp2SpuStepRecord, speed) &&
        offsetof(hp2::NativeParticleStepRecord, carMotionScale) == offsetof(Hp2SpuStepRecord, carMotionScale),
    "the engine's step records are the SPU program's");
static_assert(sizeof(hp2::NativeParticleStepGroup) == sizeof(Hp2SpuStepGroup) && sizeof(Hp2SpuStepGroup) == 48 &&
        offsetof(hp2::NativeParticleStepGroup, follow) == offsetof(Hp2SpuStepGroup, follow),
    "the engine's step groups are the SPU program's");
static_assert(sizeof(Hp2SpuStepJob) == 128, "one line");
namespace {
Hp2SpuStepJob g_stepJob;
}

bool Step(hp2::NativeParticleStepRecord* records, std::size_t count, const hp2::NativeParticleStepGroup* groups,
    std::size_t groupCount, float elapsed, std::int32_t ticks, hp2::NativeParticleStepHelp help, void* context)
{
    (void)groupCount;
    // The renderer may hold the SPUs for a draw list: the engine steps this one itself.
    std::unique_lock<std::mutex> lock(g_lock, std::try_to_lock);
    if (!lock.owns_lock() || g_broken || !count) return false;
    if ((reinterpret_cast<std::uintptr_t>(records) | reinterpret_cast<std::uintptr_t>(groups)) & 15u) return false;
    g_stepJob.recordsEa = Ea(records);
    g_stepJob.groupsEa = Ea(groups);
    g_stepJob.count = static_cast<std::uint32_t>(count);
    g_stepJob.elapsed = elapsed;
    g_stepJob.ticks = ticks;
    g_stepJob.speedScale = 0.0078125f;
    g_stepJob.directionScale = 0.007874015718698502f;
    g_stepJob.influenceScale = 0.003921568859368563f;
    volatile Hp2SpuParticleControl& control = g_control;
    control.job = 2;
    control.digestEa = Ea(&g_stepJob);
    control.nextChunk = 0;
    control.done = 0;
    control.matrixNext = 0;
    control.chunkCount = static_cast<std::uint32_t>((count + HP2_SPU_STEP_CHUNK - 1) / HP2_SPU_STEP_CHUNK);
    __sync_synchronize();
    control.generation = control.generation + 1;
    __sync_synchronize();
    // This thread takes chunks from the same counter as the SPUs instead of only waiting.
    if (help) {
        const std::uint32_t chunkCount = static_cast<std::uint32_t>((count + HP2_SPU_STEP_CHUNK - 1) / HP2_SPU_STEP_CHUNK);
        for (;;) {
            const std::uint32_t index = __sync_fetch_and_add(&g_control.nextChunk, 1u);
            if (index >= chunkCount) break;
            const std::size_t first = static_cast<std::size_t>(index) * HP2_SPU_STEP_CHUNK;
            help(context, first, count - first < HP2_SPU_STEP_CHUNK ? count - first : HP2_SPU_STEP_CHUNK);
        }
    }
    if (!WaitForSpus(g_control)) {
        SpusBroken("spu.step.timeout");
        return false;
    }
    return control.matrixNext == 0;
}

// The lock stays held from a successful DigestBegin to DigestEnd (the same thread).
bool DigestBegin(const hp2::EcstasyDrawCommand* commands, const std::uint32_t* order, std::size_t count,
    std::size_t splitAt, hp2::render::DrawDigestView& view)
{
    g_lock.lock();
    if (g_broken || !g_digestLayout || !count) {
        g_lock.unlock();
        return false;
    }
    if (!g_digestExtras) Allocate(g_digestExtras, kDigestExtraBytes); // without it only strips are gathered
    if (count > g_digestCapacity) {
        const std::size_t capacity = (count + 1024 + HP2_DRAW_DIGEST_CHUNK - 1) & ~static_cast<std::size_t>(HP2_DRAW_DIGEST_CHUNK - 1);
        free(g_digestRecords);
        free(g_digestChunks);
        free(g_digestMatrices);
        g_digestCapacity = 0;
        g_digestRecords = nullptr;
        g_digestChunks = nullptr;
        g_digestMatrices = nullptr;
        using Matrix = float[16];
        Matrix* matrices = nullptr;
        if (!Allocate(g_digestRecords, capacity) || !Allocate(g_digestChunks, capacity / HP2_DRAW_DIGEST_CHUNK) ||
            !Allocate(matrices, capacity / 2 + 64)) {
            free(g_digestRecords);
            free(g_digestChunks);
            g_digestRecords = nullptr;
            g_digestChunks = nullptr;
            g_lock.unlock();
            return false;
        }
        g_digestMatrices = matrices;
        g_digestCapacity = capacity;
    }
    volatile Hp2SpuParticleControl& control = g_control;
    auto& job = g_digestJob;
    job.commands = static_cast<std::uint32_t>(Ea(commands));
    job.order = static_cast<std::uint32_t>(Ea(order));
    job.count = static_cast<std::uint32_t>(count);
    job.chunkCount = static_cast<std::uint32_t>((count + HP2_DRAW_DIGEST_CHUNK - 1) / HP2_DRAW_DIGEST_CHUNK);
    job.splitChunk = static_cast<std::uint32_t>(splitAt / HP2_DRAW_DIGEST_CHUNK);
    job.records = static_cast<std::uint32_t>(Ea(g_digestRecords));
    job.chunks = static_cast<std::uint32_t>(Ea(g_digestChunks));
    job.matrices = static_cast<std::uint32_t>(Ea(g_digestMatrices));
    job.matrixCapacity = static_cast<std::uint32_t>(g_digestCapacity / 2 + 64);
    job.generation = control.generation + 1;
    job.extras = static_cast<std::uint32_t>(Ea(g_digestExtras));
    job.extraCapacity = g_digestExtras ? static_cast<std::uint32_t>(kDigestExtraBytes) : 0;
    view.extras = g_digestExtras;
    view.records = g_digestRecords;
    view.chunks = g_digestChunks;
    view.matrices = g_digestMatrices;
    view.chunkCount = job.chunkCount;
    view.generation = job.generation;
    control.job = 1;
    control.digestEa = Ea(&g_digestJob);
    control.matrixNext = 0;
    control.extraNext = 0;
    control.nextChunk = 0;
    control.done = 0;
    control.chunkCount = job.chunkCount;
    __sync_synchronize();
    control.generation = job.generation;
    __sync_synchronize();
    return true;
}

void DigestEnd()
{
    if (!WaitForSpus(g_control)) SpusBroken("spu.digest.timeout");
    g_lock.unlock();
}

} // namespace

bool Ps3SpuParticlesStart(Ps3SpuLog log)
{
    g_log = log;
    char detail[128];
    const s32 initialized = sysSpuInitialize(HP2_SPU_PARTICLE_MAX_THREADS, 0);
    // The image keeps pointing into the program, so the copy lives for the session.
    g_program = memalign(128, sizeof(hp2_particle_spu_program));
    if (!g_program) return false;
    std::memcpy(g_program, hp2_particle_spu_program, sizeof(hp2_particle_spu_program));
    s32 status = sysSpuImageImport(&g_image, g_program, 0);
    if (status) {
        std::snprintf(detail, sizeof(detail), "image=%d initialize=%d", static_cast<int>(status), static_cast<int>(initialized));
        Log("spu.particles.off", detail);
        return false;
    }
    static const char groupName[] = "hp2particles";
    sysSpuThreadGroupAttribute groupAttribute = {sizeof(groupName), groupName, 0, {0}};
    std::uint32_t threads = HP2_SPU_PARTICLE_MAX_THREADS;
    for (; threads > 0; --threads) {
        status = sysSpuThreadGroupCreate(&g_group, threads, 100, &groupAttribute);
        if (!status) break;
    }
    if (!threads) {
        std::snprintf(detail, sizeof(detail), "group=%d initialize=%d", static_cast<int>(status), static_cast<int>(initialized));
        Log("spu.particles.off", detail);
        return false;
    }
    if (!Allocate(g_groups, kGroups) || !Allocate(g_chunks, kChunks) || !Allocate(g_results, kChunks) ||
        !Allocate(g_records, kSlots) || !Allocate(g_quads, kSlots) || !Allocate(g_depths, kSlots) ||
        !Allocate(g_spans, kGroups) || !Allocate(g_pieces, kChunks)) {
        Log("spu.particles.off", "memory");
        sysSpuThreadGroupDestroy(g_group);
        return false;
    }
    g_control.viewEa = Ea(&g_view);
    g_control.groupsEa = Ea(g_groups);
    g_control.chunksEa = Ea(g_chunks);
    g_control.resultsEa = Ea(g_results);
    g_control.particlesEa = Ea(g_records);
    g_control.quadsEa = Ea(g_quads);
    g_control.depthsEa = Ea(g_depths);
    g_control.threads = threads;
    g_threads = threads;
    static const char threadName[] = "hp2particle";
    for (std::uint32_t index = 0; index < threads; ++index) {
        sysSpuThreadAttribute attribute = {threadName, sizeof(threadName), SPU_THREAD_ATTR_NONE};
        sysSpuThreadArgument argument = {Ea(&g_control), index, 0, 0};
        sys_spu_thread_t thread = 0;
        status = sysSpuThreadInitialize(&thread, g_group, index, &g_image, &attribute, &argument);
        if (status) {
            std::snprintf(detail, sizeof(detail), "thread=%d index=%u", static_cast<int>(status), static_cast<unsigned>(index));
            Log("spu.particles.off", detail);
            sysSpuThreadGroupDestroy(g_group);
            return false;
        }
    }
    status = sysSpuThreadGroupStart(g_group);
    if (status) {
        std::snprintf(detail, sizeof(detail), "start=%d", static_cast<int>(status));
        Log("spu.particles.off", detail);
        sysSpuThreadGroupDestroy(g_group);
        return false;
    }
    hp2::nativeParticleProjector.store(&Project, std::memory_order_relaxed);
    hp2::nativeParticleStepper.store(&Step, std::memory_order_relaxed);
    g_digestLayout = FillDigestLayout(g_digestJob.layout);
    if (g_digestLayout) {
        hp2::render::drawDigestEnd.store(&DigestEnd, std::memory_order_relaxed);
        hp2::render::drawDigestBegin.store(&DigestBegin, std::memory_order_relaxed);
    }
    std::snprintf(detail, sizeof(detail), "usable=%d command=%u strip=%u texture=%u", g_digestLayout ? 1 : 0,
        static_cast<unsigned>(g_digestJob.layout.commandSize), static_cast<unsigned>(g_digestJob.layout.stripSize),
        static_cast<unsigned>(g_digestJob.layout.textureSize));
    Log("spu.digest", detail);
    std::snprintf(detail, sizeof(detail), "threads=%u initialize=%d", static_cast<unsigned>(threads), static_cast<int>(initialized));
    Log("spu.particles.on", detail);
    return true;
}

void Ps3SpuParticlesStop()
{
    hp2::nativeParticleProjector.store(nullptr, std::memory_order_relaxed);
    hp2::nativeParticleStepper.store(nullptr, std::memory_order_relaxed);
    hp2::render::drawDigestBegin.store(nullptr, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_threads || g_broken) return;
    volatile Hp2SpuParticleControl& control = g_control;
    control.quit = 1;
    __sync_synchronize();
    control.generation = control.generation + 1;
    __sync_synchronize();
    u32 cause = 0, status = 0;
    sysSpuThreadGroupJoin(g_group, &cause, &status);
    sysSpuThreadGroupDestroy(g_group);
    sysSpuImageClose(&g_image);
    g_threads = 0;
}
