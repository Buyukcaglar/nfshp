// PS Vita GXM renderer. See gxm_device.hpp.
//
// One frame is drawn as a sequence of GXM scenes, in the PS3 renderer's pass order: the
// environment-map faces (targets 8..13), the environment image (14), the rear-view mirror (7),
// then the screen (0). Each offscreen target has its own colour and depth surfaces; later
// passes sample its colour as a texture. The screen pass is split at each fog batch
// (depth-palette pass): the scene before it stores its depth, the fog program reads that depth
// through a DF32M texture, and the next scene loads the depth back and continues.
//
// Frames are pipelined: up to kFramesInFlight frames are queued on the GPU. Each has its own
// slot of geometry memory (vertices, indices, fog palettes) and a notification that the GPU
// writes when the frame's last scene is done; a slot is reused only after its notification.
// Texture memory a queued frame may still read is released only once that frame is done.
#include "src/render/gxm/gxm_device.hpp"

#include "src/render/common/draw_list.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/Texture.hpp"

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/shacccg.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace hp2 {
namespace render {
namespace gxm {
namespace {

constexpr unsigned kWidth = 960;
constexpr unsigned kHeight = 544;
constexpr unsigned kStride = 960;
// Shown, waiting for its flip, being drawn: the GPU never waits for the display to start the
// next frame (as the PS3's three buffers).
constexpr unsigned kBufferCount = 3;
constexpr unsigned kFramesInFlight = 2;
constexpr unsigned kGeometryBytes = 12u * 1024u * 1024u;   // per frame slot: vertices, indices, palettes
constexpr unsigned kMaxPalettes = 16;                       // fog palettes per frame
constexpr unsigned kTexturePoolBytes = 72u * 1024u * 1024u; // CDRAM for textures
constexpr unsigned kMaxMipLevels = 7;
constexpr const char* kShaderCache = "ux0:data/nfshp2/shaders";

// ------------------------------------------------------------------ shaders
// Pass-through vertex program: the draw list is already in clip space. vTexcoord.w carries
// the clip w for the fragment program's level of detail.
constexpr char kVertexSource[] = R"cg(
void main(float4 aPosition, float3 aTexcoord, float4 aColor,
    out float4 vPosition : POSITION, out float4 vTexcoord : TEXCOORD0, out float4 vColor : TEXCOORD1)
{
    vPosition = aPosition;
    vTexcoord = float4(aTexcoord, aPosition.w);
    vColor = aColor;
}
)cg";

// PS2 texture functions in the engine's 128 = 1.0 colour units (the same rules as the PS3
// and Vulkan shaders). uMode: x = TFX 0..3, y = alpha test 0/1/2, z = untextured,
// w = Select Car env-map premultiply. uBlend: x > 0.5 writes uBlend.y as alpha so that a GS
// "FIX" blend can use the SRC_ALPHA factor (GXM has no constant blend factor). uLod: the GS
// level of detail, LOD = x * log2|w| + y * log2|q| + z (DrawBatch::lodScale/lodK/textureQScale,
// the PS3 rule), with w the clip w and q the texture q; LOD <= 0 magnifies.
constexpr char kFragmentSource[] = R"cg(
float4 main(float4 vTexcoord : TEXCOORD0, float4 vColor : TEXCOORD1,
    uniform sampler2D uTexture : TEXUNIT0, uniform float4 uMode, uniform float4 uBlend, uniform float4 uLod) : COLOR
{
    float lod = uLod.x * log2(abs(vTexcoord.w)) + uLod.y * log2(abs(vTexcoord.z)) + uLod.z;
    float4 s = tex2Dlod(uTexture, float4(vTexcoord.xy / vTexcoord.z, 0.0, lod));
    s.a = s.a * (255.0 / 128.0);
    float4 r;
    if (uMode.z > 0.5) r = float4(vColor.rgb * (128.0 / 255.0), vColor.a);
    else if (uMode.x < 0.5) r = s * vColor;
    else if (uMode.x < 1.5) r = s;
    else if (uMode.x < 2.5) r = float4(s.rgb * vColor.rgb + vColor.a, s.a + vColor.a);
    else r = float4(s.rgb * vColor.rgb + vColor.a, s.a);
    if (uMode.y > 0.5 && uMode.y < 1.5 && r.a <= 0.0) discard;
    if (uMode.y > 1.5 && floor(clamp(r.a * 128.0, 0.0, 255.0)) <= 48.0) discard;
    if (uMode.w > 0.5) {
        float3 source = floor(clamp(r.rgb * 255.0, 0.0, 255.0)) / 255.0;
        r.rgb = source * (floor(clamp(r.a * 128.0, 0.0, 255.0)) / 128.0);
    }
    if (uBlend.x > 0.5) r.a = uBlend.y;
    return r;
}
)cg";

// PS2 depth-palette pass (fog, TFX 5), the PS3 rule (hp2_fog_f.fcg): the colour of each
// pixel is the palette entry indexed by its depth, index = min(round((1 - depth) * S) >> 8,
// 255). uDepth is the screen's depth (DF32M) of the scene before; uPalette the pass palette,
// 256x1 RGBA with the engine's raw alpha (128 = 1.0). vTexcoord.xy addresses the depth texel
// (the pass quad has w = 1 and q = 1). uFog.x is S.
constexpr char kFogSource[] = R"cg(
float4 main(float4 vTexcoord : TEXCOORD0, float4 vColor : TEXCOORD1,
    uniform sampler2D uDepth : TEXUNIT0, uniform sampler2D uPalette : TEXUNIT1, uniform float4 uFog) : COLOR
{
    float depth = tex2D(uDepth, vTexcoord.xy / vTexcoord.z).x;
    float source = floor((1.0 - depth) * uFog.x + 0.5);
    float index = min(floor(source / 256.0), 255.0);
    float4 p = tex2D(uPalette, float2((index + 0.5) / 256.0, 0.5));
    p.a = p.a * (255.0 / 128.0);
    if (uFog.y > 0.5) p.a = uFog.z;
    return p;
}
)cg";

std::uint32_t Fnv1a(const void* data, std::size_t size, std::uint32_t hash = 2166136261u)
{
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

// A content hash for texture change detection (equal storage, equal hash; only ever compared
// with an earlier value of itself). Eight bytes a step in four independent lanes, as on the PS3
// (run 128): the bytewise FNV-1a took several milliseconds for each movie frame.
std::uint64_t Fnv1a64(const std::uint8_t* bytes, std::size_t size, std::uint64_t hash)
{
    constexpr std::uint64_t prime = 1099511628211ull;
    std::uint64_t lane[4] = {hash, hash ^ 0x9e3779b97f4a7c15ull, hash ^ 0xc2b2ae3d27d4eb4full, hash ^ 0x165667b19e3779f9ull};
    std::size_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int k = 0; k < 4; ++k) {
            std::uint64_t word;
            std::memcpy(&word, bytes + i + 8 * k, 8);
            lane[k] = (lane[k] ^ word) * prime;
        }
    hash = ((lane[0] * prime ^ lane[1]) * prime ^ lane[2]) * prime ^ lane[3];
    for (; i < size; ++i) hash = (hash ^ bytes[i]) * prime;
    return (hash ^ size) * prime;
}

bool ReadWholeFile(const std::string& path, std::vector<std::uint8_t>& out)
{
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    SceIoStat st{};
    if (sceIoGetstatByFd(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 4 * 1024 * 1024) {
        sceIoClose(fd);
        return false;
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    const int got = sceIoRead(fd, out.data(), static_cast<SceSize>(out.size()));
    sceIoClose(fd);
    return got == static_cast<int>(out.size());
}

void WriteWholeFile(const std::string& path, const void* data, std::size_t size)
{
    const SceUID fd = sceIoOpen(path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    sceIoWrite(fd, data, static_cast<SceSize>(size));
    sceIoClose(fd);
}

// libshacccg.suprx is the console's own Cg compiler; homebrew installs keep a copy
// extracted from the firmware in one of these places (as vitaGL games require).
bool LoadShaderCompiler(LogFunction log)
{
    static int state = 0;  // 0 unknown, 1 loaded, -1 unavailable
    if (state) return state > 0;
    for (const char* path : {"ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx"}) {
        SceIoStat st{};
        if (sceIoGetstat(path, &st) < 0) continue;
        const SceUID module = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr);
        char detail[160];
        std::snprintf(detail, sizeof(detail), "path=%s result=0x%08x", path, static_cast<unsigned>(module));
        log("gxm.shader_compiler", detail);
        if (module >= 0) {
            sceShaccCgSetDefaultAllocator(std::malloc, std::free);
            state = 1;
            return true;
        }
    }
    log("gxm.shader_compiler", "libshacccg.suprx not found in ur0:data or ur0:data/external");
    state = -1;
    return false;
}

const char* g_compileText{};
std::size_t g_compileSize{};
SceShaccCgSourceFile g_compileFile{};
SceShaccCgSourceFile* OpenSource(const char* name, const SceShaccCgSourceLocation*, const SceShaccCgCompileOptions*,
    const char** error)
{
    g_compileFile.fileName = name;
    g_compileFile.text = g_compileText;
    g_compileFile.size = static_cast<SceUInt32>(g_compileSize);
    if (error) *error = nullptr;
    return &g_compileFile;
}

bool CompileShader(const char* name, const char* source, bool fragment, std::vector<std::uint8_t>& program,
    LogFunction log)
{
    if (!LoadShaderCompiler(log)) return false;
    g_compileText = source;
    g_compileSize = std::strlen(source);
    SceShaccCgCompileOptions options{};
    sceShaccCgInitializeCompileOptions(&options);
    options.mainSourceFile = name;
    options.targetProfile = fragment ? SCE_SHACCCG_PROFILE_FP : SCE_SHACCCG_PROFILE_VP;
    options.entryFunctionName = "main";
    options.optimizationLevel = 3;
    options.useFastmath = 0;
    options.useFastprecision = 0;
    SceShaccCgCallbackList callbacks{};
    sceShaccCgInitializeCallbackList(&callbacks, SCE_SHACCCG_TRIVIAL);
    callbacks.openFile = OpenSource;
    const SceShaccCgCompileOutput* output = sceShaccCgCompileProgram(&options, &callbacks, 0);
    if (!output) {
        log("gxm.shader_compile", "compiler returned no output");
        return false;
    }
    for (int i = 0; i < output->diagnosticCount; ++i) {
        const auto& d = output->diagnostics[i];
        char detail[320];
        std::snprintf(detail, sizeof(detail), "shader=%s level=%d line=%u %s", name, static_cast<int>(d.level),
            d.location ? static_cast<unsigned>(d.location->lineNumber) : 0u, d.message ? d.message : "");
        log("gxm.shader_diagnostic", detail);
    }
    const bool ok = output->programData && output->programSize;
    if (ok) program.assign(output->programData, output->programData + output->programSize);
    sceShaccCgDestroyCompileOutput(output);
    return ok;
}

// Bundled app0:shaders/<name>_<hash>.gxp, then the ux0 cache, then a fresh compile.
bool AcquireShader(const char* name, const char* source, bool fragment, std::vector<std::uint8_t>& program,
    LogFunction log)
{
    char file[64];
    std::snprintf(file, sizeof(file), "%s_%08x.gxp", name, static_cast<unsigned>(Fnv1a(source, std::strlen(source))));
    const std::string bundled = std::string("app0:shaders/") + file;
    const std::string cached = std::string(kShaderCache) + "/" + file;
    const char* origin = nullptr;
    if (ReadWholeFile(bundled, program) && sceGxmProgramCheck(reinterpret_cast<const SceGxmProgram*>(program.data())) == 0)
        origin = "bundled";
    else if (ReadWholeFile(cached, program) &&
        sceGxmProgramCheck(reinterpret_cast<const SceGxmProgram*>(program.data())) == 0)
        origin = "cache";
    else if (CompileShader(file, source, fragment, program, log) &&
        sceGxmProgramCheck(reinterpret_cast<const SceGxmProgram*>(program.data())) == 0) {
        sceIoMkdir(kShaderCache, 0777);
        WriteWholeFile(cached, program.data(), program.size());
        origin = "compiled";
    }
    char detail[160];
    std::snprintf(detail, sizeof(detail), "shader=%s origin=%s bytes=%u", file, origin ? origin : "unavailable",
        static_cast<unsigned>(program.size()));
    log("gxm.shader", detail);
    return origin != nullptr;
}

// ------------------------------------------------------------------ memory
struct MemoryBlock {
    SceUID uid{-1};
    void* base{};
    unsigned size{};
};

unsigned AlignUp(unsigned value, unsigned alignment) { return (value + alignment - 1) & ~(alignment - 1); }

MemoryBlock AllocateGpu(SceKernelMemBlockType type, unsigned size, unsigned attributes, const char* name)
{
    MemoryBlock block;
    block.size = AlignUp(size, type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? 256u * 1024u : 4096u);
    block.uid = sceKernelAllocMemBlock(name, type, block.size, nullptr);
    if (block.uid < 0) throw std::runtime_error(std::string("GXM memory allocation failed: ") + name);
    sceKernelGetMemBlockBase(block.uid, &block.base);
    if (sceGxmMapMemory(block.base, block.size, static_cast<SceGxmMemoryAttribFlags>(attributes)) < 0)
        throw std::runtime_error(std::string("GXM memory mapping failed: ") + name);
    return block;
}

void FreeGpu(MemoryBlock& block)
{
    if (block.uid < 0) return;
    sceGxmUnmapMemory(block.base);
    sceKernelFreeMemBlock(block.uid);
    block = {};
}

MemoryBlock AllocateUsse(unsigned size, bool fragment, unsigned& offset)
{
    MemoryBlock block;
    block.size = AlignUp(size, 4096);
    block.uid = sceKernelAllocMemBlock(fragment ? "gxm_fusse" : "gxm_vusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
        block.size, nullptr);
    if (block.uid < 0) throw std::runtime_error("GXM USSE allocation failed");
    sceKernelGetMemBlockBase(block.uid, &block.base);
    const int mapped = fragment ? sceGxmMapFragmentUsseMemory(block.base, block.size, &offset)
                                : sceGxmMapVertexUsseMemory(block.base, block.size, &offset);
    if (mapped < 0) throw std::runtime_error("GXM USSE mapping failed");
    return block;
}

void FreeUsse(MemoryBlock& block, bool fragment)
{
    if (block.uid < 0) return;
    if (fragment)
        sceGxmUnmapFragmentUsseMemory(block.base);
    else
        sceGxmUnmapVertexUsseMemory(block.base);
    sceKernelFreeMemBlock(block.uid);
    block = {};
}

// First-fit allocator over one CDRAM block, for textures and offscreen targets.
class PoolAllocator {
public:
    void Reset(unsigned size)
    {
        free_.clear();
        free_[0] = size;
    }
    bool Allocate(unsigned size, unsigned& offset)
    {
        size = AlignUp(size, 256);
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->second < size) continue;
            offset = it->first;
            const unsigned rest = it->second - size;
            free_.erase(it);
            if (rest) free_[offset + size] = rest;
            return true;
        }
        return false;
    }
    void Release(unsigned offset, unsigned size)
    {
        size = AlignUp(size, 256);
        auto next = free_.lower_bound(offset);
        if (next != free_.end() && offset + size == next->first) {
            size += next->second;
            next = free_.erase(next);
        }
        if (next != free_.begin()) {
            auto previous = std::prev(next);
            if (previous->first + previous->second == offset) {
                previous->second += size;
                return;
            }
        }
        free_[offset] = size;
    }

private:
    std::map<unsigned, unsigned> free_;
};

struct DisplayData {
    void* address;
};

void DisplayCallback(const void* data)
{
    const auto* display = static_cast<const DisplayData*>(data);
    SceDisplayFrameBuf frame{};
    frame.size = sizeof(frame);
    frame.base = display->address;
    frame.pitch = kStride;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = kWidth;
    frame.height = kHeight;
    sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

void* PatcherAlloc(void*, unsigned int size) { return std::malloc(size); }
void PatcherFree(void*, void* memory) { std::free(memory); }

std::uint32_t ReadU32(const std::uint8_t* bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

SceGxmBlendFactor GxmFactor(BlendFactor factor, BlendAlphaSource source)
{
    const bool destination = source == BlendAlphaSource::Destination;
    switch (factor) {
    case BlendFactor::Zero: return SCE_GXM_BLEND_FACTOR_ZERO;
    case BlendFactor::One: return SCE_GXM_BLEND_FACTOR_ONE;
    case BlendFactor::Factor: return destination ? SCE_GXM_BLEND_FACTOR_DST_ALPHA : SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
    case BlendFactor::InverseFactor:
        return destination ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    return SCE_GXM_BLEND_FACTOR_ONE;
}

} // namespace

// ------------------------------------------------------------------ device
struct GxmDevice::Impl {
    LogFunction log{};

    SceGxmContext* context{};
    SceGxmRenderTarget* renderTarget{};
    SceGxmShaderPatcher* patcher{};
    void* contextHost{};
    MemoryBlock vdmRing, vertexRing, fragmentRing, fragmentUsseRing, patcherBuffer, patcherVertexUsse,
        patcherFragmentUsse, display[kBufferCount], depth, geometry[kFramesInFlight], clearGeometry, texturePool;
    unsigned fragmentUsseRingOffset{}, patcherVertexUsseOffset{}, patcherFragmentUsseOffset{};
    SceGxmColorSurface colorSurface[kBufferCount]{};
    SceGxmSyncObject* displaySync[kBufferCount]{};
    // The screen's depth: plain (cleared at scene start, not stored), store (the scene before a
    // fog pass), load (the scenes after one: its depth back, stored again for a later fog pass).
    SceGxmDepthStencilSurface depthSurface{}, depthStore{}, depthLoad{};
    SceGxmTexture depthTexture{};
    unsigned backBuffer{}, frontBuffer{kBufferCount - 1};
    bool gxmInitialized{};

    // One notification per frame slot: the GPU writes the frame's number when its last scene
    // is done; the slot is reused only after that.
    volatile unsigned int* notifications{};
    std::uint64_t slotFrame[kFramesInFlight]{};
    std::uint64_t completedFrame{};

    enum ProgramKind : std::uint32_t { kMainProgram = 0, kFogProgram = 1 };
    std::vector<std::uint8_t> vertexGxp, fragmentGxp, fogGxp;
    SceGxmShaderPatcherId vertexId{}, fragmentId{}, fogId{};
    SceGxmVertexProgram* vertexProgram{};
    const SceGxmProgramParameter* modeParameter{};
    const SceGxmProgramParameter* blendParameter{};
    const SceGxmProgramParameter* lodParameter{};
    const SceGxmProgramParameter* fogParameter{};
    std::unordered_map<std::uint32_t, SceGxmFragmentProgram*> fragmentPrograms;

    struct Texture {
        std::array<std::uint8_t, 164> descriptor{};
        const std::uint8_t* pixels{};
        const std::uint8_t* palette{};
        std::size_t pixelBytes{}, paletteBytes{};
        std::uint64_t contentHash{};
        bool immutable{};
        unsigned offset{}, bytes{};
        SceGxmTexture gxm{};
        std::uint64_t validatedFrame{}, usedFrame{};
    };
    std::unordered_map<const TextureInfo*, Texture> textures;
    PoolAllocator pool;
    unsigned poolUsed{};
    // Pool blocks a queued frame may still read: released once completedFrame reaches .first.
    std::deque<std::pair<std::uint64_t, std::pair<unsigned, unsigned>>> pendingReleases;
    SceGxmTexture whiteTexture{};
    unsigned plainChecks = 8; // Upload: plain uploads still compared with the general path
    unsigned whiteOffset{};

    // Offscreen targets 7..14: colour (sampled as a texture by later passes) and depth.
    struct Offscreen {
        unsigned width{}, height{};
        SceGxmRenderTarget* renderTarget{};
        MemoryBlock depth;
        unsigned colorOffset{}, colorBytes{};
        SceGxmColorSurface surface{};
        SceGxmDepthStencilSurface depthSurface{};
        SceGxmTexture texture{};
        bool initialized{};
    };
    std::array<Offscreen, 15> offscreen{};

    DrawListBuilder builder{true}; // a second core builds half of each frame
    std::uint64_t frameNumber{};
    std::uint32_t uploadsThisPeriod{}, evictionsThisPeriod{}, skippedBlends{}, skippedSamples{}, overflow{};
    std::uint32_t scenesThisPeriod{}, fogSplitsThisPeriod{}, waitsThisPeriod{}, offscreenThisPeriod{};
    double buildMs{}, uploadMs{}, drawMs{}, frameMs{}, waitMs{};
    std::chrono::steady_clock::time_point lastFrame{};

    void Initialize();
    void Shutdown();
    void CreateFragmentProgram(std::uint32_t key, const BlendState& blend, bool enabled);
    SceGxmFragmentProgram* FragmentProgram(ProgramKind kind, const DrawBatch& batch, bool& constantAlpha);
    SceGxmTexture* ResolveTexture(const TextureInfo& texture);
    bool Upload(const TextureInfo& texture, Texture& entry);
    void ReleaseLater(unsigned offset, unsigned bytes);
    void RetireReleases();
    void Evict(unsigned needed);
    bool EnsureOffscreen(int id, int width, int height);
    void WaitForSlot(unsigned slot);
    void Render(EcstasyFrame& frame);
};

void GxmDevice::Impl::Initialize()
{
    SceGxmInitializeParams init{};
    init.flags = 0;
    init.displayQueueMaxPendingCount = kBufferCount - 1;
    init.displayQueueCallback = DisplayCallback;
    init.displayQueueCallbackDataSize = sizeof(DisplayData);
    // 32 MB: a race frame's scenes fit without partial renders (vita-nfshp2 measured the same).
    init.parameterBufferSize = 32u * 1024u * 1024u;
    if (sceGxmInitialize(&init) < 0) throw std::runtime_error("sceGxmInitialize failed");
    gxmInitialized = true;
    notifications = sceGxmGetNotificationRegion();
    for (unsigned i = 0; i < kFramesInFlight; ++i) notifications[i] = 0;

    const unsigned rw = SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE;
    vdmRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_vdm");
    vertexRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_vertex_ring");
    fragmentRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_fragment_ring");
    fragmentUsseRing = AllocateUsse(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, true, fragmentUsseRingOffset);

    contextHost = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    SceGxmContextParams contextParams{};
    contextParams.hostMem = contextHost;
    contextParams.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    contextParams.vdmRingBufferMem = vdmRing.base;
    contextParams.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    contextParams.vertexRingBufferMem = vertexRing.base;
    contextParams.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    contextParams.fragmentRingBufferMem = fragmentRing.base;
    contextParams.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    contextParams.fragmentUsseRingBufferMem = fragmentUsseRing.base;
    contextParams.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    contextParams.fragmentUsseRingBufferOffset = fragmentUsseRingOffset;
    if (sceGxmCreateContext(&contextParams, &context) < 0) throw std::runtime_error("sceGxmCreateContext failed");

    SceGxmRenderTargetParams targetParams{};
    targetParams.flags = 0;
    targetParams.width = kWidth;
    targetParams.height = kHeight;
    targetParams.scenesPerFrame = 8; // the screen pass splits at each fog batch
    targetParams.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    targetParams.multisampleLocations = 0;
    targetParams.driverMemBlock = -1;
    if (sceGxmCreateRenderTarget(&targetParams, &renderTarget) < 0)
        throw std::runtime_error("sceGxmCreateRenderTarget failed");

    for (unsigned i = 0; i < kBufferCount; ++i) {
        display[i] = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4 * kStride * kHeight, rw, "gxm_display");
        std::memset(display[i].base, 0, 4 * kStride * kHeight);
        if (sceGxmColorSurfaceInit(&colorSurface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, kWidth, kHeight, kStride,
                display[i].base) < 0)
            throw std::runtime_error("sceGxmColorSurfaceInit failed");
        if (sceGxmSyncObjectCreate(&displaySync[i]) < 0) throw std::runtime_error("sceGxmSyncObjectCreate failed");
    }

    // 32-bit float depth (DF32M: readable as a DF32M texture by the fog pass), cleared to 1.0.
    const unsigned depthWidth = AlignUp(kWidth, SCE_GXM_TILE_SIZEX);
    const unsigned depthHeight = AlignUp(kHeight, SCE_GXM_TILE_SIZEY);
    depth = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * depthWidth * depthHeight, rw, "gxm_depth");
    if (sceGxmDepthStencilSurfaceInit(&depthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
            depthWidth, depth.base, nullptr) < 0)
        throw std::runtime_error("sceGxmDepthStencilSurfaceInit failed");
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&depthSurface, 1.0f);
    depthStore = depthSurface;
    sceGxmDepthStencilSurfaceSetForceStoreMode(&depthStore, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    depthLoad = depthStore;
    sceGxmDepthStencilSurfaceSetForceLoadMode(&depthLoad, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
    if (sceGxmTextureInitTiled(&depthTexture, depth.base, SCE_GXM_TEXTURE_FORMAT_DF32M, depthWidth, depthHeight, 0) < 0)
        throw std::runtime_error("sceGxmTextureInitTiled (depth) failed");
    sceGxmTextureSetMinFilter(&depthTexture, SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&depthTexture, SCE_GXM_TEXTURE_FILTER_POINT);

    // Shader patcher.
    const unsigned patcherBufferSize = 64 * 1024, patcherUsseSize = 64 * 1024;
    patcherBuffer = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, patcherBufferSize, SCE_GXM_MEMORY_ATTRIB_READ,
        "gxm_patcher");
    patcherVertexUsse = AllocateUsse(patcherUsseSize, false, patcherVertexUsseOffset);
    patcherFragmentUsse = AllocateUsse(patcherUsseSize, true, patcherFragmentUsseOffset);
    SceGxmShaderPatcherParams patcherParams{};
    patcherParams.hostAllocCallback = PatcherAlloc;
    patcherParams.hostFreeCallback = PatcherFree;
    patcherParams.bufferMem = patcherBuffer.base;
    patcherParams.bufferMemSize = patcherBufferSize;
    patcherParams.vertexUsseMem = patcherVertexUsse.base;
    patcherParams.vertexUsseMemSize = patcherUsseSize;
    patcherParams.vertexUsseOffset = patcherVertexUsseOffset;
    patcherParams.fragmentUsseMem = patcherFragmentUsse.base;
    patcherParams.fragmentUsseMemSize = patcherUsseSize;
    patcherParams.fragmentUsseOffset = patcherFragmentUsseOffset;
    if (sceGxmShaderPatcherCreate(&patcherParams, &patcher) < 0) throw std::runtime_error("sceGxmShaderPatcherCreate failed");

    if (!AcquireShader("hp2_v", kVertexSource, false, vertexGxp, log) ||
        !AcquireShader("hp2_f", kFragmentSource, true, fragmentGxp, log) ||
        !AcquireShader("hp2_fog_f", kFogSource, true, fogGxp, log))
        throw std::runtime_error("GXM shaders unavailable");
    const auto* vertexProgramGxp = reinterpret_cast<const SceGxmProgram*>(vertexGxp.data());
    const auto* fragmentProgramGxp = reinterpret_cast<const SceGxmProgram*>(fragmentGxp.data());
    const auto* fogProgramGxp = reinterpret_cast<const SceGxmProgram*>(fogGxp.data());
    if (sceGxmShaderPatcherRegisterProgram(patcher, vertexProgramGxp, &vertexId) < 0 ||
        sceGxmShaderPatcherRegisterProgram(patcher, fragmentProgramGxp, &fragmentId) < 0 ||
        sceGxmShaderPatcherRegisterProgram(patcher, fogProgramGxp, &fogId) < 0)
        throw std::runtime_error("sceGxmShaderPatcherRegisterProgram failed");

    const char* names[] = {"aPosition", "aTexcoord", "aColor"};
    const unsigned components[] = {4, 3, 4};
    const unsigned offsets[] = {0, 16, 28};
    SceGxmVertexAttribute attributes[3]{};
    for (int i = 0; i < 3; ++i) {
        const auto* parameter = sceGxmProgramFindParameterByName(vertexProgramGxp, names[i]);
        if (!parameter) throw std::runtime_error(std::string("Vertex shader lacks ") + names[i]);
        attributes[i].streamIndex = 0;
        attributes[i].offset = static_cast<unsigned short>(offsets[i]);
        attributes[i].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
        attributes[i].componentCount = static_cast<unsigned char>(components[i]);
        attributes[i].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(parameter));
    }
    SceGxmVertexStream stream{};
    stream.stride = sizeof(DrawVertex);
    stream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
    if (sceGxmShaderPatcherCreateVertexProgram(patcher, vertexId, attributes, 3, &stream, 1, &vertexProgram) < 0)
        throw std::runtime_error("sceGxmShaderPatcherCreateVertexProgram failed");
    modeParameter = sceGxmProgramFindParameterByName(fragmentProgramGxp, "uMode");
    blendParameter = sceGxmProgramFindParameterByName(fragmentProgramGxp, "uBlend");
    lodParameter = sceGxmProgramFindParameterByName(fragmentProgramGxp, "uLod");
    fogParameter = sceGxmProgramFindParameterByName(fogProgramGxp, "uFog");
    if (!modeParameter || !blendParameter || !lodParameter || !fogParameter)
        throw std::runtime_error("Fragment shaders lack their uniforms");

    for (unsigned i = 0; i < kFramesInFlight; ++i)
        geometry[i] = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kGeometryBytes, SCE_GXM_MEMORY_ATTRIB_READ,
            "gxm_geometry");
    // The clear quad: 4 vertices and 6 indices, drawn from their own block.
    clearGeometry = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, SCE_GXM_MEMORY_ATTRIB_READ, "gxm_clear");
    const DrawVertex clear[4] = {{{-1, -1, 1, 1}, {0, 0, 1}, {0, 0, 0, 1}}, {{1, -1, 1, 1}, {1, 0, 1}, {0, 0, 0, 1}},
        {{1, 1, 1, 1}, {1, 1, 1}, {0, 0, 0, 1}}, {{-1, 1, 1, 1}, {0, 1, 1}, {0, 0, 0, 1}}};
    std::memcpy(clearGeometry.base, clear, sizeof(clear));
    const std::uint32_t clearIndices[6] = {0, 1, 2, 0, 2, 3};
    std::memcpy(static_cast<std::uint8_t*>(clearGeometry.base) + 256, clearIndices, sizeof(clearIndices));

    texturePool = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, kTexturePoolBytes, rw, "gxm_textures");
    pool.Reset(texturePool.size);

    // 1x1 white texture for untextured batches (the shader ignores it but GXM needs a binding).
    if (!pool.Allocate(256, whiteOffset)) throw std::runtime_error("GXM texture pool is empty");
    auto* white = static_cast<std::uint8_t*>(texturePool.base) + whiteOffset;
    std::memset(white, 255, 256);
    sceGxmTextureInitLinear(&whiteTexture, white, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 1, 1, 0);
    poolUsed = 256;

    char detail[200];
    std::snprintf(detail, sizeof(detail), "width=%u height=%u buffers=%u frames_in_flight=%u texture_pool_kb=%u geometry_kb=%u",
        kWidth, kHeight, kBufferCount, kFramesInFlight, kTexturePoolBytes / 1024, kGeometryBytes / 1024);
    log("gxm.ready", detail);
}

