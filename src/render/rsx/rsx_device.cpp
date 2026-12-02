// PS3 RSX renderer. See rsx_device.hpp.
#include "src/render/rsx/rsx_device.hpp"

#include "src/render/common/draw_list.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/Texture.hpp"
#include "indep/inc/NativeRenderSettings.hpp"
#include "indep/inc/NativeProfile.hpp"

#include "hp2_f_program.h"
#include "hp2_fog_f_program.h"
#include "hp2_v_program.h"

#include <ppu-asm.h>
#include <rsx/rsx.h>
#include <sys/thread.h>
#include <sysutil/video.h>

#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace hp2 {
namespace render {
namespace rsx {
namespace {

constexpr u32 kCommandBytes = 1024u * 1024u;        // libgcm's own buffer, used only during setup
constexpr u32 kHostBytes = 8u * 1024u * 1024u;      // main memory mapped for the RSX
constexpr u32 kFrameCommandStart = 2u * 1024u * 1024u; // our command buffer inside the host memory
constexpr u32 kFrameCommandBytes = 4u * 1024u * 1024u;
constexpr u32 kCommandMargin = 64;                  // words kept free for the wrap in CommandBufferFull
constexpr u32 kGeometryBytes = 24u * 1024u * 1024u; // vertices + indices of one frame
constexpr u32 kTextureBudget = 128u * 1024u * 1024u;
// Resident solid strips (DrawBatch::resident): 11 floats per vertex (position, normal, uv,
// authored colour), then 32-bit indices relative to the start of the region.
constexpr u32 kResidentVertexBytes = 26u * 1024u * 1024u;
constexpr u32 kResidentIndexBytes = 6u * 1024u * 1024u;
constexpr u32 kResidentStride = 11u * sizeof(float);
constexpr u8 kFrameLabel = 250;                     // GCM label the frame-done fence uses
constexpr u8 kBatchLabel = 251;                     // bring-up: last batch the GPU finished
// The label is written after every 32nd batch (every batch with debug flag L): a backend
// label after each of ~2,000 draws a frame cost GPU time, and a hang report only needs the
// neighbourhood.
constexpr u32 kBatchLabelStride = 32;

// Bring-up: RSX fault code from the GCM graphics handler (0 = none).
volatile u32 g_rsxFault = 0;
void GraphicsHandler(const u32 value) { g_rsxFault = value ? value : 0xffffffffu; }
constexpr unsigned kBufferCount = 2;

unsigned AlignUp(unsigned value, unsigned alignment) { return (value + alignment - 1) & ~(alignment - 1); }

std::uint32_t ReadU32(const std::uint8_t* bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint64_t Fnv1a64(const std::uint8_t* bytes, std::size_t size, std::uint64_t hash)
{
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

u16 GcmFactor(BlendFactor factor, BlendAlphaSource source)
{
    switch (factor) {
    case BlendFactor::Zero: return GCM_ZERO;
    case BlendFactor::One: return GCM_ONE;
    case BlendFactor::Factor:
        return source == BlendAlphaSource::Destination ? GCM_DST_ALPHA
            : source == BlendAlphaSource::Constant     ? GCM_CONSTANT_ALPHA
                                                       : GCM_SRC_ALPHA;
    case BlendFactor::InverseFactor:
        return source == BlendAlphaSource::Destination ? GCM_ONE_MINUS_DST_ALPHA
            : source == BlendAlphaSource::Constant     ? GCM_ONE_MINUS_CONSTANT_ALPHA
                                                       : GCM_ONE_MINUS_SRC_ALPHA;
    }
    return GCM_ONE;
}

} // namespace

// ------------------------------------------------------------------ device
struct RsxDevice::Impl {
    LogFunction log{};

    gcmContextData* context{};
    void* hostMemory{};
    u32 width{}, height{}, colorPitch{}, depthPitch{};
    u32* color[kBufferCount]{};
    u32 colorOffset[kBufferCount]{};
    u32* depth{};
    u32 depthOffset{};
    unsigned currentBuffer{};
    bool firstFlip{true};
    u32 labelValue{};

    const rsxVertexProgram* vertexProgram{};
    const rsxFragmentProgram* fragmentProgram{};
    void* vertexUcode{};
    u32* fragmentUcode{};
    u32 fragmentOffset{};
    const rsxProgramConst* modeConstant{};
    const rsxProgramConst* lodConstant{}; // uLod: the PS2 mip level of detail (DrawBatch::lodScale)
    // Resident solid strips: the vertex program's transform/lighting constants (uResident,
    // uColumn0..3, uUnit, uLight, uAmbient, uDiffuse0..2, uDirection0..2) and each strip's
    // vertices and indices, kept in RSX memory until its vertex revision changes.
    enum ResidentConstant { kResident, kColumn0, kUnit = 5, kLight, kAmbient, kDiffuse0, kDirection0 = 11, kSpecular0 = 14,
        kEye = 17, kShine, kShine2, kReflect, kEnvironment0, kEnvironmentAlpha = 24, kResidentConstants };
    const rsxProgramConst* residentConstants[kResidentConstants]{};
    u8 normalAttribute{};
    // Which strips are in residentMemory: Strip::residency, valid in this generation (a reset
    // starts the next one).
    std::uint32_t residentGeneration{1};
    std::uint8_t* residentMemory{};
    u32 residentOffset{}, residentVertices{}, residentIndices{};
    std::uint32_t residentUploads{}, residentResets{}, residentDrawn{};
    // Resident draws that directly follow the previous one, with no command between them and
    // the next indices in memory: one draw could have drawn both (option: fewer batches).
    std::uint32_t residentMergeable{};
    const u32* afterResidentDraw{};
    u32 residentDrawEnd{};
    void PrepareResidents(std::vector<ResidentStrip>& residents, const std::vector<std::uint32_t>& missing);
    // rsx_debug.txt V: scalar bounds test, v: both, counting disagreements (A/B of the VMX one).
    void ApplyBoundsMode() const noexcept
    {
        const int mode = debugFlags.find('v') != std::string::npos ? 2 : debugFlags.find('V') != std::string::npos ? 1 : 0;
        ecstasyBoundsMode.store(mode, std::memory_order_relaxed);
    }
    u8 positionAttribute{}, texcoordAttribute{}, colorAttribute{}, textureUnit{};
    // Depth-palette passes (fog): own fragment program reading the depth buffer and a palette.
    const rsxFragmentProgram* fogProgram{};
    u32* fogUcode{};
    u32 fogOffset{};
    u8 fogDepthUnit{}, fogPaletteUnit{};
    gcmTexture depthTexture{};

    std::uint8_t* geometry{};
    u32 geometryOffset{};

    struct Texture {
        std::array<std::uint8_t, 164> descriptor{};
        const std::uint8_t* pixels{};
        const std::uint8_t* palette{};
        std::size_t pixelBytes{}, paletteBytes{};
        std::uint64_t contentHash{};
        bool immutable{};
        std::uint8_t* memory{};
        unsigned bytes{};
        gcmTexture gcm{};
        u8 minFilter{GCM_TEXTURE_NEAREST}, magFilter{GCM_TEXTURE_NEAREST};
        u8 wrapS{GCM_TEXTURE_CLAMP_TO_EDGE}, wrapT{GCM_TEXTURE_CLAMP_TO_EDGE};
        std::uint64_t validatedFrame{}, usedFrame{};
    };
    // Keyed by texture and, for storage published read-only by its pack, by the storage too:
    // some textures alternate between buffers every frame (two-frame animations), and one
    // entry per texture would decode and upload them again each time.
    struct TextureKey {
        const TextureInfo* info{};
        const void* pixels{};
        const void* palette{};
        bool operator==(const TextureKey& o) const noexcept
        {
            return info == o.info && pixels == o.pixels && palette == o.palette;
        }
    };
    struct TextureKeyHash {
        std::size_t operator()(const TextureKey& k) const noexcept
        {
            const auto mix = [](std::size_t h, const void* p) {
                return (h ^ reinterpret_cast<std::uintptr_t>(p)) * 0x9e3779b97f4a7c15ull;
            };
            return mix(mix(mix(0, k.info), k.pixels), k.palette);
        }
    };
    std::unordered_map<TextureKey, Texture, TextureKeyHash> textures;
    unsigned textureBytes{};
    std::vector<std::uint8_t> textureStaging; // cached memory: RSX memory is written only by memcpy
    unsigned reuploadLogs{};                  // rsx.reupload lines left this period
    unsigned mipFailureLogs{8};               // rsx.mip_failed lines left
    std::vector<u32> swizzleX, swizzleY;      // Upload: swizzled offset bits of each column and row
    Texture white;

    std::string screenshotPath;
    std::string debugFlags; // bring-up switches from USRDIR/rsx_debug.txt
    // rsx_debug P: textures as before the mip chains (level 0 only, linear layout), for A/B.
    // Changing it drops every texture; each is uploaded again in the other layout when used.
    bool linearTextures{};
    // M: Seal moves the commands into draw order (instead of the draw list following the
    // frame's index order). Read by the game thread before each Seal, hence atomic.
    std::atomic<bool> materializeOrder{false};
    // Remote checks: a requested screenshot frame is rendered with its own debug flags
    // (stage 1, audited), then written at the start of the next Render (stage 2).
    std::string shotFlags, savedFlags;
    int shotStage{};
    std::vector<std::uint8_t> fragmentCopy; // bring-up: pristine fragment ucode
    unsigned fragmentBytes{};
    bool overlapLogged{}, ucodeLogged{};
    void CheckAllocation(const void* memory, unsigned bytes);
    bool Debug(char flag) const { return debugFlags.find(flag) != std::string::npos; }

    // Bring-up: what each batch of the last frame drew (indexed by the batch label).
    struct BatchRecord {
        unsigned width{}, height{}, pitch{}, wrapS{}, wrapT{}, count{}, first{}, lines{}, untextured{};
        unsigned minIndex{}, maxIndex{}, vertices{}, minFilter{}, offset{}, drawn{};
        unsigned blendOn{}, blendSrc{}, blendDst{}, blendEq{}, blendSource{}, depthTest{}, depthWrite{}, tfx{}, alphaTest{};
        float blendConstant{};
        float scale[3]{}, offset3[3]{};
        float maxXyz{}, minW{}, maxW{};
        int viewport[4]{}, scissor[4]{};
    };
    std::vector<BatchRecord> lastBatches;

    DrawListBuilder builder{true}; // second PPU hardware thread builds half of each frame
    bool builderConfigured{};
    std::uint64_t frameNumber{};
    std::uint32_t uploadsThisPeriod{}, evictionsThisPeriod{}, skippedBlends{}, skippedSamples{}, overflow{},
        missingTextures{};
    double buildMs{}, uploadMs{}, submitMs{}, frameMs{}, waitMs{};
    unsigned periodFrames{};
    std::chrono::steady_clock::time_point periodStart{};
    std::chrono::steady_clock::time_point lastFrame{};

    void Initialize();
    void Shutdown();
    void ConfigureVideo();
    void WaitForLabel(u32 value);
    // The previous frame's draws must be finished before RSX memory they read (geometry,
    // residents, textures) is rewritten or freed. Before the frame is retired this is called
    // only where such a write happens (usually never), so the game thread rarely waits.
    bool gpuIdle{};
    void EnsureGpuIdle();

    // GPU timing: every kTimingInterval frames one frame writes an RSX timestamp after each
    // draw and around each pass. The next frame, once the GPU is idle, charges each interval
    // to the category of the stamp that ends it and logs rsx.gputime / rsx.gpucost.
    // Category: pass * 128 + (draw kind, +32 when blended), or one of the kCost* values.
    static constexpr unsigned kTimingSlots = 2000;
    static constexpr unsigned kTimingInterval = 150;
    static constexpr u16 kCostFog = 100, kCostClear = 110, kCostPassSetup = 111, kCostPassEnd = 112, kCostStart = 0xffff;
    bool timingFrame{}, timingPending{};
    unsigned timingCount{};
    std::array<u16, kTimingSlots> timingCategory{};
    void Stamp(u16 category)
    {
        if (!timingFrame || timingCount >= kTimingSlots) return;
        timingCategory[timingCount] = category;
        // Not rsxSetTimeStamp: PSL1GHT's writes the value one word too far (word 1 is left as
        // stale memory and the value runs as the next command: RSX fault 0x106). Every report
        // record carries the GPU timer, so a pixel-count report gives the same timestamp.
        rsxSetReport(context, GCM_ZPASS_PIXEL_CNT, timingCount++);
    }
    void ReadGpuTiming();
    void RewindCommandBuffer();
    void TakeCommandBuffer();
    u32* frameCommands{};
    u32 frameCommandOffset{};
    u32 commandWraps{};
    void SetRenderTarget(unsigned index);
    void BindSurface(u32 colorOffset, u32 colorPitch, u32 depthOffset, u32 depthPitch, u32 surfaceWidth, u32 surfaceHeight);
    // Offscreen targets 7..14 (mirror, environment faces, environment image): colour and
    // depth surfaces in RSX memory, sampled as linear A8R8G8B8 textures by later passes.
    struct Offscreen {
        u32 width{}, height{}, pitch{};
        std::uint8_t* color{};
        std::uint8_t* depth{};
        u32 colorOffset{}, depthOffset{};
        bool initialized{};
        Texture texture;
    };
    std::array<Offscreen, 15> offscreen;
    bool EnsureOffscreen(int id, int targetWidth, int targetHeight);
    void Flip();
    bool Upload(const TextureInfo& texture, Texture& entry);
    void DropTextures();
    void Evict(unsigned needed);
    Texture* ResolveTexture(const TextureInfo& texture);
    void BindTexture(const Texture& texture, bool interfaceFilter);
    void WriteScreenshot();
    void DrawTestPattern(unsigned byteOffset); // bring-up: known colours through every shader path
    Texture testTexture;
    void Render(EcstasyFrame& frame);

    // Render thread. The game thread hands each frame over (Submit) and waits only until
    // Render has retired it (frame.Complete(), once geometry and textures are in RSX
    // memory); command emission and the flip then overlap the game's next update and
    // capture. Everything after retirement uses only the device's and the builder's own
    // data. Debug flag S (read at start-up) keeps the old serial path.
    bool threaded{};
    sys_ppu_thread_t renderThread{};
    bool renderThreadStarted{};
    std::mutex renderMutex;
    std::condition_variable renderWake, renderDone;
    EcstasyFrame* pendingFrame{};
    bool renderBusy{}, frameRetired{}, renderStop{};
    std::exception_ptr renderFailure;
    static void RenderThreadEntry(void* self);
    void RenderLoop();
    void Submit(EcstasyFrame& frame);   // game thread
    void WaitIdle();                    // game thread: previous frame fully emitted
    void SignalRetired();               // render thread, right after frame.Complete()
    void StopRenderThread() noexcept;
};

void RsxDevice::Impl::ConfigureVideo()
{
    videoResolution resolution{};
    u8 chosen = 0;
    for (const u8 id : {static_cast<u8>(VIDEO_RESOLUTION_720), static_cast<u8>(VIDEO_RESOLUTION_480)}) {
        if (videoGetResolutionAvailability(VIDEO_PRIMARY, id, VIDEO_ASPECT_AUTO, 0) != 1) continue;
        if (videoGetResolution(id, &resolution) == 0) {
            chosen = id;
            break;
        }
    }
    if (!chosen) throw std::runtime_error("No usable video resolution (720p or 480p)");
    videoConfiguration config{};
    config.resolution = chosen;
    config.format = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect = VIDEO_ASPECT_AUTO;
    config.pitch = static_cast<u32>(resolution.width) * 4;
    if (videoConfigure(VIDEO_PRIMARY, &config, nullptr, 0) != 0) throw std::runtime_error("videoConfigure failed");
    width = resolution.width;
    height = resolution.height;
}

void RsxDevice::Impl::WaitForLabel(u32 value)
{
    volatile u32* label = gcmGetLabelAddress(kFrameLabel);
    unsigned spins = 0;
    while (*label != value) {
        usleep(30);
        if (++spins == 66000) { // ~2 s: report where the GPU stopped, once
            const u32 done = *gcmGetLabelAddress(kBatchLabel);
            char detail[400];
            std::snprintf(detail, sizeof(detail), "frame=%llu fault=0x%x last_batch_done=%u batches=%u label_stride=%u",
                static_cast<unsigned long long>(frameNumber), static_cast<unsigned>(g_rsxFault), done,
                static_cast<unsigned>(lastBatches.size()), Debug('L') ? 1u : kBatchLabelStride);
            log("rsx.stall", detail);
            unsigned shown = 0;
            for (std::size_t i = done + 1; i < lastBatches.size() && shown < 3; ++i) {
                const auto& next = lastBatches[i];
                if (!next.drawn) continue;
                ++shown;
                std::snprintf(detail, sizeof(detail),
                    "batch=%u tex=%ux%u pitch=%u wrap=%u/%u min=%u count=%u indices=%u..%u/%u lines=%u untextured=%u "
                    "blend=%u src=0x%x dst=0x%x eq=0x%x alpha_source=%u constant=%.3f depth=%u/%u tfx=%u alpha_test=%u "
                    "scale=%g,%g,%g offset=%g,%g,%g max_xyz=%g w=%g..%g",
                    static_cast<unsigned>(i), next.width, next.height, next.pitch, next.wrapS, next.wrapT, next.minFilter,
                    next.count, next.minIndex, next.maxIndex, next.vertices, next.lines, next.untextured, next.blendOn,
                    next.blendSrc, next.blendDst, next.blendEq, next.blendSource, next.blendConstant, next.depthTest,
                    next.depthWrite, next.tfx, next.alphaTest, next.scale[0], next.scale[1], next.scale[2],
                    next.offset3[0], next.offset3[1], next.offset3[2], next.maxXyz, next.minW, next.maxW);
                log("rsx.stall_batch", detail);
            }
        }
    }
}

// Command buffer. libgcm's default context hands out its buffer in segments: `end` is
// the end of the current segment and the system callback moves to the next one. Frames
// larger than a segment (every race frame) then left our per-frame rewind and that
// callback disagreeing about where the GPU was, and the RSX ran stale commands (graphics
// fault 0x200). The renderer therefore owns one plain buffer in the mapped host memory:
// each frame starts at its beginning, and a frame that fills it waits for the GPU to
// pass the end and wraps (CommandBufferFull).
namespace {
RsxDevice::Impl* g_device = nullptr;

// Sends the GPU back to the start of the buffer and waits until it has fetched every
// command before it, so the start can be written again.
void JumpToStart(gcmContextData* context, u32 startOffset)
{
    rsxSetJumpCommand(context, startOffset);
    __asm__ __volatile__("sync" ::: "memory"); // commands visible before the put pointer moves
    gcmControlRegister volatile* control = gcmGetControlRegister();
    control->put = startOffset;
    while (control->get != startOffset) usleep(30);
}

s32 CommandBufferFull(gcmContextData* context, u32)
{
    auto* self = g_device;
    context->end = self->frameCommands + kFrameCommandBytes / 4 - 1; // the margin holds the jump
    JumpToStart(context, self->frameCommandOffset);
    context->current = context->begin;
    context->end = context->begin + kFrameCommandBytes / 4 - kCommandMargin;
    ++self->commandWraps;
    return 0;
}
} // namespace

void RsxDevice::Impl::TakeCommandBuffer()
{
    frameCommands = reinterpret_cast<u32*>(static_cast<std::uint8_t*>(hostMemory) + kFrameCommandStart);
    if (gcmAddressToOffset(frameCommands, &frameCommandOffset) != 0)
        throw std::runtime_error("RSX command buffer is not mapped");
    g_device = this;
    JumpToStart(context, frameCommandOffset); // from libgcm's buffer into ours
    context->begin = frameCommands;
    context->current = frameCommands;
    context->end = frameCommands + kFrameCommandBytes / 4 - kCommandMargin;
    context->callback = reinterpret_cast<gcmContextCallback>(__get_opd32(CommandBufferFull));
}

void RsxDevice::Impl::RewindCommandBuffer()
{
    if (context->current == context->begin) return;
    JumpToStart(context, frameCommandOffset);
    context->current = context->begin;
}

void RsxDevice::Impl::Initialize()
{
    hostMemory = memalign(1024 * 1024, kHostBytes);
    if (!hostMemory) throw std::runtime_error("RSX host buffer allocation failed");
    if (rsxInit(&context, kCommandBytes, kHostBytes, hostMemory) != 0 || !context)
        throw std::runtime_error("rsxInit failed");
    gcmSetGraphicsHandler(GraphicsHandler);
    if (std::FILE* flags = std::fopen("/dev_hdd0/game/NFHP30001/USRDIR/rsx_debug.txt", "r")) {
        char text[32]{};
        if (std::fgets(text, sizeof(text), flags)) debugFlags = text;
        std::fclose(flags);
        log("rsx.debug_flags", debugFlags.c_str());
    }
    materializeOrder.store(debugFlags.find('M') != std::string::npos, std::memory_order_relaxed);
    ApplyBoundsMode();
    linearTextures = debugFlags.find('P') != std::string::npos;
    threaded = debugFlags.find('S') == std::string::npos; // S: render on the game thread
    ConfigureVideo();

    // Settle the RSX before the display buffers are registered.
    *gcmGetLabelAddress(kFrameLabel) = 0;
    rsxSetWriteBackendLabel(context, kFrameLabel, ++labelValue);
    rsxFlushBuffer(context);
    WaitForLabel(labelValue);
    TakeCommandBuffer();
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    colorPitch = width * 4;
    depthPitch = width * 4;
    for (unsigned i = 0; i < kBufferCount; ++i) {
        color[i] = static_cast<u32*>(rsxMemalign(64, height * colorPitch));
        if (!color[i]) throw std::runtime_error("RSX colour buffer allocation failed");
        std::memset(color[i], 0, height * colorPitch);
        rsxAddressToOffset(color[i], &colorOffset[i]);
        gcmSetDisplayBuffer(static_cast<u8>(i), colorOffset[i], colorPitch, width, height);
    }
    depth = static_cast<u32*>(rsxMemalign(64, height * depthPitch));
    if (!depth) throw std::runtime_error("RSX depth buffer allocation failed");
    rsxAddressToOffset(depth, &depthOffset);

    // Programs are cgcomp output embedded at build time; the fragment program runs from
    // RSX memory.
    vertexProgram = reinterpret_cast<const rsxVertexProgram*>(hp2_v_program);
    fragmentProgram = reinterpret_cast<const rsxFragmentProgram*>(hp2_f_program);
    u32 vertexSize = 0, fragmentSize = 0;
    rsxVertexProgramGetUCode(vertexProgram, &vertexUcode, &vertexSize);
    void* fragmentSource = nullptr;
    rsxFragmentProgramGetUCode(fragmentProgram, &fragmentSource, &fragmentSize);
    fragmentUcode = static_cast<u32*>(rsxMemalign(64, fragmentSize));
    if (!fragmentUcode) throw std::runtime_error("RSX fragment program allocation failed");
    std::memcpy(fragmentUcode, fragmentSource, fragmentSize);
    fragmentBytes = fragmentSize;
    fragmentCopy.assign(static_cast<const std::uint8_t*>(fragmentSource),
        static_cast<const std::uint8_t*>(fragmentSource) + fragmentSize);
    rsxAddressToOffset(fragmentUcode, &fragmentOffset);
    modeConstant = rsxVertexProgramGetConst(vertexProgram, "uMode");
    lodConstant = rsxVertexProgramGetConst(vertexProgram, "uLod");
    static const char* const residentNames[kResidentConstants] = {"uResident", "uColumn0", "uColumn1", "uColumn2",
        "uColumn3", "uUnit", "uLight", "uAmbient", "uDiffuse0", "uDiffuse1", "uDiffuse2", "uDirection0", "uDirection1",
        "uDirection2", "uSpecular0", "uSpecular1", "uSpecular2", "uEye", "uShine", "uShine2", "uReflect", "uEnvironment0",
        "uEnvironment1", "uEnvironment2", "uEnvironmentAlpha"};
    for (int i = 0; i < kResidentConstants; ++i) {
        residentConstants[i] = rsxVertexProgramGetConst(vertexProgram, residentNames[i]);
        if (!residentConstants[i]) throw std::runtime_error(std::string("RSX vertex program lacks ") + residentNames[i]);
    }
    const auto* normal = rsxVertexProgramGetAttrib(vertexProgram, "aNormal");
    if (!normal) throw std::runtime_error("RSX vertex program lacks aNormal");
    normalAttribute = static_cast<u8>(normal->index);
    const auto* position = rsxVertexProgramGetAttrib(vertexProgram, "aPosition");
    const auto* texcoord = rsxVertexProgramGetAttrib(vertexProgram, "aTexcoord");
    const auto* colour = rsxVertexProgramGetAttrib(vertexProgram, "aColor");
    const auto* sampler = rsxFragmentProgramGetAttrib(fragmentProgram, "uTexture");
    if (!modeConstant || !lodConstant || !position || !texcoord || !colour || !sampler)
        throw std::runtime_error("RSX programs lack their inputs (uMode, uLod, aPosition, aTexcoord, aColor, uTexture)");
    positionAttribute = static_cast<u8>(position->index);
    texcoordAttribute = static_cast<u8>(texcoord->index);
    colorAttribute = static_cast<u8>(colour->index);
    textureUnit = static_cast<u8>(sampler->index);

    fogProgram = reinterpret_cast<const rsxFragmentProgram*>(hp2_fog_f_program);
    void* fogSource = nullptr;
    u32 fogSize = 0;
    rsxFragmentProgramGetUCode(fogProgram, &fogSource, &fogSize);
    fogUcode = static_cast<u32*>(rsxMemalign(64, fogSize));
    if (!fogUcode) throw std::runtime_error("RSX fog program allocation failed");
    std::memcpy(fogUcode, fogSource, fogSize);
    rsxAddressToOffset(fogUcode, &fogOffset);
    const auto* fogDepth = rsxFragmentProgramGetAttrib(fogProgram, "uDepth");
    const auto* fogPalette = rsxFragmentProgramGetAttrib(fogProgram, "uPalette");
    if (!fogDepth || !fogPalette) throw std::runtime_error("RSX fog program lacks uDepth/uPalette");
    fogDepthUnit = static_cast<u8>(fogDepth->index);
    fogPaletteUnit = static_cast<u8>(fogPalette->index);

    geometry = static_cast<std::uint8_t*>(rsxMemalign(128, kGeometryBytes));
    if (!geometry) throw std::runtime_error("RSX geometry buffer allocation failed");
    rsxAddressToOffset(geometry, &geometryOffset);
    residentMemory = static_cast<std::uint8_t*>(rsxMemalign(128, kResidentVertexBytes + kResidentIndexBytes));
    if (!residentMemory) throw std::runtime_error("RSX resident strip allocation failed");
    rsxAddressToOffset(residentMemory, &residentOffset);

    // 1x1 white texture for untextured batches (the program ignores it but samples it).
    white.memory = static_cast<std::uint8_t*>(rsxMemalign(128, 128));
    if (!white.memory) throw std::runtime_error("RSX texture allocation failed");
    std::memset(white.memory, 255, 128);
    u32 whiteOffset = 0;
    rsxAddressToOffset(white.memory, &whiteOffset);
    white.gcm.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    white.gcm.mipmap = 1;
    white.gcm.dimension = GCM_TEXTURE_DIMS_2D;
    white.gcm.cubemap = GCM_FALSE;
    white.gcm.remap = (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
        (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
        (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
        (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
        (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
        (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT);
    white.gcm.width = 1;
    white.gcm.height = 1;
    white.gcm.depth = 1;
    white.gcm.location = GCM_LOCATION_RSX;
    white.gcm.pitch = 64;
    white.gcm.offset = whiteOffset;

    // The linear Z24S8 depth buffer read as A8R8G8B8 by the fog program (A, R, G = depth bytes).
    depthTexture = white.gcm;
    depthTexture.width = static_cast<u16>(width);
    depthTexture.height = static_cast<u16>(height);
    depthTexture.pitch = depthPitch;
    depthTexture.offset = depthOffset;

    SetRenderTarget(currentBuffer);
    char detail[200];
    std::snprintf(detail, sizeof(detail), "width=%u height=%u buffers=%u texture_budget_kb=%u geometry_kb=%u",
        static_cast<unsigned>(width), static_cast<unsigned>(height), kBufferCount, kTextureBudget / 1024,
        kGeometryBytes / 1024);
    log("rsx.ready", detail);
}

void RsxDevice::Impl::Shutdown()
{
    if (context) {
        rsxSetWriteBackendLabel(context, kFrameLabel, ++labelValue);
        rsxFlushBuffer(context);
        WaitForLabel(labelValue);
        gcmSetWaitFlip(context);
        rsxFinish(context, 1);
    }
    for (auto& entry : textures)
        if (entry.second.memory) rsxFree(entry.second.memory);
    textures.clear();
    if (white.memory) rsxFree(white.memory);
    white.memory = nullptr;
    if (geometry) rsxFree(geometry);
    geometry = nullptr;
    if (fragmentUcode) rsxFree(fragmentUcode);
    fragmentUcode = nullptr;
    if (fogUcode) rsxFree(fogUcode);
    fogUcode = nullptr;
    for (auto& target : offscreen) {
        if (target.color) rsxFree(target.color);
        if (target.depth) rsxFree(target.depth);
        target = Offscreen{};
    }
    // The display buffers stay registered with the video output until the process ends.
    context = nullptr;
}

void RsxDevice::Impl::SetRenderTarget(unsigned index)
{
    BindSurface(colorOffset[index], colorPitch, depthOffset, depthPitch, width, height);
}

void RsxDevice::Impl::BindSurface(u32 colorAt, u32 colorStride, u32 depthAt, u32 depthStride, u32 surfaceWidth,
    u32 surfaceHeight)
{
    gcmSurface surface{};
    surface.colorFormat = GCM_SURFACE_A8R8G8B8; // destination alpha is a GS blend input
    surface.colorTarget = GCM_SURFACE_TARGET_0;
    surface.colorLocation[0] = GCM_LOCATION_RSX;
    surface.colorOffset[0] = colorAt;
    surface.colorPitch[0] = colorStride;
    for (int i = 1; i < 4; ++i) {
        surface.colorLocation[i] = GCM_LOCATION_RSX;
        surface.colorOffset[i] = 0;
        surface.colorPitch[i] = 64;
    }
    surface.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    surface.depthLocation = GCM_LOCATION_RSX;
    surface.depthOffset = depthAt;
    surface.depthPitch = depthStride;
    surface.type = GCM_SURFACE_TYPE_LINEAR;
    surface.antiAlias = GCM_SURFACE_CENTER_1;
    surface.width = static_cast<u16>(surfaceWidth);
    surface.height = static_cast<u16>(surfaceHeight);
    surface.x = 0;
    surface.y = 0;
    rsxSetSurface(context, &surface);
}

bool RsxDevice::Impl::EnsureOffscreen(int id, int targetWidth, int targetHeight)
{
    if (id < 7 || id > 14 || targetWidth <= 0 || targetHeight <= 0 || targetWidth > 2048 || targetHeight > 2048)
        return false;
    auto& target = offscreen[static_cast<std::size_t>(id)];
    const u32 w = static_cast<u32>(targetWidth), h = static_cast<u32>(targetHeight);
    if (target.color && target.width == w && target.height == h) return true;
    if (target.color) { // size changed: the GPU may still read the old surfaces
        WaitForLabel(labelValue);
        rsxFree(target.color);
        rsxFree(target.depth);
        target = Offscreen{};
    }
    const u32 pitch = AlignUp(w * 4, 64);
    target.color = static_cast<std::uint8_t*>(rsxMemalign(64, pitch * h));
    target.depth = static_cast<std::uint8_t*>(rsxMemalign(64, pitch * h));
    if (!target.color || !target.depth) {
        if (target.color) rsxFree(target.color);
        if (target.depth) rsxFree(target.depth);
        target = Offscreen{};
        return false;
    }
    CheckAllocation(target.color, pitch * h);
    CheckAllocation(target.depth, pitch * h);
    target.width = w;
    target.height = h;
    target.pitch = pitch;
    rsxAddressToOffset(target.color, &target.colorOffset);
    rsxAddressToOffset(target.depth, &target.depthOffset);
    target.texture = white;
    target.texture.memory = target.color;
    target.texture.gcm.width = static_cast<u16>(w);
    target.texture.gcm.height = static_cast<u16>(h);
    target.texture.gcm.pitch = pitch;
    target.texture.gcm.offset = target.colorOffset;
    target.texture.minFilter = GCM_TEXTURE_LINEAR;
    target.texture.magFilter = GCM_TEXTURE_LINEAR;
    target.texture.wrapS = target.texture.wrapT = GCM_TEXTURE_CLAMP_TO_EDGE;
    char detail[96];
    std::snprintf(detail, sizeof(detail), "id=%d size=%ux%u bytes=%u", id, w, h, pitch * h * 2);
    log("rsx.offscreen", detail);
    return true;
}

void RsxDevice::Impl::Flip()
{
    if (!firstFlip) {
        while (gcmGetFlipStatus() != 0) usleep(200);
    }
    gcmResetFlipStatus();
    gcmSetFlip(context, static_cast<u8>(currentBuffer));
    rsxFlushBuffer(context);
    gcmSetWaitFlip(context);
    currentBuffer = (currentBuffer + 1) % kBufferCount;
    firstFlip = false;
}

void RsxDevice::Impl::CheckAllocation(const void* memory, unsigned bytes)
{
    if (!memory || overlapLogged) return;
    const auto begin = reinterpret_cast<std::uintptr_t>(memory), end = begin + bytes;
    const auto overlaps = [&](const void* other, std::size_t size) {
        const auto b = reinterpret_cast<std::uintptr_t>(other);
        return other && begin < b + size && b < end;
    };
    const char* what = nullptr;
    if (overlaps(geometry, kGeometryBytes)) what = "geometry";
    else if (overlaps(fragmentUcode, fragmentBytes)) what = "fragment ucode";
    else if (overlaps(depth, height * depthPitch)) what = "depth buffer";
    else if (overlaps(white.memory, 128)) what = "white texture";
    for (unsigned i = 0; i < kBufferCount && !what; ++i)
        if (overlaps(color[i], height * colorPitch)) what = "colour buffer";
    for (const auto& entry : textures)
        if (!what && entry.second.memory && entry.second.memory != memory && overlaps(entry.second.memory, entry.second.bytes))
            what = "another texture";
    u32 offset = 0;
    rsxAddressToOffset(const_cast<void*>(memory), &offset);
    if (!what && offset + bytes > 0x0f900000u) what = "end of local memory";
    if (!what) return;
    overlapLogged = true;
    char detail[160];
    std::snprintf(detail, sizeof(detail), "frame=%llu texture 0x%llx+%u (offset 0x%x) overlaps %s",
        static_cast<unsigned long long>(frameNumber), static_cast<unsigned long long>(begin), bytes, offset, what);
    log("rsx.overlap", detail);
}

void RsxDevice::Impl::Evict(unsigned needed)
{
    // Least recently used first; never a texture used in the current frame.
    std::vector<std::pair<std::uint64_t, TextureKey>> order;
    for (const auto& entry : textures)
        if (entry.second.memory && entry.second.usedFrame < frameNumber) order.emplace_back(entry.second.usedFrame, entry.first);
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    unsigned freed = 0;
    for (const auto& victim : order) {
        auto it = textures.find(victim.second);
        rsxFree(it->second.memory);
        textureBytes -= it->second.bytes;
        freed += it->second.bytes;
        textures.erase(it);
        ++evictionsThisPeriod;
        if (freed >= needed * 2) break;
    }
}

void RsxDevice::Impl::DropTextures()
{
    EnsureGpuIdle();
    for (auto& entry : textures)
        if (entry.second.memory) rsxFree(entry.second.memory);
    textures.clear();
    textureBytes = 0;
}

void RsxDevice::Impl::EnsureGpuIdle()
{
    if (gpuIdle) return;
    const auto waitStart = std::chrono::steady_clock::now();
    WaitForLabel(labelValue);
    waitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
    gpuIdle = true;
}

void RsxDevice::Impl::ReadGpuTiming()
{
    timingPending = false;
    static const char* const kKinds[17] = {"ui", "solid", "worldpoly", "rtpoly", "particle", "mirrorover", "worldstrip",
        "rtstrip", "reflect", "filter", "specular", "screen", "fogkind", "focus", "dof", "bw", "dstfilter"};
    struct Cost { double ms{}; unsigned stamps{}; };
    std::map<u16, Cost> costs;
    std::array<double, 15> passMs{};
    const u64 first = gcmGetTimeStamp(0);
    u64 previous = first;
    for (unsigned k = 1; k < timingCount; ++k) {
        const u64 now = gcmGetTimeStamp(k);
        const double ms = now >= previous ? static_cast<double>(now - previous) / 1e6 : 0.0; // nanoseconds
        previous = now;
        const u16 category = timingCategory[k];
        auto& cost = costs[category];
        cost.ms += ms;
        ++cost.stamps;
        if (category / 128 < passMs.size()) passMs[category / 128] += ms;
    }
    const double total = static_cast<double>(previous - first) / 1e6;
    char line[400];
    int n = std::snprintf(line, sizeof(line), "frame=%llu total_ms=%.2f stamps=%u%s",
        static_cast<unsigned long long>(frameNumber - 1), total, timingCount, timingCount >= kTimingSlots ? " (truncated)" : "");
    for (unsigned pass = 0; pass < passMs.size() && n < 360; ++pass)
        if (passMs[pass] > 0.0) n += std::snprintf(line + n, sizeof(line) - n, " pass%u=%.2f", pass, passMs[pass]);
    log("rsx.gputime", line);
    std::vector<std::pair<double, u16>> order;
    for (const auto& entry : costs) order.emplace_back(entry.second.ms, entry.first);
    std::sort(order.rbegin(), order.rend());
    n = 0;
    line[0] = 0;
    for (std::size_t i = 0; i < order.size() && i < 14 && n < 340; ++i) {
        const u16 category = order[i].second;
        const unsigned pass = category / 128, sub = category % 128;
        char name[24];
        if (sub == kCostFog) std::snprintf(name, sizeof(name), "fog");
        else if (sub == kCostClear) std::snprintf(name, sizeof(name), "clear");
        else if (sub == kCostPassSetup) std::snprintf(name, sizeof(name), "setup");
        else if (sub == kCostPassEnd) std::snprintf(name, sizeof(name), "passend");
        else std::snprintf(name, sizeof(name), "%s%s", (sub & 31) < 17 ? kKinds[sub & 31] : "?", sub >= 32 ? "+b" : "");
        n += std::snprintf(line + n, sizeof(line) - n, "%sp%u:%s=%.2f/%u", n ? " " : "", pass, name, order[i].first,
            costs[category].stamps);
    }
    log("rsx.gpucost", line);
}

bool RsxDevice::Impl::Upload(const TextureInfo& texture, Texture& entry)
{
    EnsureGpuIdle(); // frees, evicts and writes texture memory
    const auto* wire = texture.descriptor->authoredRecord;
    const auto baseBytes = static_cast<std::size_t>(ReadU32(wire + 0x44));
    // The authored mip chain (descriptor 0x6E: levels - 1), as the PC renderer uploads it
    // (DecodeTextureUpload): each level follows the previous one in the source, a quarter of
    // its size. The RSX samples mip levels only from swizzled textures. rsx_debug P: level 0
    // in the linear layout, the upload before the mip chains.
    const unsigned authoredLevels = linearTextures ? 1u : std::min(static_cast<unsigned>(wire[0x6e]) + 1u, 7u);
    std::array<std::vector<std::uint8_t>, 7> rgba;
    std::uint32_t textureWidth{}, textureHeight{};
    rgba[0] = DecodeTextureMipRgba(texture, 0, 0, baseBytes, textureWidth, textureHeight, true);
    if (!textureWidth || !textureHeight || textureWidth > 4096 || textureHeight > 4096 ||
        rgba[0].size() < static_cast<std::size_t>(textureWidth) * textureHeight * 4)
        return false;
    unsigned levels = 1;
    for (std::size_t sourceOffset = baseBytes; levels < authoredLevels; ++levels) {
        const auto bytes = baseBytes >> (2u * levels);
        std::uint32_t w{}, h{};
        try {
            rgba[levels] = DecodeTextureMipRgba(texture, levels, sourceOffset, bytes, w, h, true);
        } catch (const std::exception& error) {
            if (mipFailureLogs) {
                --mipFailureLogs;
                char detail[192];
                std::snprintf(detail, sizeof(detail), "texture=%p level=%u of %u: %s", static_cast<const void*>(&texture),
                    levels, authoredLevels, error.what());
                log("rsx.mip_failed", detail);
            }
            break;
        }
        if (w != (textureWidth >> levels) || h != (textureHeight >> levels) || !w || !h ||
            rgba[levels].size() < static_cast<std::size_t>(w) * h * 4)
            break;
        sourceOffset += bytes;
    }
    const bool swizzled = !linearTextures;
    const unsigned pitch = swizzled ? textureWidth * 4 : AlignUp(textureWidth * 4, 64);
    std::array<unsigned, 7> levelOffset{};
    unsigned bytes = 0;
    for (unsigned level = 0; level < levels; ++level) {
        levelOffset[level] = bytes; // swizzled levels follow each other unpadded
        bytes += swizzled ? (textureWidth >> level) * (textureHeight >> level) * 4u : pitch * textureHeight;
    }
    if (entry.bytes != bytes || !entry.memory) {
        if (entry.memory) {
            rsxFree(entry.memory);
            textureBytes -= entry.bytes;
            entry.memory = nullptr;
            entry.bytes = 0;
        }
        if (textureBytes + bytes > kTextureBudget) Evict(bytes);
        entry.memory = static_cast<std::uint8_t*>(rsxMemalign(128, bytes));
        CheckAllocation(entry.memory, bytes);
        if (!entry.memory) {
            Evict(bytes);
            entry.memory = static_cast<std::uint8_t*>(rsxMemalign(128, bytes));
            if (!entry.memory) return false;
        }
        entry.bytes = bytes;
        textureBytes += bytes;
    }
    // A8R8G8B8 is one big-endian word per texel: bytes A, R, G, B. Built in cached memory:
    // the PPU maps RSX memory uncached, where four byte stores per texel are very slow.
    // Swizzled: the low bits of x and y interleaved (x in the even bits), then the remaining
    // high bits of the longer side.
    textureStaging.resize(bytes);
    for (unsigned level = 0; level < levels; ++level) {
        const std::uint32_t w = textureWidth >> level, h = textureHeight >> level;
        if (swizzled) {
            unsigned logW = 0, logH = 0;
            while ((1u << logW) < w) ++logW;
            while ((1u << logH) < h) ++logH;
            const unsigned shared = std::min(logW, logH);
            const auto spread = [shared](std::vector<u32>& table, std::uint32_t size, unsigned shift) {
                table.resize(size);
                for (std::uint32_t v = 0; v < size; ++v) {
                    u32 bits = (v >> shared) << (2u * shared);
                    for (unsigned bit = 0; bit < shared; ++bit) bits |= ((v >> bit) & 1u) << (2u * bit + shift);
                    table[v] = bits;
                }
            };
            spread(swizzleX, w, 0);
            spread(swizzleY, h, 1);
        }
        auto* base = textureStaging.data() + levelOffset[level];
        for (std::uint32_t row = 0; row < h; ++row) {
            const auto* in = rgba[level].data() + static_cast<std::size_t>(row) * w * 4;
            for (std::uint32_t x = 0; x < w; ++x, in += 4) {
                auto* out = base + (swizzled ? static_cast<std::size_t>(swizzleX[x] | swizzleY[row]) * 4
                                             : static_cast<std::size_t>(row) * pitch + x * 4);
                out[0] = in[3];
                out[1] = in[0];
                out[2] = in[1];
                out[3] = in[2];
            }
        }
    }
    std::memcpy(entry.memory, textureStaging.data(), bytes);
    u32 offset = 0;
    rsxAddressToOffset(entry.memory, &offset);
    entry.gcm = white.gcm;
    entry.gcm.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | (swizzled ? GCM_TEXTURE_FORMAT_SWZ : GCM_TEXTURE_FORMAT_LIN);
    entry.gcm.mipmap = static_cast<u8>(levels);
    entry.gcm.width = static_cast<u16>(textureWidth);
    entry.gcm.height = static_cast<u16>(textureHeight);
    entry.gcm.pitch = pitch;
    entry.gcm.offset = offset;
    // GS MMIN (descriptor 0x70): 0 nearest, 1 linear; 2..5 nearest or linear texels with the
    // nearest or two blended levels, in the order of the GL filters of the same names.
    const auto minification = wire[0x70];
    static constexpr u8 kMipFilters[4] = {GCM_TEXTURE_NEAREST_MIPMAP_NEAREST, GCM_TEXTURE_NEAREST_MIPMAP_LINEAR,
        GCM_TEXTURE_LINEAR_MIPMAP_NEAREST, GCM_TEXTURE_LINEAR_MIPMAP_LINEAR};
    entry.minFilter = levels > 1 && minification >= 2 && minification <= 5 ? kMipFilters[minification - 2]
        : (minification == 1 || minification >= 4)                     ? GCM_TEXTURE_LINEAR
                                                                        : GCM_TEXTURE_NEAREST;
    entry.magFilter = wire[0x6f] ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
    entry.wrapS = (wire[0x4c] & 1u) ? GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE;
    entry.wrapT = (wire[0x4c] & 2u) ? GCM_TEXTURE_REPEAT : GCM_TEXTURE_CLAMP_TO_EDGE;
    ++uploadsThisPeriod;
    return true;
}

RsxDevice::Impl::Texture* RsxDevice::Impl::ResolveTexture(const TextureInfo& texture)
{
    const auto* descriptor = texture.descriptor;
    if (!descriptor || !descriptor->authoredRecord || descriptor->authoredRecordSize < 164 || !texture.pixels.Data())
        return nullptr;
    // Same rule as the GXM and Vulkan caches: an unchanged descriptor and storage
    // published read-only by its pack is trusted; anything else (movies, CLUT
    // animation, reloaded packs) is compared by content.
    const auto* pixels = texture.pixels.Data();
    const auto* palette = texture.palette.Data();
    const bool immutable = !texture.pixels.borrowed && texture.pixels.owner && texture.pixels.owner->PublishedReadOnly() &&
        (!palette || (!texture.palette.borrowed && texture.palette.owner && texture.palette.owner->PublishedReadOnly()));
    const TextureKey key{&texture, immutable ? pixels : nullptr, immutable ? palette : nullptr};
    auto& entry = textures[key];
    entry.usedFrame = frameNumber;
    if (entry.memory && entry.validatedFrame == frameNumber) return &entry;
    const bool sameShape = entry.memory && std::memcmp(entry.descriptor.data(), descriptor->authoredRecord, 164) == 0 &&
        entry.pixels == pixels && entry.palette == palette && entry.pixelBytes == texture.pixels.size &&
        entry.paletteBytes == texture.palette.size;
    std::uint64_t hash = 0;
    bool valid = sameShape && immutable && entry.immutable;
    if (!valid) {
        hash = Fnv1a64(pixels, texture.pixels.size, 1469598103934665603ull);
        if (palette) hash = Fnv1a64(palette, texture.palette.size, hash);
        valid = sameShape && hash == entry.contentHash;
    }
    if (!valid && entry.memory && reuploadLogs) {
        // Bring-up: why a texture already in RSX memory is decoded and uploaded again.
        --reuploadLogs;
        int firstByte = -1;
        for (int b = 0; b < 164 && firstByte < 0; ++b)
            if (entry.descriptor[b] != descriptor->authoredRecord[b]) firstByte = b;
        char detail[256];
        std::snprintf(detail, sizeof(detail),
            "texture=%p frame=%llu descriptor_byte=%d pixels_moved=%d palette_moved=%d sizes_changed=%d immutable=%d/%d "
            "hash_changed=%d bytes=%zu",
            static_cast<const void*>(&texture), static_cast<unsigned long long>(frameNumber), firstByte,
            entry.pixels != pixels ? 1 : 0, entry.palette != palette ? 1 : 0,
            entry.pixelBytes != texture.pixels.size || entry.paletteBytes != texture.palette.size ? 1 : 0,
            entry.immutable ? 1 : 0, immutable ? 1 : 0, hash && hash != entry.contentHash ? 1 : 0, texture.pixels.size);
        log("rsx.reupload", detail);
    }
    if (!valid) {
        if (!Upload(texture, entry)) {
            if (entry.memory) {
                rsxFree(entry.memory);
                textureBytes -= entry.bytes;
            }
            textures.erase(key);
            return nullptr;
        }
        std::memcpy(entry.descriptor.data(), descriptor->authoredRecord, 164);
        entry.pixels = pixels;
        entry.palette = palette;
        entry.pixelBytes = texture.pixels.size;
        entry.paletteBytes = texture.palette.size;
        entry.immutable = immutable;
        if (!hash) {
            hash = Fnv1a64(pixels, texture.pixels.size, 1469598103934665603ull);
            if (palette) hash = Fnv1a64(palette, texture.palette.size, hash);
        }
        entry.contentHash = hash;
    }
    entry.validatedFrame = frameNumber;
    return &entry;
}

void RsxDevice::Impl::BindTexture(const Texture& texture, bool interfaceFilter)
{
    rsxLoadTexture(context, textureUnit, &texture.gcm);
    rsxTextureControl(context, textureUnit, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    const u8 minFilter = interfaceFilter ? GCM_TEXTURE_LINEAR : texture.minFilter;
    rsxTextureFilter(context, textureUnit, 0, minFilter, texture.magFilter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(context, textureUnit, texture.wrapS, texture.wrapT, GCM_TEXTURE_CLAMP_TO_EDGE, 0,
        GCM_TEXTURE_ZFUNC_LESS, 0);
}

void RsxDevice::Impl::PrepareResidents(std::vector<ResidentStrip>& residents, const std::vector<std::uint32_t>& missing)
{
    // The builder filled in the strips already resident in this generation; upload the others.
    if (missing.empty()) return;
    constexpr u32 vertexCapacity = kResidentVertexBytes / kResidentStride, indexCapacity = kResidentIndexBytes / 4u;
    std::uint64_t vertices = 0, indices = 0; // an upper bound: a strip drawn twice is counted twice
    for (const auto index : missing) {
        const auto& strip = *residents[index].strip;
        vertices += strip.positions.size();
        indices += strip.nativeTriangleOrder.size();
    }
    // New strips go to memory no strip uses yet, which the frame still on the RSX does not
    // read; only a reset rewrites strips that frame may draw.
    bool reset = false;
    if (residentVertices + vertices > vertexCapacity || residentIndices + indices > indexCapacity) {
        EnsureGpuIdle();
        ++residentGeneration; // the strips the builder found resident are not any more
        residentVertices = residentIndices = 0;
        ++residentResets;
        reset = true;
    }
    // The PPU maps RSX local memory uncached, where a misaligned 8-byte store (which GCC emits
    // for small copies to the 44-byte vertex stride) raises an alignment exception. Each strip
    // is built in cached memory and moved with libc memcpy, as CopyVertices does.
    std::array<float, 48 * 11> stagedVertices;
    std::array<std::uint32_t, 138> stagedIndices;
    const auto prepare = [&](ResidentStrip& r) {
        const auto& strip = *r.strip;
        auto& residency = strip.residency;
        if (residency.generation == residentGeneration && residency.revision == r.revision && residency.indexCount) {
            r.indexOffset = residency.indexOffset; // uploaded for an earlier batch of this frame
            r.indexCount = residency.indexCount;
            return;
        }
        r.indexCount = 0;
        std::array<std::uint8_t, 48> order{};
        std::array<std::uint8_t, 138> local{};
        std::uint32_t count = 0;
        const auto unique = SolidStripTopology(strip, false, order, local, count);
        if (!count || residentVertices + unique > vertexCapacity || residentIndices + count > indexCapacity) return;
        const bool normals = strip.normals.size() == strip.positions.size();
        auto* out = stagedVertices.data();
        for (std::uint32_t k = 0; k < unique; ++k) {
            const auto index = order[k];
            const auto& p = strip.positions[index];
            const auto packed = strip.colors[index];
            const float vertex[11] = {p[0], p[1], p[2], normals ? strip.normals[index][0] : 0.0f,
                normals ? strip.normals[index][1] : 0.0f, normals ? strip.normals[index][2] : 0.0f,
                strip.textureCoordinates[index][0], strip.textureCoordinates[index][1],
                static_cast<float>(packed & 31u) / 16.0f, static_cast<float>((packed >> 5) & 31u) / 16.0f,
                static_cast<float>((packed >> 10) & 31u) / 16.0f};
            std::memcpy(out, vertex, sizeof(vertex));
            out += 11;
        }
        for (std::uint32_t k = 0; k < count; ++k) stagedIndices[k] = residentVertices + local[k];
        std::memcpy(residentMemory + residentVertices * kResidentStride, stagedVertices.data(), unique * kResidentStride);
        std::memcpy(residentMemory + kResidentVertexBytes + residentIndices * 4u, stagedIndices.data(), count * 4u);
        residency.revision = r.revision;
        residency.generation = residentGeneration;
        residency.indexOffset = kResidentVertexBytes + residentIndices * 4u;
        residency.indexCount = count;
        r.indexOffset = residency.indexOffset;
        r.indexCount = count;
        residentVertices += unique;
        residentIndices += count;
        ++residentUploads;
    };
    if (reset)
        for (auto& r : residents) prepare(r);
    else
        for (const auto index : missing) prepare(residents[index]);
}

void RsxDevice::Impl::DrawTestPattern(unsigned byteOffset)
{
    // Four rows of four quads in the middle of the screen. Columns: red, green, blue, white.
    //  row 0: untextured, vertex colour      row 1: test texture x white vertex colour (modulate)
    //  row 2: test texture, decal            row 3: white texture x vertex colour (modulate)
    if (!testTexture.memory) {
        testTexture = white;
        testTexture.memory = static_cast<std::uint8_t*>(rsxMemalign(128, 128));
        if (!testTexture.memory) return;
        std::memset(testTexture.memory, 0, 128);
        const std::uint8_t texels[4][4] = {{255, 255, 0, 0}, {255, 0, 255, 0}, {255, 0, 0, 255}, {255, 255, 255, 255}};
        std::memcpy(testTexture.memory, texels, sizeof(texels)); // A, R, G, B per texel
        u32 offset = 0;
        rsxAddressToOffset(testTexture.memory, &offset);
        testTexture.gcm.offset = offset;
        testTexture.gcm.width = 4;
        testTexture.gcm.height = 1;
        testTexture.minFilter = testTexture.magFilter = GCM_TEXTURE_NEAREST;
        testTexture.wrapS = testTexture.wrapT = GCM_TEXTURE_CLAMP_TO_EDGE;
    }
    if (byteOffset + 4096 > kGeometryBytes) return;
    auto* out = reinterpret_cast<DrawVertex*>(geometry + byteOffset);
    const float colours[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 1, 1}};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) {
            const float x0 = -0.5f + column * 0.25f, y0 = -0.5f + row * 0.25f;
            const float u = (column + 0.5f) / 4.0f;
            const bool vertexColour = row == 0 || row == 3;
            for (int corner = 0; corner < 4; ++corner) {
                auto& v = out[(row * 4 + column) * 4 + corner];
                // Rows 0, 2 and 3 use w = 8 (same screen place): interpolants must not depend on w.
                const float w = row == 1 ? 1.0f : 8.0f;
                v.position[0] = (x0 + ((corner & 1) ? 0.2f : 0.0f)) * w;
                v.position[1] = (y0 + ((corner & 2) ? 0.2f : 0.0f)) * w;
                v.position[2] = 0.5f * w;
                v.position[3] = w;
                v.uvq[0] = u;
                v.uvq[1] = 0.5f;
                v.uvq[2] = 1.0f;
                for (int c = 0; c < 4; ++c) v.color[c] = vertexColour ? colours[column][c] : 1.0f;
            }
        }
    const unsigned indexOffset = byteOffset + 64 * sizeof(DrawVertex);
    auto* index = reinterpret_cast<std::uint32_t*>(geometry + indexOffset);
    for (std::uint32_t quad = 0; quad < 16; ++quad)
        for (const auto corner : {0u, 1u, 2u, 1u, 3u, 2u}) *index++ = quad * 4 + corner;

    rsxInvalidateVertexCache(context);
    rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
    rsxBindVertexArrayAttrib(context, positionAttribute, 0, geometryOffset + byteOffset + offsetof(DrawVertex, position),
        sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(context, texcoordAttribute, 0, geometryOffset + byteOffset + offsetof(DrawVertex, uvq),
        sizeof(DrawVertex), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(context, colorAttribute, 0, geometryOffset + byteOffset + offsetof(DrawVertex, color),
        sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxSetBlendEnable(context, GCM_FALSE);
    rsxSetDepthFunc(context, GCM_ALWAYS);
    rsxSetDepthWriteEnable(context, GCM_FALSE);
    const float scale[4] = {width * 0.5f, height * 0.5f, 1.0f, 0.0f};
    const float offset[4] = {width * 0.5f, height * 0.5f, 0.0f, 0.0f};
    rsxSetViewport(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height), 0.0f, 1.0f, scale, offset);
    rsxSetScissor(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height));
    for (int row = 0; row < 4; ++row) {
        BindTexture(row == 1 || row == 2 ? testTexture : white, false);
        const float mode[4] = {row == 2 ? 1.0f : 0.0f, 0.0f, row == 0 ? 1.0f : 0.0f, 0.0f};
        rsxSetVertexProgramParameter(context, vertexProgram, modeConstant, mode);
        rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, geometryOffset + indexOffset + row * 24u * 4u, 24,
            GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
    }
}

// Bring-up (screenshot frames): textures that came out near-black in RSX memory, with
// what the engine handed over for them; the first few are written to BMP files.
void RsxDevice::Impl::WriteScreenshot()
{
    // The buffer flipped last; the GPU has finished with it (the frame fence was waited).
    const unsigned shown = (currentBuffer + kBufferCount - 1) % kBufferCount;
    // One bulk copy out of RSX local memory: the PPU reads it uncached, and byte-wise reads
    // of a 1280x720 buffer took ~35 s, long enough for queued game frames to exhaust memory.
    std::vector<std::uint8_t> copy(static_cast<std::size_t>(colorPitch) * height);
    std::memcpy(copy.data(), color[shown], copy.size());
    const auto* pixels = copy.data();
    const unsigned rowBytes = (width * 3 + 3) & ~3u;
    const std::uint32_t imageBytes = rowBytes * height, fileBytes = 54 + imageBytes;
    std::uint8_t header[54]{};
    const auto put32 = [&](unsigned at, std::uint32_t value) {
        for (int i = 0; i < 4; ++i) header[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
    };
    header[0] = 'B';
    header[1] = 'M';
    put32(2, fileBytes);
    put32(10, 54);
    put32(14, 40);
    put32(18, width);
    put32(22, height);
    header[26] = 1;
    header[28] = 24;
    put32(34, imageBytes);
    std::FILE* file = std::fopen(screenshotPath.c_str(), "wb");
    if (!file) {
        log("rsx.screenshot", "cannot create the file");
        return;
    }
    std::fwrite(header, 1, sizeof(header), file);
    std::vector<std::uint8_t> row(rowBytes, 0);
    for (unsigned y = height; y-- > 0;) {
        const auto* in = pixels + static_cast<std::size_t>(y) * colorPitch; // A, R, G, B per texel
        for (unsigned x = 0; x < width; ++x) {
            row[x * 3 + 0] = in[x * 4 + 3];
            row[x * 3 + 1] = in[x * 4 + 2];
            row[x * 3 + 2] = in[x * 4 + 1];
        }
        std::fwrite(row.data(), 1, row.size(), file);
    }
    std::fclose(file);
    log("rsx.screenshot", screenshotPath.c_str());
}

void RsxDevice::Impl::Render(EcstasyFrame& frame)
{
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    ++frameNumber;

    HP2_STAGE_DETAIL(1001);
    // A/B tests: rsx_debug.txt is read again every 300 frames (S still only at start-up).
    if (frameNumber % 300 == 0 && !shotStage) {
        std::string text;
        if (std::FILE* file = std::fopen("/dev_hdd0/game/NFHP30001/USRDIR/rsx_debug.txt", "r")) {
            char line[32]{};
            if (std::fgets(line, sizeof(line), file)) text = line;
            std::fclose(file);
        }
        if (text != debugFlags) {
            debugFlags = text;
            materializeOrder.store(debugFlags.find('M') != std::string::npos, std::memory_order_relaxed);
            ApplyBoundsMode();
            const bool linear = debugFlags.find('P') != std::string::npos;
            if (linear != linearTextures) {
                linearTextures = linear;
                DropTextures();
            }
            char detail[64];
            std::snprintf(detail, sizeof(detail), "frame=%llu flags=%s", static_cast<unsigned long long>(frameNumber),
                debugFlags.c_str());
            log("rsx.debug_flags", detail);
        }
    }
    DrawListOptions options;
    options.width = width;
    options.height = height;
    // The host reports this size to the engine, so target 0 is laid out in it: logical
    // and output pixels are the same (the PC host does the same with its canvas).
    options.logicalWidth = width;
    options.logicalHeight = height;
    for (const auto& draw : frame.Commands())
        for (const auto* target : {draw.target, draw.sampledTarget})
            if (target && target->id >= 7 && target->id <= 14 && !options.targetSize[target->id][0] &&
                EnsureOffscreen(target->id, target->width, target->height))
                options.targetSize[target->id] = {offscreen[target->id].width, offscreen[target->id].height};
    options.residentSolidStrips = debugFlags.find('R') == std::string::npos; // R: CPU path (bring-up)
    options.residentGeneration = residentGeneration;
    options.unsharedResidentState = debugFlags.find('H') != std::string::npos; // H: A/B, no shared transforms/lighting
    options.textureLod = true;
    if (!builderConfigured) {
        builder.KeepPartsSeparate(true);
        builderConfigured = true;
    }
    builder.Build(frame, options);
    HP2_STAGE_DETAIL(1002);
    const auto built = Clock::now();

    // The geometry buffer, residents and texture memory are single-buffered: see EnsureGpuIdle.
    gpuIdle = false;
    if (Debug('W')) EnsureGpuIdle(); // A/B: wait for the GPU before retirement (old order)
    HP2_STAGE_DETAIL(1004);
    PrepareResidents(builder.Residents(), builder.MissingResidents());
    HP2_PROFILE_SWITCH(hp2::kProfileUpload);
    if (!ucodeLogged && fragmentUcode && std::memcmp(fragmentUcode, fragmentCopy.data(), fragmentBytes) != 0) {
        ucodeLogged = true;
        char detail[96];
        std::snprintf(detail, sizeof(detail), "frame=%llu fragment ucode overwritten",
            static_cast<unsigned long long>(frameNumber));
        log("rsx.corrupt", detail);
    }
    if (shotStage == 2) {
        EnsureGpuIdle();
        WriteScreenshot();
        screenshotPath.clear();
        debugFlags = savedFlags;
        shotStage = 0;
    }
    const bool logColours = shotStage == 1 && !firstFlip; // bring-up: per-kind audit of the shown frame
    if (logColours) {
        savedFlags = debugFlags;
        debugFlags = shotFlags;
        shotStage = 2;
        log("rsx.shot_flags", debugFlags.c_str());
    }
    struct KindTally {
        unsigned drawn{}, indices{}, missingTexture{}, blended{}, untextured{}, depthTested{}, alphaTested{}, lastBlend{},
            lastTfx{};
        float colour[4]{};
        unsigned vertices{}, inside{}, negativeW{}, zOutside{}, nonFinite{};
        double colourSum[4]{}, qSum{}, texelSum[4]{};
        unsigned texelCount{};
        float minQ{1e30f}, maxQ{-1e30f};
        float minW{1e30f}, maxW{-1e30f}, minZ{1e30f}, maxZ{-1e30f}, depthRange[2]{}, viewport[4]{};
        int scissor[4]{};
    };
    KindTally kindTally[32];

    // The two halves of the frame stay in the builder; they are copied straight into
    // RSX memory below. Bring-up code reads single vertices through these helpers.
    const auto vertexCount = builder.VertexCount();
    const auto indexCount = builder.IndexCount();
    const auto vertexAt = [&](std::uint32_t position) -> const DrawVertex& { return builder.Vertex(builder.Index(position)); };
    const auto& batches = builder.Batches();
    const std::size_t vertexBytes = vertexCount * sizeof(DrawVertex);
    const std::size_t indexStart = AlignUp(static_cast<unsigned>(vertexBytes), 128);
    // Fog palettes (256x1 A8R8G8B8 textures) follow the indices, one per distinct palette.
    std::vector<std::pair<const std::array<std::uint32_t, 256>*, u32>> palettes;
    for (const auto& batch : batches)
        if (batch.depthPalette &&
            std::none_of(palettes.begin(), palettes.end(), [&](const auto& p) { return p.first == batch.depthPalette; }))
            palettes.emplace_back(batch.depthPalette, 0u);
    const std::size_t paletteStart = AlignUp(static_cast<unsigned>(indexStart + indexCount * sizeof(std::uint32_t)), 128);
    const bool fits = paletteStart + palettes.size() * 1024u <= kGeometryBytes;
    // The palettes live in the frame: convert them now. Vertices and indices belong to the
    // builder and are copied after the frame is retired (they overlap the game's next frame).
    std::vector<std::array<std::uint8_t, 1024>> stagedPalettes(fits ? palettes.size() : 0);
    const bool copyEarly = Debug('C'); // A/B: copy geometry before retirement (old order)
    if (fits) {
        for (std::size_t p = 0; p < palettes.size(); ++p) {
            auto& staged = stagedPalettes[p]; // cached: RSX memory is written only by memcpy
            auto* out = staged.data();
            for (const auto colour : *palettes[p].first) { // engine RGBA (alpha 128 = 1.0) to A, R, G, B
                *out++ = static_cast<std::uint8_t>(colour >> 24);
                *out++ = static_cast<std::uint8_t>(colour);
                *out++ = static_cast<std::uint8_t>(colour >> 8);
                *out++ = static_cast<std::uint8_t>(colour >> 16);
            }
            palettes[p].second = geometryOffset + static_cast<u32>(paletteStart + p * 1024u);
        }
    } else {
        ++overflow;
    }

    const auto copyGeometry = [&] {
        builder.CopyVertices(geometry);
        builder.CopyIndices(reinterpret_cast<std::uint32_t*>(geometry + indexStart));
        for (std::size_t p = 0; p < stagedPalettes.size(); ++p)
            std::memcpy(geometry + paletteStart + p * 1024u, stagedPalettes[p].data(), 1024u);
    };
    if (fits && copyEarly) {
        EnsureGpuIdle();
        copyGeometry();
    }

    // Resolve every texture while the frame still lends its bytes.
    HP2_PROFILE_SWITCH(hp2::kProfileTextures);
    std::vector<Texture*> batchTextures(batches.size(), nullptr);
    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i)
            if (batches[i].sampledTarget < 0 && batches[i].texture && !batches[i].untextured)
            {
                HP2_STAGE_DETAIL(200000 + static_cast<int>(i));
                batchTextures[i] = ResolveTexture(*batches[i].texture);
            }
    HP2_STAGE_DETAIL(1005);
    HP2_PROFILE_SWITCH(hp2::kProfileCommands);
    frame.MarkSubmitted();
    frame.Complete();
    const auto uploaded = Clock::now(); // retirement: upload_ms is what the game thread waits for
    SignalRetired(); // the game thread may continue; nothing below reads the frame
    EnsureGpuIdle();
    if (timingPending) ReadGpuTiming(); // the previous frame is finished on the GPU
    timingFrame = frameNumber % kTimingInterval == 0;
    timingCount = 0;
    HP2_STAGE_DETAIL(1003);
    RewindCommandBuffer();
    HP2_PROFILE_SWITCH(hp2::kProfileUpload);
    if (fits && !copyEarly) copyGeometry(); // before any command: a full command buffer is flushed
    HP2_PROFILE_SWITCH(hp2::kProfileCommands);

    // Frame state.
    SetRenderTarget(currentBuffer);
    rsxSetColorMask(context, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
    rsxSetColorMaskMrt(context, 0);
    rsxSetShadeModel(context, GCM_SHADE_MODEL_SMOOTH);
    rsxSetFrontFace(context, GCM_FRONTFACE_CCW);
    rsxSetCullFaceEnable(context, GCM_FALSE);
    rsxSetDepthTestEnable(context, GCM_TRUE);
    rsxSetZMinMaxControl(context, GCM_FALSE, GCM_TRUE, GCM_FALSE);
    for (u8 i = 0; i < 8; ++i) rsxSetViewportClip(context, i, static_cast<u16>(width), static_cast<u16>(height));
    rsxSetUserClipPlaneControl(context, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
        GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
        GCM_USER_CLIP_PLANE_DISABLE);
    rsxSetScissor(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height));
    // Clear colour to black with alpha 1 (the Vulkan and GXM clear) and depth to far.
    rsxSetClearColor(context, 0xff000000u);
    rsxSetClearDepthStencil(context, 0xffffff00u);
    Stamp(kCostStart);
    rsxClearSurface(context, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A | GCM_CLEAR_S | GCM_CLEAR_Z);
    Stamp(kCostClear);

    if (fits && !batches.empty()) {
        rsxInvalidateVertexCache(context);
        rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
        rsxBindVertexArrayAttrib(context, positionAttribute, 0, geometryOffset + offsetof(DrawVertex, position),
            sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(context, texcoordAttribute, 0, geometryOffset + offsetof(DrawVertex, uvq),
            sizeof(DrawVertex), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(context, colorAttribute, 0, geometryOffset + offsetof(DrawVertex, color),
            sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        // Unused by draw-list vertices; bound inside the same buffer so every fetch is valid.
        rsxBindVertexArrayAttrib(context, normalAttribute, 0, geometryOffset + offsetof(DrawVertex, position),
            sizeof(DrawVertex), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxLoadVertexProgram(context, vertexProgram, vertexUcode);
        static const float kNotResident[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kResident], kNotResident);
        rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kReflect], kNotResident);
        std::array<float, 4> residentReflect{}, residentFlag{};
        bool residentMode = false, overlayOffset = false;
        rsxSetPolygonOffsetFillEnable(context, GCM_FALSE);
        bool residentMatrixValid = false, residentLightValid = false;
        std::array<float, 20> residentMatrix{};
        EcstasyGpuLighting residentLight;
        const auto useResident = [&](bool resident) {
            if (resident == residentMode) return;
            residentMode = resident;
            if (resident) {
                const u32 base = residentOffset;
                rsxBindVertexArrayAttrib(context, positionAttribute, 0, base, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, normalAttribute, 0, base + 12, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, texcoordAttribute, 0, base + 24, kResidentStride, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, colorAttribute, 0, base + 32, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            } else {
                rsxBindVertexArrayAttrib(context, positionAttribute, 0, geometryOffset + offsetof(DrawVertex, position),
                    sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, normalAttribute, 0, geometryOffset + offsetof(DrawVertex, position),
                    sizeof(DrawVertex), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, texcoordAttribute, 0, geometryOffset + offsetof(DrawVertex, uvq),
                    sizeof(DrawVertex), 3, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxBindVertexArrayAttrib(context, colorAttribute, 0, geometryOffset + offsetof(DrawVertex, color),
                    sizeof(DrawVertex), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kResident], kNotResident);
                residentFlag = {};
            }
        };
        const auto& residents = builder.Residents();
        const auto& residentTransforms = builder.ResidentTransforms();
        const auto& residentLightings = builder.ResidentLightings();
        // The transform and lighting last loaded: the strips of one model share theirs.
        std::uint32_t loadedTransform = 0, loadedLighting = 0;
        const auto setResidentConstants = [&](const ResidentStrip& strip) {
            const std::array<float, 4> flag{{1.0f, strip.alphaScale, strip.scroll[0], strip.scroll[1]}};
            if (flag != residentFlag) {
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kResident], flag.data());
                residentFlag = flag;
            }
            const std::array<float, 4> reflect{{strip.reflection ? 1.0f : 0.0f, strip.reflectionColour ? 1.0f : 0.0f,
                strip.reflectionAlphaScale, 0.0f}};
            if (reflect != residentReflect) {
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kReflect], reflect.data());
                residentReflect = reflect;
            }
            if (!residentMatrixValid || strip.transform != loadedTransform) {
                const auto& transform = residentTransforms[strip.transform];
                std::array<float, 20> matrix{};
                std::copy(transform.modelToClip.begin(), transform.modelToClip.end(), matrix.begin());
                std::copy(transform.unit.begin(), transform.unit.end(), matrix.begin() + 16);
                if (!residentMatrixValid || matrix != residentMatrix) {
                    for (int c = 0; c < 4; ++c)
                        rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kColumn0 + c], matrix.data() + c * 4);
                    rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kUnit], matrix.data() + 16);
                    residentMatrix = matrix;
                }
                residentMatrixValid = true;
                loadedTransform = strip.transform;
            }
            if (residentLightValid && strip.lighting == loadedLighting) return;
            loadedLighting = strip.lighting;
            const auto& l = residentLightings[strip.lighting];
            if (residentLightValid && std::memcmp(&l, &residentLight, sizeof(l)) == 0) return;
            const float light[4] = {l.lit ? 1.0f : 0.0f, l.alphaLit ? 1.0f : 0.0f, l.colourScale, l.alphaSpecularScale};
            const float shine[4] = {l.exponent, l.amplitude, l.alphaExponent, l.alphaAmplitude};
            const float shine2[4] = {l.minimumBase, l.litSpecular ? 1.0f : 0.0f, l.alphaSpecular ? 1.0f : 0.0f, l.alphaBase};
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kLight], light);
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kAmbient], l.ambient.data());
            for (int k = 0; k < 3; ++k) {
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kDiffuse0 + k], l.diffuse[k].data());
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kDirection0 + k], l.direction[k].data());
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kSpecular0 + k], l.specular[k].data());
            }
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kEye], l.eye.data());
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kShine], shine);
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kShine2], shine2);
            for (int k = 0; k < 3; ++k)
                rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kEnvironment0 + k], l.environment[k].data());
            const float environmentAlpha[4] = {l.environmentAlphaBase, l.environmentAlphaScale, 0.0f, 0.0f};
            rsxSetVertexProgramParameter(context, vertexProgram, residentConstants[kEnvironmentAlpha], environmentAlpha);
            std::memcpy(&residentLight, &l, sizeof(l));
            residentLightValid = true;
        };
        rsxLoadFragmentProgramLocation(context, fragmentProgram, fragmentOffset, GCM_LOCATION_RSX);
        bool fogProgramLoaded = false;

        lastBatches.assign(batches.size(), BatchRecord{});
        bool afterSkippedSample = false;
        *gcmGetLabelAddress(kBatchLabel) = 0;
        // Targets are drawn so that every image is complete before it is sampled: the six
        // environment faces, the environment image built from them, the mirror, the screen.
        // Batch order inside each target is the frame's order.
        std::array<bool, 15> targetUsed{};
        for (const auto& batch : batches) targetUsed[static_cast<std::size_t>(batch.target)] = true;
        bool offscreenDrawn = false;
        for (const int pass : {8, 9, 10, 11, 12, 13, 14, 7, 0}) {
          u32 passWidth = width, passHeight = height;
          if (pass) {
            auto& target = offscreen[static_cast<std::size_t>(pass)];
            if (!targetUsed[static_cast<std::size_t>(pass)] || !target.color) continue;
            BindSurface(target.colorOffset, target.pitch, target.depthOffset, target.pitch, target.width, target.height);
            passWidth = target.width;
            passHeight = target.height;
            offscreenDrawn = true;
          } else if (offscreenDrawn) {
            SetRenderTarget(currentBuffer);
          }
          if (pass || offscreenDrawn) {
            for (u8 v = 0; v < 8; ++v) rsxSetViewportClip(context, v, static_cast<u16>(passWidth), static_cast<u16>(passHeight));
            rsxSetScissor(context, 0, 0, static_cast<u16>(passWidth), static_cast<u16>(passHeight));
          }
          if (pass) {
            // The environment image keeps blending face patches into its previous content.
            auto& target = offscreen[static_cast<std::size_t>(pass)];
            rsxSetColorMask(context, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
            rsxSetDepthWriteEnable(context, GCM_TRUE);
            rsxSetClearColor(context, 0xff000000u);
            rsxSetClearDepthStencil(context, 0xffffff00u);
            const bool keepColour = pass == 14 && target.initialized;
            rsxClearSurface(context, (keepColour ? 0u : (GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A)) |
                GCM_CLEAR_S | GCM_CLEAR_Z);
            target.initialized = true;
            Stamp(static_cast<u16>(pass * 128 + kCostPassSetup));
          }
          const u32 surfaceWidth = passWidth, surfaceHeight = passHeight;
          // State already in the command stream for this pass: each piece is emitted only
          // when it changes (about 2,800 batches a frame in a race, mostly sharing state).
          struct BlendKey {
              bool enabled;
              u16 source, destination, equation;
              u32 colour;
              bool operator==(const BlendKey& o) const noexcept
              {
                  return enabled == o.enabled && source == o.source && destination == o.destination &&
                      equation == o.equation && colour == o.colour;
              }
          };
          bool stateValid = false;
          BlendKey boundBlend{};
          u32 boundDepthFunc = 0;
          bool boundDepthWrite = false;
          std::array<float, 6> boundViewport{};
          std::array<int, 4> boundScissor{};
          const Texture* boundTexture = nullptr;
          bool boundInterface = false;
          std::array<float, 4> boundMode{{-1.0f, -1.0f, -1.0f, -1.0f}}; // never a real mode
          std::array<float, 4> boundLod{{-1.0f, -1.0f, -1.0f, -1.0f}};
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto& batch = batches[i];
            if (batch.target != pass) continue;
            if (batch.resident >= 0 && !residents[static_cast<std::size_t>(batch.resident)].indexCount) continue;
            HP2_STAGE_DETAIL(300000 + static_cast<int>(i));
            Texture* sampledImage = nullptr;
            if (batch.sampledTarget >= 0) {
                const auto source = static_cast<std::size_t>(batch.sampledTarget);
                if (batch.sampledTarget < 7 || batch.sampledTarget == pass || !offscreen[source].initialized) {
                    ++skippedSamples;
                    afterSkippedSample = batch.target == 0;
                    continue;
                }
                sampledImage = &offscreen[source].texture;
            }
            if (afterSkippedSample && Debug('s')) {
                afterSkippedSample = false;
                continue;
            }
            afterSkippedSample = false;
            if (Debug('1') && batch.sourceKind != 1) continue; // bring-up: solid strips only
            if (batch.depthPalette && (Debug('f') || pass != 0)) continue; // fog reads the screen depth only
            Texture* texture = sampledImage ? sampledImage : batchTextures[i];
            if (batch.texture && !batch.untextured && !texture) {
                ++missingTextures;
                if (logColours) ++kindTally[batch.sourceKind & 31].missingTexture;
                continue;
            }
            BlendState blend;
            if (batch.showcaseEnvironmentBlend) {
                blend.enabled = true;
                blend.source = blend.destination = BlendFactor::One;
                blend.operation = BlendOperation::Add;
            } else if (!ReduceGsBlend(batch.blend, blend)) {
                ++skippedBlends;
                continue;
            }
            const int x0 = std::max(0, batch.scissor[0]), y0 = std::max(0, batch.scissor[1]);
            const int x1 = std::min<int>(static_cast<int>(surfaceWidth), batch.scissor[0] + batch.scissor[2]);
            const int y1 = std::min<int>(static_cast<int>(surfaceHeight), batch.scissor[1] + batch.scissor[3]);
            if (x1 <= x0 || y1 <= y0 || !batch.indexCount) continue;

            if (Debug('b')) blend.enabled = false;
            BlendKey blendKey{blend.enabled, 0, 0, 0, 0};
            if (blend.enabled) {
                blendKey.source = GcmFactor(blend.source, blend.factor);
                blendKey.destination = GcmFactor(blend.destination, blend.factor);
                blendKey.equation = blend.operation == BlendOperation::Add ? GCM_FUNC_ADD
                    : blend.operation == BlendOperation::Subtract           ? GCM_FUNC_SUBTRACT
                                                                            : GCM_FUNC_REVERSE_SUBTRACT;
                if (blend.factor == BlendAlphaSource::Constant) {
                    const float constant = std::min(std::max(batch.blendConstant, 0.0f), 1.0f);
                    blendKey.colour = (static_cast<u32>(constant * 255.0f + 0.5f) << 24) | 1u; // bit 0: set
                }
            }
            if (!stateValid || !(blendKey == boundBlend)) {
                rsxSetBlendEnable(context, blend.enabled ? GCM_TRUE : GCM_FALSE);
                if (blend.enabled) {
                    rsxSetBlendFunc(context, blendKey.source, blendKey.destination, GCM_ONE, GCM_ZERO);
                    rsxSetBlendEquation(context, blendKey.equation, GCM_FUNC_ADD);
                    if (blendKey.colour) rsxSetBlendColor(context, blendKey.colour & 0xff000000u, 0);
                }
                boundBlend = blendKey;
            }
            const u32 depthFunc = batch.depthTest && !Debug('d') ? GCM_LEQUAL : GCM_ALWAYS;
            if (!stateValid || depthFunc != boundDepthFunc) {
                rsxSetDepthFunc(context, depthFunc);
                boundDepthFunc = depthFunc;
            }
            if (!stateValid || batch.depthWrite != boundDepthWrite) {
                rsxSetDepthWriteEnable(context, batch.depthWrite ? GCM_TRUE : GCM_FALSE);
                boundDepthWrite = batch.depthWrite;
            }

            // Viewport: the draw list is in clip space with y down and z in [0,1] (the
            // Vulkan convention); the GCM transform is window = offset + scale * ndc.
            const float vw = batch.viewport[2] * 0.5f, vh = batch.viewport[3] * 0.5f;
            const float scale[4] = {vw, vh, batch.depthRange[1] - batch.depthRange[0], 0.0f};
            const float offset[4] = {batch.viewport[0] + vw, batch.viewport[1] + vh, batch.depthRange[0], 0.0f};
            const std::array<float, 6> viewportKey{{scale[0], scale[1], scale[2], offset[0], offset[1], offset[2]}};
            if (!stateValid || viewportKey != boundViewport) {
                rsxSetViewport(context, 0, 0, static_cast<u16>(surfaceWidth), static_cast<u16>(surfaceHeight), 0.0f, 1.0f,
                    scale, offset);
                boundViewport = viewportKey;
            }
            const std::array<int, 4> scissorKey{{x0, y0, x1 - x0, y1 - y0}};
            if (!stateValid || scissorKey != boundScissor) {
                rsxSetScissor(context, static_cast<u16>(x0), static_cast<u16>(y0), static_cast<u16>(x1 - x0),
                    static_cast<u16>(y1 - y0));
                boundScissor = scissorKey;
            }
            stateValid = true;

            if (batch.depthPalette) {
                // The depth written so far must be in memory before it is sampled.
                rsxSetWaitForIdle(context);
                rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
                if (!fogProgramLoaded) {
                    rsxLoadFragmentProgramLocation(context, fogProgram, fogOffset, GCM_LOCATION_RSX);
                    fogProgramLoaded = true;
                }
                gcmTexture palette = white.gcm;
                palette.width = 256;
                palette.height = 1;
                palette.pitch = 1024;
                palette.offset = std::find_if(palettes.begin(), palettes.end(),
                    [&](const auto& p) { return p.first == batch.depthPalette; })->second;
                for (const auto& unit : {std::make_pair(fogDepthUnit, &depthTexture), std::make_pair(fogPaletteUnit, &palette)}) {
                    rsxLoadTexture(context, unit.first, unit.second);
                    rsxTextureControl(context, unit.first, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
                    rsxTextureFilter(context, unit.first, 0, GCM_TEXTURE_NEAREST, GCM_TEXTURE_NEAREST,
                        GCM_TEXTURE_CONVOLUTION_QUINCUNX);
                    rsxTextureWrapMode(context, unit.first, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE,
                        GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
                }
                useResident(false);
                const float fogMode[4] = {batch.depthScale, 0.0f, 0.0f, 0.0f};
                rsxSetVertexProgramParameter(context, vertexProgram, modeConstant, fogMode);
                rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES,
                    geometryOffset + static_cast<u32>(indexStart) + batch.firstIndex * 4u, batch.indexCount,
                    GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
                Stamp(static_cast<u16>(pass * 128 + kCostFog));
                if (Debug('L') || i % kBatchLabelStride == 0) rsxSetWriteBackendLabel(context, kBatchLabel, static_cast<u32>(i));
                if (logColours) ++kindTally[batch.sourceKind & 31].drawn;
                boundTexture = nullptr; // the fog units may share the main texture unit
                boundMode = {{-1.0f, -1.0f, -1.0f, -1.0f}};
                continue;
            }
            if (fogProgramLoaded) {
                rsxLoadFragmentProgramLocation(context, fragmentProgram, fragmentOffset, GCM_LOCATION_RSX);
                fogProgramLoaded = false;
            }
            const Texture* bind = texture && !Debug('w') ? texture : &white;
            const bool interfaceFilter = batch.minification < 0;
            if (bind != boundTexture || interfaceFilter != boundInterface) {
                BindTexture(*bind, interfaceFilter);
                boundTexture = bind;
                boundInterface = interfaceFilter;
            }
            const bool untextured = batch.untextured || !texture;
            const std::array<float, 4> mode{{Debug('T') ? 1.0f : static_cast<float>(batch.textureFunction), // T: decal
                Debug('a') ? 0.0f : static_cast<float>(batch.alphaTest),
                untextured || Debug('u') ? 1.0f : 0.0f,
                Debug('W') ? 3.0f : Debug('C') ? 2.0f : batch.showcaseEnvironmentBlend ? 1.0f : 0.0f}};
            if (mode != boundMode) {
                rsxSetVertexProgramParameter(context, vertexProgram, modeConstant, mode.data());
                boundMode = mode;
            }
            // The GS level of detail, (log2(1/|Q|) << L) + K: Q = T / w with a Q scale T (3D
            // views), so L*log2|w| - L*log2|T| + K; else the texture q. 0 for UI: level 0, magnified.
            std::array<float, 4> lod{};
            if (batch.lodScale > 0.0f && batch.textureQScale != 0.0f) {
                const float log2Scale = static_cast<float>(std::log(std::fabs(batch.textureQScale)) * 1.4426950408889634);
                lod = {{batch.lodScale, 0.0f, batch.lodK - batch.lodScale * log2Scale, 0.0f}};
            } else if (batch.lodScale > 0.0f) {
                lod = {{0.0f, -batch.lodScale, batch.lodK, 0.0f}};
            }
            if (lod != boundLod) {
                rsxSetVertexProgramParameter(context, vertexProgram, lodConstant, lod.data());
                boundLod = lod;
            }
            useResident(batch.resident >= 0);
            if (batch.resident >= 0) setResidentConstants(residents[static_cast<std::size_t>(batch.resident)]);
            // CPU-built passes drawn over resident geometry without writing depth (car
            // reflections, specular, decals) test against depth the vertex program computed;
            // a small offset keeps their equal-depth test from failing on rounding.
            const bool overlay = batch.resident < 0 && batch.depthTest && !batch.depthWrite &&
                (batch.sourceKind == 1 || batch.sourceKind == 8 || batch.sourceKind == 10);
            if (overlay != overlayOffset) {
                overlayOffset = overlay;
                rsxSetPolygonOffsetFillEnable(context, overlay ? GCM_TRUE : GCM_FALSE);
                if (overlay) rsxSetPolygonOffset(context, -0.25f, -32.0f);
            }
            {
                const auto& bound = texture ? *texture : white;
                auto& record = lastBatches[i];
                record.width = bound.gcm.width;
                record.height = bound.gcm.height;
                record.pitch = bound.gcm.pitch;
                record.wrapS = bound.wrapS;
                record.wrapT = bound.wrapT;
                record.count = batch.indexCount;
                record.first = batch.firstIndex;
                record.lines = batch.lines;
                record.untextured = untextured;
                record.drawn = 1;
                record.blendOn = blend.enabled;
                record.blendSrc = blend.enabled ? GcmFactor(blend.source, blend.factor) : 0;
                record.blendDst = blend.enabled ? GcmFactor(blend.destination, blend.factor) : 0;
                record.blendEq = static_cast<unsigned>(blend.operation);
                record.blendSource = static_cast<unsigned>(blend.factor);
                record.blendConstant = batch.blendConstant;
                record.depthTest = batch.depthTest;
                record.depthWrite = batch.depthWrite;
                record.tfx = batch.textureFunction;
                if (logColours) {
                    auto& tally = kindTally[batch.sourceKind & 31];
                    ++tally.drawn;
                    tally.indices += batch.indexCount;
                    tally.blended += blend.enabled ? 1u : 0u;
                    tally.untextured += untextured ? 1u : 0u;
                    tally.depthTested += batch.depthTest ? 1u : 0u;
                    tally.alphaTested += batch.alphaTest ? 1u : 0u;
                    tally.lastBlend = batch.blend;
                    tally.lastTfx = batch.textureFunction;
                    if (batch.resident < 0) {
                        const auto& v = vertexAt(batch.firstIndex);
                        for (int c = 0; c < 4; ++c) tally.colour[c] = v.color[c];
                    }
                    for (std::uint32_t k = 0; batch.resident < 0 && k < batch.indexCount; ++k) {
                        const auto& vertex = vertexAt(batch.firstIndex + k);
                        const auto& p = vertex.position;
                        ++tally.vertices;
                        bool finite = std::isfinite(vertex.uvq[0]) && std::isfinite(vertex.uvq[1]) && std::isfinite(vertex.uvq[2]);
                        for (int c = 0; c < 4; ++c) {
                            finite = finite && std::isfinite(vertex.color[c]) && std::isfinite(p[c]);
                            tally.colourSum[c] += vertex.color[c];
                        }
                        tally.nonFinite += finite ? 0u : 1u;
                        tally.qSum += vertex.uvq[2];
                        tally.minQ = std::min(tally.minQ, vertex.uvq[2]);
                        tally.maxQ = std::max(tally.maxQ, vertex.uvq[2]);
                        tally.minW = std::min(tally.minW, p[3]);
                        tally.maxW = std::max(tally.maxW, p[3]);
                        if (p[3] <= 0.0f) {
                            ++tally.negativeW;
                            continue;
                        }
                        const float z = p[2] / p[3];
                        tally.minZ = std::min(tally.minZ, z);
                        tally.maxZ = std::max(tally.maxZ, z);
                        if (z < 0.0f || z > 1.0f) ++tally.zOutside;
                        if (std::fabs(p[0]) <= p[3] && std::fabs(p[1]) <= p[3]) ++tally.inside;
                    }
                    for (int c = 0; c < 2; ++c) tally.depthRange[c] = batch.depthRange[c];
                    for (int c = 0; c < 4; ++c) {
                        tally.viewport[c] = batch.viewport[c];
                        tally.scissor[c] = batch.scissor[c];
                    }
                }
                record.alphaTest = batch.alphaTest;
                for (int k = 0; k < 3; ++k) {
                    record.scale[k] = scale[k];
                    record.offset3[k] = offset[k];
                }
                record.offset = bound.gcm.offset;
                record.minFilter = bound.minFilter;
                record.vertices = static_cast<unsigned>(vertexCount);
                record.minIndex = ~0u;
                for (u32 k = 0; Debug('r') && batch.resident < 0 && k < batch.indexCount; ++k) {
                    const auto value = builder.Index(batch.firstIndex + k);
                    record.minIndex = std::min(record.minIndex, value);
                    record.maxIndex = std::max(record.maxIndex, value);
                    if (value < vertexCount) {
                        const auto& v = builder.Vertex(value);
                        for (int c = 0; c < 3; ++c) record.maxXyz = std::max(record.maxXyz, std::fabs(v.position[c]));
                        record.minW = k ? std::min(record.minW, v.position[3]) : v.position[3];
                        record.maxW = k ? std::max(record.maxW, v.position[3]) : v.position[3];
                    }
                }
                for (int k = 0; k < 4; ++k) {
                    record.viewport[k] = static_cast<int>(batch.viewport[k]);
                    record.scissor[k] = batch.scissor[k];
                }
            }
            if (Debug('x')) {
            } else if (batch.resident >= 0) {
                ++residentDrawn;
                const auto& resident = residents[static_cast<std::size_t>(batch.resident)];
                if (context->current == afterResidentDraw && resident.indexOffset == residentDrawEnd) ++residentMergeable;
                rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, residentOffset + resident.indexOffset, resident.indexCount,
                    GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
                afterResidentDraw = context->current;
                residentDrawEnd = resident.indexOffset + resident.indexCount * 4u;
            } else {
                rsxDrawIndexArray(context, batch.lines ? GCM_TYPE_LINES : GCM_TYPE_TRIANGLES,
                    geometryOffset + static_cast<u32>(indexStart) + batch.firstIndex * 4u, batch.indexCount,
                    GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
            }
            Stamp(static_cast<u16>(pass * 128 + (batch.sourceKind & 31) + (blend.enabled ? 32 : 0)));
            if (Debug('L') || i % kBatchLabelStride == 0) rsxSetWriteBackendLabel(context, kBatchLabel, static_cast<u32>(i));
        }
          if (pass) { // later passes sample this image
            rsxSetWaitForIdle(context);
            rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
          }
          Stamp(static_cast<u16>(pass * 128 + kCostPassEnd));
        }
        if (logColours) // bring-up: what each draw kind contributed to the screenshot frame
            for (unsigned kind = 0; kind < 32; ++kind) {
                const auto& t = kindTally[kind];
                if (!t.drawn && !t.missingTexture) continue;
                char line[300];
                std::snprintf(line, sizeof(line),
                    "kind=%u drawn=%u indices=%u missing_texture=%u blended=%u untextured=%u depth=%u alpha_test=%u "
                    "last_blend=%08x last_tfx=%u colour=%.2f,%.2f,%.2f,%.2f",
                    kind, t.drawn, t.indices, t.missingTexture, t.blended, t.untextured, t.depthTested, t.alphaTested,
                    t.lastBlend, t.lastTfx, t.colour[0], t.colour[1], t.colour[2], t.colour[3]);
                log("rsx.kinds", line);
                std::snprintf(line, sizeof(line),
                    "kind=%u vertices=%u inside_xy=%u negative_w=%u z_outside=%u w=%.3g..%.3g z=%.3g..%.3g depth_range=%.3f..%.3f "
                    "viewport=%.0f,%.0f,%.0f,%.0f scissor=%d,%d,%d,%d",
                    kind, t.vertices, t.inside, t.negativeW, t.zOutside, t.minW, t.maxW, t.minZ, t.maxZ, t.depthRange[0],
                    t.depthRange[1], t.viewport[0], t.viewport[1], t.viewport[2], t.viewport[3], t.scissor[0], t.scissor[1],
                    t.scissor[2], t.scissor[3]);
                log("rsx.kinds_clip", line);
                const double n = t.vertices ? t.vertices : 1;
                const double m = t.texelCount ? t.texelCount : 1;
                std::snprintf(line, sizeof(line),
                    "kind=%u mean_colour=%.3f,%.3f,%.3f,%.3f mean_q=%.3g q=%.3g..%.3g non_finite=%u mean_texel_argb=%.0f,%.0f,%.0f,%.0f",
                    kind, t.colourSum[0] / n, t.colourSum[1] / n, t.colourSum[2] / n, t.colourSum[3] / n, t.qSum / n, t.minQ,
                    t.maxQ, t.nonFinite, t.texelSum[0] / m, t.texelSum[1] / m, t.texelSum[2] / m, t.texelSum[3] / m);
                log("rsx.kinds_mean", line);
            }
        if (Debug('t'))
            DrawTestPattern(AlignUp(static_cast<unsigned>(indexStart + indexCount * sizeof(std::uint32_t)), 128));
    }

    HP2_STAGE_DETAIL(1006);
    HP2_PROFILE_SWITCH(hp2::kProfileSubmit);
    if (timingFrame && timingCount > 1) timingPending = true;
    rsxSetWriteBackendLabel(context, kFrameLabel, ++labelValue);
    Flip();
    HP2_STAGE_DETAIL(1007);
    const auto end = Clock::now();

    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    buildMs += ms(built - start);
    uploadMs += ms(uploaded - built);
    submitMs += ms(end - uploaded);
    if (lastFrame.time_since_epoch().count()) frameMs += ms(start - lastFrame);
    lastFrame = start;
    ++periodFrames;
    if (!periodStart.time_since_epoch().count()) periodStart = end;
    if (end - periodStart >= std::chrono::seconds(5)) {
        const double n = periodFrames;
        const auto& s = builder.Statistics();
        unsigned mipmapped = 0;
        for (const auto& entry : textures) mipmapped += entry.second.gcm.mipmap > 1 ? 1u : 0u;
        char detail[800];
        std::snprintf(detail, sizeof(detail),
            "frames=%llu avg_frame_ms=%.2f build_ms=%.2f upload_ms=%.2f submit_ms=%.2f commands=%u batches=%u "
            "triangles=%u skipped_passes=%u skipped_targets=%u skipped_samples=%u skipped_blends=%u missing_textures=%u overflow=%u "
            "textures=%u mipmapped=%u texture_kb=%u uploads=%u evictions=%u command_kb=%u command_wraps=%u gpu_wait_ms=%.2f "
            "resident_drawn=%u resident_uploads=%u resident_resets=%u resident_kb=%u lit_vertices=%u reflection_vertices=%u "
            "resident_transforms=%u resident_lightings=%u resident_mergeable=%u bounds_checks=%u bounds_mismatches=%u",
            static_cast<unsigned long long>(frameNumber), frameMs / n, buildMs / n, uploadMs / n,
            submitMs / n, s.commands, s.batches, s.triangles, s.skippedPasses, s.skippedTargets, skippedSamples,
            skippedBlends, missingTextures, overflow, static_cast<unsigned>(textures.size()), mipmapped, textureBytes / 1024, uploadsThisPeriod,
            evictionsThisPeriod, static_cast<unsigned>((context->current - context->begin) * 4 / 1024), commandWraps, waitMs / n,
            static_cast<unsigned>(residentDrawn / n), residentUploads, residentResets,
            static_cast<unsigned>((residentVertices * kResidentStride + residentIndices * 4u) / 1024u), s.litVertices,
            s.reflectionVertices, s.residentTransforms, s.residentLightings, static_cast<unsigned>(residentMergeable / n),
            ecstasyBoundsChecks.exchange(0, std::memory_order_relaxed),
            ecstasyBoundsMismatches.exchange(0, std::memory_order_relaxed));
        log("rsx.stats", detail);
        buildMs = uploadMs = submitMs = frameMs = waitMs = 0;
        periodFrames = 0;
        periodStart = end;
        uploadsThisPeriod = evictionsThisPeriod = skippedSamples = skippedBlends = missingTextures = overflow = 0;
        reuploadLogs = 8;
        residentDrawn = residentUploads = residentResets = residentMergeable = 0;
    }
}

RsxDevice::RsxDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

void RsxDevice::Impl::RenderThreadEntry(void* self)
{
    static_cast<Impl*>(self)->RenderLoop();
    sysThreadExit(0);
}

void RsxDevice::Impl::RenderLoop()
{
    std::unique_lock<std::mutex> lock(renderMutex);
    for (;;) {
        renderWake.wait(lock, [&] { return pendingFrame || renderStop; });
        if (!pendingFrame) return;
        auto* frame = pendingFrame;
        pendingFrame = nullptr;
        lock.unlock();
        std::exception_ptr failure;
        try {
            HP2_PROFILE(hp2::kProfileSubmit);
            Render(*frame);
        } catch (...) {
            failure = std::current_exception();
        }
        lock.lock();
        if (failure) renderFailure = failure;
        frameRetired = true; // also when Render failed before retiring: the caller rethrows
        renderBusy = false;
        renderDone.notify_all();
    }
}

void RsxDevice::Impl::SignalRetired()
{
    if (!threaded) return;
    std::lock_guard<std::mutex> lock(renderMutex);
    frameRetired = true;
    renderDone.notify_all();
}

void RsxDevice::Impl::WaitIdle()
{
    if (!threaded) return;
    std::unique_lock<std::mutex> lock(renderMutex);
    renderDone.wait(lock, [&] { return !renderBusy; });
    if (renderFailure) {
        auto failure = renderFailure;
        renderFailure = nullptr;
        std::rethrow_exception(failure);
    }
}

void RsxDevice::Impl::Submit(EcstasyFrame& frame)
{
    if (!threaded) {
        Render(frame);
        return;
    }
    WaitIdle(); // the builder, command buffer and RSX memory belong to one frame at a time
    if (!renderThreadStarted) {
        char name[] = "hp2_render";
        if (sysThreadCreate(&renderThread, RenderThreadEntry, this, 1001, 4 * 1024 * 1024, THREAD_JOINABLE, name) != 0) {
            log("rsx.render_thread", "cannot create the render thread; rendering on the game thread");
            threaded = false;
            Render(frame);
            return;
        }
        renderThreadStarted = true;
    }
    std::unique_lock<std::mutex> lock(renderMutex);
    pendingFrame = &frame;
    renderBusy = true;
    frameRetired = false;
    renderWake.notify_one();
    renderDone.wait(lock, [&] { return frameRetired; });
    if (!renderBusy && renderFailure) { // failed before retiring the frame
        auto failure = renderFailure;
        renderFailure = nullptr;
        std::rethrow_exception(failure);
    }
}

void RsxDevice::Impl::StopRenderThread() noexcept
{
    if (!renderThreadStarted) return;
    {
        std::unique_lock<std::mutex> lock(renderMutex);
        renderDone.wait(lock, [&] { return !renderBusy; });
        renderStop = true;
        renderWake.notify_one();
    }
    u64 result = 0;
    sysThreadJoin(renderThread, &result);
    renderThreadStarted = false;
}

RsxDevice::~RsxDevice()
{
    if (impl_) {
        impl_->StopRenderThread();
        impl_->Shutdown();
    }
}

std::unique_ptr<RsxDevice> RsxDevice::Create(LogFunction log)
{
    auto impl = std::make_unique<Impl>();
    impl->log = log;
    try {
        impl->Initialize();
    } catch (const std::exception& error) {
        log("rsx.unavailable", error.what());
        impl->Shutdown();
        return nullptr;
    }
    return std::unique_ptr<RsxDevice>(new RsxDevice(std::move(impl)));
}

void RsxDevice::Render(EcstasyFrame& frame) { impl_->Submit(frame); }
void RsxDevice::RequestScreenshot(const char* path, const char* flags)
{
    impl_->WaitIdle(); // the render thread reads the screenshot state
    if (!path || impl_->shotStage) return;
    impl_->screenshotPath = path;
    impl_->shotFlags = flags ? flags : "";
    impl_->shotStage = 1;
}
unsigned RsxDevice::Width() const noexcept { return impl_->width; }
unsigned RsxDevice::Height() const noexcept { return impl_->height; }
bool RsxDevice::MaterializesDrawOrder() const noexcept
{
    return impl_->materializeOrder.load(std::memory_order_relaxed);
}

} // namespace rsx
} // namespace render
} // namespace hp2