void GxmDevice::Impl::Shutdown()
{
    if (context) sceGxmFinish(context);
    if (gxmInitialized) sceGxmDisplayQueueFinish();
    if (patcher) {
        for (auto& entry : fragmentPrograms) sceGxmShaderPatcherReleaseFragmentProgram(patcher, entry.second);
        fragmentPrograms.clear();
        if (vertexProgram) sceGxmShaderPatcherReleaseVertexProgram(patcher, vertexProgram);
        if (vertexId) sceGxmShaderPatcherUnregisterProgram(patcher, vertexId);
        if (fragmentId) sceGxmShaderPatcherUnregisterProgram(patcher, fragmentId);
        if (fogId) sceGxmShaderPatcherUnregisterProgram(patcher, fogId);
        sceGxmShaderPatcherDestroy(patcher);
        patcher = nullptr;
    }
    for (auto& target : offscreen) {
        if (target.renderTarget) sceGxmDestroyRenderTarget(target.renderTarget);
        FreeGpu(target.depth);
        target = Offscreen{};
    }
    FreeGpu(texturePool);
    FreeGpu(clearGeometry);
    for (auto& slot : geometry) FreeGpu(slot);
    FreeUsse(patcherFragmentUsse, true);
    FreeUsse(patcherVertexUsse, false);
    FreeGpu(patcherBuffer);
    FreeGpu(depth);
    for (unsigned i = 0; i < kBufferCount; ++i) {
        if (displaySync[i]) sceGxmSyncObjectDestroy(displaySync[i]);
        displaySync[i] = nullptr;
        FreeGpu(display[i]);
    }
    if (renderTarget) sceGxmDestroyRenderTarget(renderTarget);
    renderTarget = nullptr;
    if (context) sceGxmDestroyContext(context);
    context = nullptr;
    FreeUsse(fragmentUsseRing, true);
    FreeGpu(fragmentRing);
    FreeGpu(vertexRing);
    FreeGpu(vdmRing);
    std::free(contextHost);
    contextHost = nullptr;
    if (gxmInitialized) sceGxmTerminate();
    gxmInitialized = false;
}

// One fragment program per (program, blend state): GXM bakes blending into the program.
SceGxmFragmentProgram* GxmDevice::Impl::FragmentProgram(ProgramKind kind, const DrawBatch& batch, bool& constantAlpha)
{
    BlendState blend;
    constantAlpha = false;
    if (batch.showcaseEnvironmentBlend) {
        blend.enabled = true;
        blend.source = blend.destination = BlendFactor::One;
        blend.operation = BlendOperation::Add;
    } else if (!ReduceGsBlend(batch.blend, blend)) {
        return nullptr;
    }
    constantAlpha = blend.enabled && blend.factor == BlendAlphaSource::Constant &&
        (blend.source == BlendFactor::Factor || blend.source == BlendFactor::InverseFactor ||
            blend.destination == BlendFactor::Factor || blend.destination == BlendFactor::InverseFactor);
    const std::uint32_t key = (static_cast<std::uint32_t>(kind) << 16) |
        (blend.enabled ? 1u | (static_cast<std::uint32_t>(blend.source) << 1) | (static_cast<std::uint32_t>(blend.destination) << 3) |
                (static_cast<std::uint32_t>(blend.operation) << 5) | (static_cast<std::uint32_t>(blend.factor) << 7)
                       : 0u);
    const auto found = fragmentPrograms.find(key);
    if (found != fragmentPrograms.end()) return found->second;

    SceGxmBlendInfo info{};
    info.colorMask = SCE_GXM_COLOR_MASK_ALL;
    info.colorFunc = blend.operation == BlendOperation::Add ? SCE_GXM_BLEND_FUNC_ADD
        : blend.operation == BlendOperation::Subtract    ? SCE_GXM_BLEND_FUNC_SUBTRACT
                                                         : SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    info.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
    // "Constant" uses the source alpha lane, which the shader fills with FIX.
    const auto lane = blend.factor == BlendAlphaSource::Destination ? BlendAlphaSource::Destination : BlendAlphaSource::Source;
    info.colorSrc = GxmFactor(blend.source, lane);
    info.colorDst = GxmFactor(blend.destination, lane);
    info.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    info.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
    SceGxmFragmentProgram* program{};
    if (sceGxmShaderPatcherCreateFragmentProgram(patcher, kind == kFogProgram ? fogId : fragmentId,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, blend.enabled ? &info : nullptr,
            reinterpret_cast<const SceGxmProgram*>(vertexGxp.data()), &program) < 0)
        throw std::runtime_error("sceGxmShaderPatcherCreateFragmentProgram failed");
    fragmentPrograms.emplace(key, program);
    return program;
}

// A frame slot is reused only after the GPU finished the frame that used it last.
void GxmDevice::Impl::WaitForSlot(unsigned slot)
{
    const auto frame = slotFrame[slot];
    if (!frame) return;
    if (notifications[slot] != static_cast<unsigned int>(frame)) {
        ++waitsThisPeriod;
        SceGxmNotification notification{&notifications[slot], static_cast<unsigned int>(frame)};
        sceGxmNotificationWait(&notification);
    }
    completedFrame = std::max(completedFrame, frame);
}

void GxmDevice::Impl::ReleaseLater(unsigned offset, unsigned bytes)
{
    pendingReleases.emplace_back(frameNumber, std::make_pair(offset, bytes));
}

void GxmDevice::Impl::RetireReleases()
{
    while (!pendingReleases.empty() && pendingReleases.front().first <= completedFrame) {
        const auto block = pendingReleases.front().second;
        pool.Release(block.first, block.second);
        poolUsed -= AlignUp(block.second, 256);
        pendingReleases.pop_front();
    }
}

void GxmDevice::Impl::Evict(unsigned needed)
{
    // Least recently used first; never a texture a queued frame may still sample.
    std::vector<std::pair<std::uint64_t, const TextureInfo*>> order;
    for (const auto& entry : textures)
        if (entry.second.bytes && entry.second.usedFrame <= completedFrame) order.emplace_back(entry.second.usedFrame, entry.first);
    std::sort(order.begin(), order.end());
    unsigned freed = 0;
    for (const auto& victim : order) {
        auto it = textures.find(victim.second);
        pool.Release(it->second.offset, it->second.bytes);
        poolUsed -= AlignUp(it->second.bytes, 256);
        freed += it->second.bytes;
        textures.erase(it);
        ++evictionsThisPeriod;
        if (freed >= needed * 2) break;
    }
}

// The authored mip chain (descriptor 0x6E: levels - 1), as the PS3 and PC renderers upload it:
// each level follows the previous one in the source, a quarter of its size. GXM linear
// textures keep their levels one after another, each row padded to 8 texels.
bool GxmDevice::Impl::Upload(const TextureInfo& texture, Texture& entry)
{
    const auto* wire = texture.descriptor->authoredRecord;
    const auto baseBytes = static_cast<std::size_t>(ReadU32(wire + 0x44));
    const unsigned authoredLevels = std::min(static_cast<unsigned>(wire[0x6e]) + 1u, kMaxMipLevels);
    std::array<std::vector<std::uint8_t>, kMaxMipLevels> rgba;
    std::uint32_t width{}, height{};
    // Plain 32-bit textures of one level (PSMCT32/24: the movie frames, uploaded again for each
    // new picture) are copied straight into the texture, as on the PS3 (run 128): the texels
    // DecodeTextureMipRgba would return (its repeated padding included) without its per-texel
    // division and intermediate copy. Anything else, or a descriptor the general path would
    // refuse, takes the general path.
    const auto psm = wire[0x4a];
    const std::uint32_t plainWidth = static_cast<std::uint32_t>(wire[0x24]) | (static_cast<std::uint32_t>(wire[0x25]) << 8);
    const std::uint32_t plainHeight = static_cast<std::uint32_t>(wire[0x26]) | (static_cast<std::uint32_t>(wire[0x27]) << 8);
    const bool plain = (psm == 0 || psm == 1) && authoredLevels == 1 && wire[0x48] <= 12 && wire[0x49] <= 12 &&
        plainWidth && plainHeight && plainWidth <= (1u << wire[0x48]) && plainHeight <= (1u << wire[0x49]) &&
        static_cast<std::size_t>(plainWidth) * plainHeight * 4 <= baseBytes && baseBytes <= texture.pixels.size;
    if (plain) {
        width = 1u << wire[0x48];
        height = 1u << wire[0x49];
    } else {
        rgba[0] = DecodeTextureMipRgba(texture, 0, 0, baseBytes, width, height, true);
    }
    if (!width || !height || width > 4096 || height > 4096 ||
        (!plain && rgba[0].size() < static_cast<std::size_t>(width) * height * 4))
        return false;
    unsigned levels = 1;
    for (std::size_t sourceOffset = baseBytes; !plain && levels < authoredLevels; ++levels) {
        const auto bytes = baseBytes >> (2u * levels);
        std::uint32_t w{}, h{};
        try {
            rgba[levels] = DecodeTextureMipRgba(texture, levels, sourceOffset, bytes, w, h, true);
        } catch (const std::exception&) {
            break;
        }
        if (w != (width >> levels) || h != (height >> levels) || !w || !h || rgba[levels].size() < static_cast<std::size_t>(w) * h * 4)
            break;
        sourceOffset += bytes;
    }
    std::array<unsigned, kMaxMipLevels> levelOffset{};
    unsigned bytes = 0;
    for (unsigned level = 0; level < levels; ++level) {
        levelOffset[level] = bytes;
        bytes += AlignUp(width >> level, 8) * (height >> level) * 4;
    }
    // A changed texture takes a new block: a queued frame may still read the old one.
    if (entry.bytes) {
        ReleaseLater(entry.offset, entry.bytes);
        entry.bytes = 0;
    }
    unsigned offset{};
    if (!pool.Allocate(bytes, offset)) {
        RetireReleases();
        Evict(bytes);
        if (!pool.Allocate(bytes, offset)) return false;
    }
    entry.offset = offset;
    entry.bytes = bytes;
    poolUsed += AlignUp(bytes, 256);
    auto* base = static_cast<std::uint8_t*>(texturePool.base) + entry.offset;
    if (plain) {
        // Texels are R, G, B, A bytes in both; PSMCT24 reads as alpha 0x80.
        const auto* source = texture.pixels.Data();
        const unsigned stride = AlignUp(width, 8) * 4;
        const bool repeatS = plainWidth < width && (wire[0x4c] & 1u) != 0;
        const bool repeatT = plainHeight < height && (wire[0x4c] & 2u) != 0;
        for (std::uint32_t row = 0; row < height; ++row) {
            auto* out = base + static_cast<std::size_t>(row) * stride;
            if (row >= plainHeight && !repeatT) {
                std::memset(out, 0, static_cast<std::size_t>(width) * 4);
                continue;
            }
            const auto* in = source + static_cast<std::size_t>(row < plainHeight ? row : row % plainHeight) * plainWidth * 4;
            if (psm == 0 && plainWidth == width) {
                std::memcpy(out, in, static_cast<std::size_t>(width) * 4);
                continue;
            }
            for (std::uint32_t x = 0; x < width; ++x, out += 4) {
                if (x < plainWidth || repeatS) {
                    std::memcpy(out, in + static_cast<std::size_t>(x < plainWidth ? x : x % plainWidth) * 4, 4);
                    if (psm == 1) out[3] = 0x80;
                } else {
                    std::memset(out, 0, 4);
                }
            }
        }
        if (plainChecks) {
            // Bring-up: the first plain uploads are compared texel by texel with the general path.
            --plainChecks;
            std::uint32_t checkWidth{}, checkHeight{};
            const auto expected = DecodeTextureMipRgba(texture, 0, 0, baseBytes, checkWidth, checkHeight, true);
            std::size_t differing = 0;
            for (std::uint32_t row = 0; row < height && checkWidth == width && checkHeight == height; ++row)
                differing += std::memcmp(base + static_cast<std::size_t>(row) * stride,
                    expected.data() + static_cast<std::size_t>(row) * width * 4, static_cast<std::size_t>(width) * 4) != 0;
            char detail[160];
            std::snprintf(detail, sizeof(detail), "psm=%u size=%ux%u authored=%ux%u differing_rows=%zu shape=%d",
                psm, width, height, plainWidth, plainHeight, differing, checkWidth == width && checkHeight == height ? 1 : 0);
            log("gxm.plain_check", detail);
        }
    }
    for (unsigned level = 0; level < levels && !plain; ++level) {
        const unsigned w = width >> level, h = height >> level, stride = AlignUp(w, 8) * 4;
        for (unsigned row = 0; row < h; ++row)
            std::memcpy(base + levelOffset[level] + row * stride, rgba[level].data() + static_cast<std::size_t>(row) * w * 4,
                static_cast<std::size_t>(w) * 4);
    }
    sceGxmTextureInitLinear(&entry.gxm, base, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, width, height, levels);
    // Texels are filtered bilinearly for every texture (owner's decision of 4 Dec for the PS3:
    // the PS2's nearest-sampled textures show hard texel blocks on a larger screen); each keeps
    // its authored mip mode (GS MMIN 2..5: nearest or blended levels).
    const auto minification = wire[0x70];
    sceGxmTextureSetMinFilter(&entry.gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&entry.gxm, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMipFilter(&entry.gxm, levels > 1 && (minification == 3 || minification == 5)
        ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    sceGxmTextureSetUAddrMode(&entry.gxm, (wire[0x4c] & 1u) ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&entry.gxm, (wire[0x4c] & 2u) ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
    ++uploadsThisPeriod;
    return true;
}

SceGxmTexture* GxmDevice::Impl::ResolveTexture(const TextureInfo& texture)
{
    const auto* descriptor = texture.descriptor;
    if (!descriptor || !descriptor->authoredRecord || descriptor->authoredRecordSize < 164 || !texture.pixels.Data())
        return nullptr;
    auto& entry = textures[&texture];
    entry.usedFrame = frameNumber;
    if (entry.bytes && entry.validatedFrame == frameNumber) return &entry.gxm;

    // Same rule as the Vulkan cache: an unchanged descriptor and storage published
    // read-only by its pack is trusted; anything else (movies, CLUT animation,
    // reloaded packs) is compared by content.
    const auto* pixels = texture.pixels.Data();
    const auto* palette = texture.palette.Data();
    const bool immutable = !texture.pixels.borrowed && texture.pixels.owner && texture.pixels.owner->PublishedReadOnly() &&
        (!palette || (!texture.palette.borrowed && texture.palette.owner && texture.palette.owner->PublishedReadOnly()));
    const bool sameShape = entry.bytes && std::memcmp(entry.descriptor.data(), descriptor->authoredRecord, 164) == 0 &&
        entry.pixels == pixels && entry.palette == palette && entry.pixelBytes == texture.pixels.size &&
        entry.paletteBytes == texture.palette.size;
    std::uint64_t hash = 0;
    bool valid = sameShape && immutable && entry.immutable;
    if (!valid) {
        hash = Fnv1a64(pixels, texture.pixels.size, 1469598103934665603ull);
        if (palette) hash = Fnv1a64(palette, texture.palette.size, hash);
        valid = sameShape && hash == entry.contentHash;
    }
    if (!valid) {
        if (!Upload(texture, entry)) {
            if (entry.bytes) ReleaseLater(entry.offset, entry.bytes);
            textures.erase(&texture);
            return nullptr;
        }
        std::memcpy(entry.descriptor.data(), descriptor->authoredRecord, 164);
        entry.pixels = pixels;
        entry.palette = palette;
        entry.pixelBytes = texture.pixels.size;
        entry.paletteBytes = texture.palette.size;
        entry.immutable = immutable;
        entry.contentHash = hash ? hash : Fnv1a64(palette ? palette : pixels, palette ? texture.palette.size : 0,
            Fnv1a64(pixels, texture.pixels.size, 1469598103934665603ull));
    }
    entry.validatedFrame = frameNumber;
    return &entry.gxm;
}

// Offscreen target id (7 mirror, 8..13 environment faces, 14 environment image): colour in
// the texture pool (linear A8B8G8R8, sampled bilinearly and clamped), depth in its own block.
bool GxmDevice::Impl::EnsureOffscreen(int id, int targetWidth, int targetHeight)
{
    if (id < 7 || id > 14 || targetWidth <= 0 || targetHeight <= 0 || targetWidth > 1024 || targetHeight > 1024)
        return false;
    auto& target = offscreen[static_cast<std::size_t>(id)];
    const unsigned w = static_cast<unsigned>(targetWidth), h = static_cast<unsigned>(targetHeight);
    if (target.renderTarget && target.width == w && target.height == h) return true;
    if (target.renderTarget) { // size changed: the GPU may still use the old surfaces
        sceGxmFinish(context);
        sceGxmDestroyRenderTarget(target.renderTarget);
        FreeGpu(target.depth);
        pool.Release(target.colorOffset, target.colorBytes);
        poolUsed -= AlignUp(target.colorBytes, 256);
        target = Offscreen{};
    }
    const unsigned stride = AlignUp(w, 8);
    const unsigned colorBytes = stride * h * 4;
    unsigned colorOffset{};
    if (!pool.Allocate(colorBytes, colorOffset)) {
        RetireReleases();
        Evict(colorBytes);
        if (!pool.Allocate(colorBytes, colorOffset)) return false;
    }
    poolUsed += AlignUp(colorBytes, 256);
    auto* color = static_cast<std::uint8_t*>(texturePool.base) + colorOffset;
    std::memset(color, 0, colorBytes);
    SceGxmRenderTargetParams params{};
    params.width = w;
    params.height = h;
    params.scenesPerFrame = 1;
    params.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
    params.driverMemBlock = -1;
    const unsigned depthWidth = AlignUp(w, SCE_GXM_TILE_SIZEX), depthHeight = AlignUp(h, SCE_GXM_TILE_SIZEY);
    if (sceGxmCreateRenderTarget(&params, &target.renderTarget) < 0) {
        pool.Release(colorOffset, colorBytes);
        poolUsed -= AlignUp(colorBytes, 256);
        target = Offscreen{};
        return false;
    }
    target.depth = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * depthWidth * depthHeight,
        SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE, "gxm_offscreen_depth");
    sceGxmColorSurfaceInit(&target.surface, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
        SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, w, h, stride, color);
    sceGxmDepthStencilSurfaceInit(&target.depthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32M,
        SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, depthWidth, target.depth.base, nullptr);
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&target.depthSurface, 1.0f);
    sceGxmTextureInitLinear(&target.texture, color, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, w, h, 0);
    sceGxmTextureSetMinFilter(&target.texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(&target.texture, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetUAddrMode(&target.texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&target.texture, SCE_GXM_TEXTURE_ADDR_CLAMP);
    target.width = w;
    target.height = h;
    target.colorOffset = colorOffset;
    target.colorBytes = colorBytes;
    char detail[96];
    std::snprintf(detail, sizeof(detail), "id=%d size=%ux%u bytes=%u", id, w, h, colorBytes + 4 * depthWidth * depthHeight);
    log("gxm.offscreen", detail);
    return true;
}

void GxmDevice::Impl::Render(EcstasyFrame& frame)
{
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    ++frameNumber;
    const unsigned slot = static_cast<unsigned>(frameNumber % kFramesInFlight);
    WaitForSlot(slot);
    RetireReleases();
    const auto waited = Clock::now();

    DrawListOptions options;
    options.width = kWidth;
    options.height = kHeight;
    // The host reports this size to the engine, so target 0 is laid out in it: logical
    // and output pixels are the same (the PC host does the same with its canvas).
    options.logicalWidth = kWidth;
    options.logicalHeight = kHeight;
    options.textureLod = true;
    // The offscreen targets this frame draws into or samples.
    for (const auto& draw : frame.Commands())
        for (const auto* target : {draw.target, draw.sampledTarget})
            if (target && target->id >= 7 && target->id <= 14 && !options.targetSize[target->id][0] &&
                EnsureOffscreen(target->id, target->width, target->height))
                options.targetSize[target->id] = {offscreen[target->id].width, offscreen[target->id].height};
    builder.Build(frame, options);
    const auto built = Clock::now();

    const auto& vertices = builder.Vertices();
    const auto& indices = builder.Indices();
    const auto& batches = builder.Batches();
    const auto& palettes = builder.DepthPalettes();

    // Slot layout: vertices, indices, then the fog palettes (256 RGBA texels each).
    auto* slotBase = static_cast<std::uint8_t*>(geometry[slot].base);
    const unsigned vertexBytes = static_cast<unsigned>(vertices.size() * sizeof(DrawVertex));
    const unsigned indexStart = AlignUp(vertexBytes, 16);
    const unsigned indexBytes = static_cast<unsigned>(indices.size() * sizeof(std::uint32_t));
    const unsigned paletteStart = AlignUp(indexStart + indexBytes, 256);
    const unsigned paletteCount = static_cast<unsigned>(std::min<std::size_t>(palettes.size(), kMaxPalettes));
    const bool fits = paletteStart + paletteCount * 1024u <= geometry[slot].size;
    std::array<SceGxmTexture, kMaxPalettes> paletteTextures{};
    if (fits) {
        std::memcpy(slotBase, vertices.data(), vertexBytes);
        std::memcpy(slotBase + indexStart, indices.data(), indexBytes);
        for (unsigned p = 0; p < paletteCount; ++p) {
            auto* texels = slotBase + paletteStart + p * 1024u;
            std::memcpy(texels, palettes[p]->data(), 1024u);
            sceGxmTextureInitLinear(&paletteTextures[p], texels, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 256, 1, 0);
            sceGxmTextureSetMinFilter(&paletteTextures[p], SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetMagFilter(&paletteTextures[p], SCE_GXM_TEXTURE_FILTER_POINT);
            sceGxmTextureSetUAddrMode(&paletteTextures[p], SCE_GXM_TEXTURE_ADDR_CLAMP);
            sceGxmTextureSetVAddrMode(&paletteTextures[p], SCE_GXM_TEXTURE_ADDR_CLAMP);
        }
    } else {
        ++overflow;
    }
    const auto* indexBase = reinterpret_cast<const std::uint32_t*>(slotBase + indexStart);

    // Resolve every texture while the frame still lends its bytes, and note the passes used.
    std::vector<SceGxmTexture*> batchTextures(batches.size(), nullptr);
    std::array<bool, 15> passUsed{};
    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto& batch = batches[i];
            if (batch.target < 0 || batch.target > 14) continue;
            passUsed[static_cast<std::size_t>(batch.target)] = true;
            if (batch.sampledTarget < 0 && batch.texture && !batch.untextured) batchTextures[i] = ResolveTexture(*batch.texture);
        }
    frame.MarkSubmitted();
    frame.Complete();
    const auto uploaded = Clock::now();

    // State already set in the current scene: each piece is set only when it changes.
    struct Bound {
        SceGxmFragmentProgram* program{};
        const SceGxmTexture* texture{};
        std::array<float, 6> viewport{};
        std::array<unsigned, 4> region{};
        int depthFunc{-1}, depthWrite{-1};
        const void* stream{};
    } bound;
    unsigned surfaceWidth = kWidth, surfaceHeight = kHeight;
    const auto beginScene = [&](SceGxmRenderTarget* target, SceGxmSyncObject* sync, const SceGxmColorSurface* color,
                                const SceGxmDepthStencilSurface* depthSurfaceUsed, unsigned w, unsigned h) {
        sceGxmBeginScene(context, 0, target, nullptr, nullptr, sync, color, depthSurfaceUsed);
        sceGxmSetVertexProgram(context, vertexProgram);
        sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
        sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);
        bound = Bound{};
        surfaceWidth = w;
        surfaceHeight = h;
        ++scenesThisPeriod;
    };
    const auto setStream = [&](const void* stream) {
        if (stream != bound.stream) {
            sceGxmSetVertexStream(context, 0, stream);
            bound.stream = stream;
        }
    };
    // Viewport, scissor and depth state of a batch; false when its scissor is empty.
    const auto setRaster = [&](const DrawBatch& batch) {
        const int x0 = std::max(0, batch.scissor[0]), y0 = std::max(0, batch.scissor[1]);
        const int x1 = std::min<int>(static_cast<int>(surfaceWidth), batch.scissor[0] + batch.scissor[2]);
        const int y1 = std::min<int>(static_cast<int>(surfaceHeight), batch.scissor[1] + batch.scissor[3]);
        if (x1 <= x0 || y1 <= y0) return false;
        const float vw = batch.viewport[2] * 0.5f, vh = batch.viewport[3] * 0.5f;
        const std::array<float, 6> viewport{{batch.viewport[0] + vw, vw, batch.viewport[1] + vh, vh, batch.depthRange[0],
            batch.depthRange[1] - batch.depthRange[0]}};
        if (viewport != bound.viewport) {
            sceGxmSetViewport(context, viewport[0], viewport[1], viewport[2], viewport[3], viewport[4], viewport[5]);
            bound.viewport = viewport;
        }
        const std::array<unsigned, 4> region{{static_cast<unsigned>(x0), static_cast<unsigned>(y0),
            static_cast<unsigned>(x1 - 1), static_cast<unsigned>(y1 - 1)}};
        if (region != bound.region) {
            sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, region[0], region[1], region[2], region[3]);
            bound.region = region;
        }
        const int depthFunc = batch.depthTest ? 1 : 0, depthWrite = batch.depthWrite ? 1 : 0;
        if (depthFunc != bound.depthFunc) {
            sceGxmSetFrontDepthFunc(context, batch.depthTest ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS);
            bound.depthFunc = depthFunc;
        }
        if (depthWrite != bound.depthWrite) {
            sceGxmSetFrontDepthWriteEnable(context, batch.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
            bound.depthWrite = depthWrite;
        }
        return true;
    };
    const auto setProgram = [&](SceGxmFragmentProgram* program) {
        if (program != bound.program) {
            sceGxmSetFragmentProgram(context, program);
            bound.program = program;
        }
    };
    // The GS level of detail coefficients (the PS3 rule): x * log2|w| + y * log2|q| + z.
    float logQScale = 0.0f, log2QScale = 0.0f;
    const auto lodOf = [&](const DrawBatch& batch) {
        std::array<float, 4> lod{};
        if (batch.lodScale > 0.0f && batch.textureQScale != 0.0f) {
            if (batch.textureQScale != logQScale) {
                logQScale = batch.textureQScale;
                log2QScale = std::log2(std::fabs(logQScale));
            }
            lod = {{batch.lodScale, 0.0f, batch.lodK - batch.lodScale * log2QScale, 0.0f}};
        } else if (batch.lodScale > 0.0f) {
            lod = {{0.0f, -batch.lodScale, batch.lodK, 0.0f}};
        }
        return lod;
    };
    const auto drawBatch = [&](const DrawBatch& batch, const SceGxmTexture* texture, const std::uint32_t* indexAt,
                               unsigned count) {
        bool constantAlpha = false;
        SceGxmFragmentProgram* program = FragmentProgram(kMainProgram, batch, constantAlpha);
        if (!program) {
            ++skippedBlends;
            return;
        }
        if (!setRaster(batch)) return;
        setProgram(program);
        const SceGxmTexture* bind = texture ? texture : &whiteTexture;
        if (bind != bound.texture) {
            sceGxmSetFragmentTexture(context, 0, bind);
            bound.texture = bind;
        }
        void* uniforms{};
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        const bool untextured = batch.untextured || !texture;
        const float mode[4] = {static_cast<float>(batch.textureFunction), static_cast<float>(batch.alphaTest),
            untextured ? 1.0f : 0.0f, batch.showcaseEnvironmentBlend ? 1.0f : 0.0f};
        const float blendValues[4] = {constantAlpha ? 1.0f : 0.0f, std::min(batch.blendConstant, 1.0f), 0.0f, 0.0f};
        const auto lod = untextured ? std::array<float, 4>{} : lodOf(batch);
        sceGxmSetUniformDataF(uniforms, modeParameter, 0, 4, mode);
        sceGxmSetUniformDataF(uniforms, blendParameter, 0, 4, blendValues);
        sceGxmSetUniformDataF(uniforms, lodParameter, 0, 4, lod.data());
        sceGxmDraw(context, batch.lines ? SCE_GXM_PRIMITIVE_LINES : SCE_GXM_PRIMITIVE_TRIANGLES,
            SCE_GXM_INDEX_FORMAT_U32, indexAt, count);
    };
    // Colour to opaque black (alpha 1, the Vulkan clear) over the whole surface; depth is
    // cleared by the surface's background value at scene start.
    const auto drawClear = [&] {
        DrawBatch clearBatch;
        clearBatch.blend = 0x00000202u; // A=0, B=0, D=Cs: source overwrite, blending off
        clearBatch.untextured = true;
        clearBatch.viewport[2] = static_cast<float>(surfaceWidth);
        clearBatch.viewport[3] = static_cast<float>(surfaceHeight);
        clearBatch.scissor[2] = static_cast<std::int32_t>(surfaceWidth);
        clearBatch.scissor[3] = static_cast<std::int32_t>(surfaceHeight);
        setStream(clearGeometry.base);
        drawBatch(clearBatch, nullptr,
            reinterpret_cast<const std::uint32_t*>(static_cast<std::uint8_t*>(clearGeometry.base) + 256), 6);
        setStream(slotBase);
    };

    // Offscreen passes first, in the PS3's order, then the screen.
    if (fits)
        for (const int pass : {8, 9, 10, 11, 12, 13, 14, 7}) {
            auto& target = offscreen[static_cast<std::size_t>(pass)];
            if (!passUsed[static_cast<std::size_t>(pass)] || !target.renderTarget) continue;
            beginScene(target.renderTarget, nullptr, &target.surface, &target.depthSurface, target.width, target.height);
            // The environment image keeps blending face patches into its previous content.
            if (!(pass == 14 && target.initialized)) drawClear();
            target.initialized = true;
            setStream(slotBase);
            for (std::size_t i = 0; i < batches.size(); ++i) {
                const auto& batch = batches[i];
                if (batch.target != pass) continue;
                const SceGxmTexture* texture = batchTextures[i];
                if (batch.sampledTarget >= 0) {
                    const auto source = static_cast<std::size_t>(batch.sampledTarget);
                    if (batch.sampledTarget < 7 || batch.sampledTarget > 14 || batch.sampledTarget == pass ||
                        !offscreen[source].initialized) {
                        ++skippedSamples;
                        continue;
                    }
                    texture = &offscreen[source].texture;
                }
                if (batch.depthPalette) continue; // fog reads the screen depth only
                if (batch.texture && !batch.untextured && !texture) continue;
                drawBatch(batch, texture, indexBase + batch.firstIndex, batch.indexCount);
            }
            sceGxmEndScene(context, nullptr, nullptr);
            ++offscreenThisPeriod;
        }

    // The screen. A fog batch ends the scene with its depth stored, and the next scene loads
    // it back; the last scene of the frame writes the slot's notification.
    const bool fog = fits && paletteCount > 0;
    beginScene(renderTarget, displaySync[backBuffer], &colorSurface[backBuffer], fog ? &depthStore : &depthSurface, kWidth,
        kHeight);
    drawClear();
    setStream(slotBase);
    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto& batch = batches[i];
            if (batch.target != 0) continue;
            if (batch.depthPalette) {
                const auto at = std::find(palettes.begin(), palettes.begin() + paletteCount, batch.depthPalette);
                if (at == palettes.begin() + paletteCount) continue;
                bool constantAlpha = false;
                SceGxmFragmentProgram* program = FragmentProgram(kFogProgram, batch, constantAlpha);
                if (!program) {
                    ++skippedBlends;
                    continue;
                }
                sceGxmEndScene(context, nullptr, nullptr);
                beginScene(renderTarget, displaySync[backBuffer], &colorSurface[backBuffer], &depthLoad, kWidth, kHeight);
                setStream(slotBase);
                ++fogSplitsThisPeriod;
                if (!setRaster(batch)) continue;
                setProgram(program);
                sceGxmSetFragmentTexture(context, 0, &depthTexture);
                sceGxmSetFragmentTexture(context, 1, &paletteTextures[static_cast<std::size_t>(at - palettes.begin())]);
                bound.texture = nullptr;
                void* uniforms{};
                sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
                const float values[4] = {batch.depthScale, constantAlpha ? 1.0f : 0.0f, std::min(batch.blendConstant, 1.0f), 0.0f};
                sceGxmSetUniformDataF(uniforms, fogParameter, 0, 4, values);
                sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, indexBase + batch.firstIndex,
                    batch.indexCount);
                continue;
            }
            const SceGxmTexture* texture = batchTextures[i];
            if (batch.sampledTarget >= 0) {
                const auto source = static_cast<std::size_t>(batch.sampledTarget);
                if (batch.sampledTarget < 7 || batch.sampledTarget > 14 || !offscreen[source].initialized) {
                    ++skippedSamples;
                    continue;
                }
                texture = &offscreen[source].texture;
            }
            if (batch.texture && !batch.untextured && !texture) continue;
            drawBatch(batch, texture, indexBase + batch.firstIndex, batch.indexCount);
        }
    SceGxmNotification done{&notifications[slot], static_cast<unsigned int>(frameNumber)};
    sceGxmEndScene(context, nullptr, &done);
    slotFrame[slot] = frameNumber;
    sceGxmPadHeartbeat(&colorSurface[backBuffer], displaySync[backBuffer]);
    DisplayData data{display[backBuffer].base};
    sceGxmDisplayQueueAddEntry(displaySync[frontBuffer], displaySync[backBuffer], &data);
    frontBuffer = backBuffer;
    backBuffer = (backBuffer + 1) % kBufferCount;
    const auto end = Clock::now();

    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    waitMs += ms(waited - start);
    buildMs += ms(built - waited);
    uploadMs += ms(uploaded - built);
    drawMs += ms(end - uploaded);
    if (lastFrame.time_since_epoch().count()) frameMs += ms(start - lastFrame);
    lastFrame = start;
    if (frameNumber % 300 == 0) {
        const auto& s = builder.Statistics();
        char detail[480];
        std::snprintf(detail, sizeof(detail),
            "frames=%llu avg_frame_ms=%.2f wait_ms=%.2f build_ms=%.2f upload_ms=%.2f submit_ms=%.2f commands=%u batches=%u "
            "triangles=%u scenes=%u fog_splits=%u offscreen=%u gpu_waits=%u skipped_passes=%u skipped_targets=%u "
            "skipped_samples=%u skipped_blends=%u overflow=%u textures=%u pool_used_kb=%u uploads=%u evictions=%u "
            "geometry_kb=%u",
            static_cast<unsigned long long>(frameNumber), frameMs / 300.0, waitMs / 300.0, buildMs / 300.0, uploadMs / 300.0,
            drawMs / 300.0, s.commands, s.batches, s.triangles, scenesThisPeriod, fogSplitsThisPeriod, offscreenThisPeriod,
            waitsThisPeriod, s.skippedPasses, s.skippedTargets, skippedSamples, skippedBlends, overflow,
            static_cast<unsigned>(textures.size()), poolUsed / 1024, uploadsThisPeriod, evictionsThisPeriod,
            (paletteStart + paletteCount * 1024u) / 1024u);
        log("gxm.stats", detail);
        buildMs = uploadMs = drawMs = frameMs = waitMs = 0;
        uploadsThisPeriod = evictionsThisPeriod = skippedSamples = skippedBlends = overflow = 0;
        scenesThisPeriod = fogSplitsThisPeriod = offscreenThisPeriod = waitsThisPeriod = 0;
    }
}

GxmDevice::GxmDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

GxmDevice::~GxmDevice()
{
    if (impl_) impl_->Shutdown();
}

std::unique_ptr<GxmDevice> GxmDevice::Create(LogFunction log)
{
    auto impl = std::make_unique<Impl>();
    impl->log = log;
    try {
        impl->Initialize();
    } catch (const std::exception& error) {
        log("gxm.unavailable", error.what());
        impl->Shutdown();
        return nullptr;
    }
    return std::unique_ptr<GxmDevice>(new GxmDevice(std::move(impl)));
}

void GxmDevice::Render(EcstasyFrame& frame) { impl_->Render(frame); }

} // namespace gxm
} // namespace render
} // namespace hp2
