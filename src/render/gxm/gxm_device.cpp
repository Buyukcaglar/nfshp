// PS Vita GXM renderer. See gxm_device.hpp.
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
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr unsigned kBufferCount = 2;
constexpr unsigned kGeometryBytes = 16u * 1024u * 1024u;   // vertices + indices of one frame
constexpr unsigned kTexturePoolBytes = 72u * 1024u * 1024u; // CDRAM for textures
constexpr const char* kShaderCache = "ux0:data/nfshp2/shaders";

// ------------------------------------------------------------------ shaders
// Pass-through vertex program: the draw list is already in clip space.
constexpr char kVertexSource[] = R"cg(
void main(float4 aPosition, float3 aTexcoord, float4 aColor,
    out float4 vPosition : POSITION, out float3 vTexcoord : TEXCOORD0, out float4 vColor : TEXCOORD1)
{
    vPosition = aPosition;
    vTexcoord = aTexcoord;
    vColor = aColor;
}
)cg";

// PS2 texture functions in the engine's 128 = 1.0 colour units (the Vulkan fragment
// shader's general path). uMode: x = TFX 0..3, y = alpha test 0/1/2, z = untextured,
// w = Select Car env-map premultiply. uBlend: x > 0.5 writes uBlend.y as alpha so that
// a GS "FIX" blend can use the SRC_ALPHA factor (GXM has no constant blend factor).
constexpr char kFragmentSource[] = R"cg(
float4 main(float3 vTexcoord : TEXCOORD0, float4 vColor : TEXCOORD1,
    uniform sampler2D uTexture : TEXUNIT0, uniform float4 uMode, uniform float4 uBlend) : COLOR
{
    float4 s = tex2D(uTexture, vTexcoord.xy / vTexcoord.z);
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

std::uint32_t Fnv1a(const void* data, std::size_t size, std::uint32_t hash = 2166136261u)
{
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

std::uint64_t Fnv1a64(const std::uint8_t* bytes, std::size_t size, std::uint64_t hash)
{
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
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

// First-fit allocator over one CDRAM block, for textures.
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
        patcherFragmentUsse, display[kBufferCount], depth, geometry, texturePool;
    unsigned fragmentUsseRingOffset{}, patcherVertexUsseOffset{}, patcherFragmentUsseOffset{};
    SceGxmColorSurface colorSurface[kBufferCount]{};
    SceGxmSyncObject* displaySync[kBufferCount]{};
    SceGxmDepthStencilSurface depthSurface{};
    unsigned backBuffer{}, frontBuffer{kBufferCount - 1};
    bool gxmInitialized{};

    std::vector<std::uint8_t> vertexGxp, fragmentGxp;
    SceGxmShaderPatcherId vertexId{}, fragmentId{};
    SceGxmVertexProgram* vertexProgram{};
    const SceGxmProgramParameter* modeParameter{};
    const SceGxmProgramParameter* blendParameter{};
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
    SceGxmTexture whiteTexture{};
    unsigned whiteOffset{};

    DrawListBuilder builder{true}; // a second core builds half of each frame
    std::uint64_t frameNumber{};
    std::uint32_t uploadsThisPeriod{}, evictionsThisPeriod{}, skippedBlends{}, skippedSamples{}, overflow{};
    double buildMs{}, uploadMs{}, drawMs{}, frameMs{};
    std::chrono::steady_clock::time_point lastFrame{};

    void Initialize();
    void Shutdown();
    SceGxmFragmentProgram* FragmentProgram(const DrawBatch& batch, bool& constantAlpha);
    SceGxmTexture* ResolveTexture(const TextureInfo& texture);
    bool Upload(const TextureInfo& texture, Texture& entry);
    void Evict(unsigned needed);
    void Render(EcstasyFrame& frame);
};

void GxmDevice::Impl::Initialize()
{
    SceGxmInitializeParams init{};
    init.flags = 0;
    init.displayQueueMaxPendingCount = kBufferCount - 1;
    init.displayQueueCallback = DisplayCallback;
    init.displayQueueCallbackDataSize = sizeof(DisplayData);
    init.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    if (sceGxmInitialize(&init) < 0) throw std::runtime_error("sceGxmInitialize failed");
    gxmInitialized = true;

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
    targetParams.scenesPerFrame = 1;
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

    // 32-bit float depth like the Vulkan backend's D32; cleared to 1.0 at scene start.
    const unsigned depthWidth = AlignUp(kWidth, SCE_GXM_TILE_SIZEX);
    const unsigned depthHeight = AlignUp(kHeight, SCE_GXM_TILE_SIZEY);
    depth = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * depthWidth * depthHeight, rw, "gxm_depth");
    if (sceGxmDepthStencilSurfaceInit(&depthSurface, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,
            depthWidth, depth.base, nullptr) < 0)
        throw std::runtime_error("sceGxmDepthStencilSurfaceInit failed");
    sceGxmDepthStencilSurfaceSetBackgroundDepth(&depthSurface, 1.0f);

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
        !AcquireShader("hp2_f", kFragmentSource, true, fragmentGxp, log))
        throw std::runtime_error("GXM shaders unavailable");
    const auto* vertexProgramGxp = reinterpret_cast<const SceGxmProgram*>(vertexGxp.data());
    const auto* fragmentProgramGxp = reinterpret_cast<const SceGxmProgram*>(fragmentGxp.data());
    if (sceGxmShaderPatcherRegisterProgram(patcher, vertexProgramGxp, &vertexId) < 0 ||
        sceGxmShaderPatcherRegisterProgram(patcher, fragmentProgramGxp, &fragmentId) < 0)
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
    if (!modeParameter || !blendParameter) throw std::runtime_error("Fragment shader lacks its uniforms");

    geometry = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kGeometryBytes, SCE_GXM_MEMORY_ATTRIB_READ,
        "gxm_geometry");
    texturePool = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, kTexturePoolBytes, rw, "gxm_textures");
    pool.Reset(texturePool.size);

    // 1x1 white texture for untextured batches (the shader ignores it but GXM needs a binding).
    if (!pool.Allocate(256, whiteOffset)) throw std::runtime_error("GXM texture pool is empty");
    auto* white = static_cast<std::uint8_t*>(texturePool.base) + whiteOffset;
    std::memset(white, 255, 256);
    sceGxmTextureInitLinear(&whiteTexture, white, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 1, 1, 0);
    poolUsed = 256;

    char detail[200];
    std::snprintf(detail, sizeof(detail), "width=%u height=%u buffers=%u texture_pool_kb=%u geometry_kb=%u", kWidth,
        kHeight, kBufferCount, kTexturePoolBytes / 1024, kGeometryBytes / 1024);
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
        sceGxmShaderPatcherDestroy(patcher);
        patcher = nullptr;
    }
    FreeGpu(texturePool);
    FreeGpu(geometry);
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

// One fragment program per blend state (GXM bakes blending into the program).
SceGxmFragmentProgram* GxmDevice::Impl::FragmentProgram(const DrawBatch& batch, bool& constantAlpha)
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
    const std::uint32_t key = blend.enabled
        ? 1u | (static_cast<std::uint32_t>(blend.source) << 1) | (static_cast<std::uint32_t>(blend.destination) << 3) |
            (static_cast<std::uint32_t>(blend.operation) << 5) | (static_cast<std::uint32_t>(blend.factor) << 7)
        : 0u;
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
    if (sceGxmShaderPatcherCreateFragmentProgram(patcher, fragmentId, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE, blend.enabled ? &info : nullptr,
            reinterpret_cast<const SceGxmProgram*>(vertexGxp.data()), &program) < 0)
        throw std::runtime_error("sceGxmShaderPatcherCreateFragmentProgram failed");
    fragmentPrograms.emplace(key, program);
    return program;
}

void GxmDevice::Impl::Evict(unsigned needed)
{
    // Least recently used first; never a texture used in the current frame.
    std::vector<std::pair<std::uint64_t, const TextureInfo*>> order;
    for (const auto& entry : textures)
        if (entry.second.bytes && entry.second.usedFrame < frameNumber) order.emplace_back(entry.second.usedFrame, entry.first);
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

bool GxmDevice::Impl::Upload(const TextureInfo& texture, Texture& entry)
{
    const auto* wire = texture.descriptor->authoredRecord;
    const auto baseBytes = static_cast<std::size_t>(ReadU32(wire + 0x44));
    std::uint32_t width{}, height{};
    const auto rgba = DecodeTextureMipRgba(texture, 0, 0, baseBytes, width, height, true);
    if (!width || !height || rgba.size() < static_cast<std::size_t>(width) * height * 4) return false;
    const unsigned stride = AlignUp(width, 8);
    const unsigned bytes = stride * height * 4;
    if (entry.bytes != bytes) {
        if (entry.bytes) {
            pool.Release(entry.offset, entry.bytes);
            poolUsed -= AlignUp(entry.bytes, 256);
            entry.bytes = 0;
        }
        unsigned offset{};
        if (!pool.Allocate(bytes, offset)) {
            Evict(bytes);
            if (!pool.Allocate(bytes, offset)) return false;
        }
        entry.offset = offset;
        entry.bytes = bytes;
        poolUsed += AlignUp(bytes, 256);
    }
    auto* destination = static_cast<std::uint8_t*>(texturePool.base) + entry.offset;
    for (std::uint32_t row = 0; row < height; ++row)
        std::memcpy(destination + static_cast<std::size_t>(row) * stride * 4, rgba.data() + static_cast<std::size_t>(row) * width * 4,
            static_cast<std::size_t>(width) * 4);
    sceGxmTextureInitLinear(&entry.gxm, destination, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, width, height, 0);
    const auto minification = wire[0x70];
    const bool linearMin = minification == 1 || minification >= 4;
    sceGxmTextureSetMinFilter(&entry.gxm, linearMin ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(&entry.gxm, wire[0x6f] ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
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

void GxmDevice::Impl::Render(EcstasyFrame& frame)
{
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    ++frameNumber;

    DrawListOptions options;
    options.width = kWidth;
    options.height = kHeight;
    // The host reports this size to the engine, so target 0 is laid out in it: logical
    // and output pixels are the same (the PC host does the same with its canvas).
    options.logicalWidth = kWidth;
    options.logicalHeight = kHeight;
    builder.Build(frame, options);
    const auto built = Clock::now();

    const auto& vertices = builder.Vertices();
    const auto& indices = builder.Indices();
    const auto& batches = builder.Batches();

    // Clear quad (4 vertices, 6 indices) goes first in the geometry block.
    const std::size_t vertexBytes = (vertices.size() + 4) * sizeof(DrawVertex);
    const std::size_t indexBytes = (indices.size() + 6) * sizeof(std::uint32_t);
    const bool fits = vertexBytes + indexBytes <= geometry.size;
    auto* vertexBase = static_cast<DrawVertex*>(geometry.base);
    auto* indexBase = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(geometry.base) + AlignUp(
        static_cast<unsigned>(fits ? vertexBytes : 4 * sizeof(DrawVertex)), 16));
    const DrawVertex clear[4] = {{{-1, -1, 1, 1}, {0, 0, 1}, {0, 0, 0, 1}}, {{1, -1, 1, 1}, {1, 0, 1}, {0, 0, 0, 1}},
        {{1, 1, 1, 1}, {1, 1, 1}, {0, 0, 0, 1}}, {{-1, 1, 1, 1}, {0, 1, 1}, {0, 0, 0, 1}}};
    std::memcpy(vertexBase, clear, sizeof(clear));
    const std::uint32_t clearIndices[6] = {0, 1, 2, 0, 2, 3};
    std::memcpy(indexBase, clearIndices, sizeof(clearIndices));
    if (fits) {
        std::memcpy(vertexBase + 4, vertices.data(), vertices.size() * sizeof(DrawVertex));
        auto* out = indexBase + 6;
        for (std::size_t i = 0; i < indices.size(); ++i) out[i] = indices[i] + 4;
    } else {
        ++overflow;
    }

    // Resolve every texture while the frame still lends its bytes.
    std::vector<SceGxmTexture*> batchTextures(batches.size(), nullptr);
    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i)
            if (batches[i].target == 0 && batches[i].sampledTarget < 0 && batches[i].texture && !batches[i].untextured)
                batchTextures[i] = ResolveTexture(*batches[i].texture);
    frame.MarkSubmitted();
    frame.Complete();
    const auto uploaded = Clock::now();

    sceGxmBeginScene(context, 0, renderTarget, nullptr, nullptr, displaySync[backBuffer], &colorSurface[backBuffer],
        &depthSurface);
    sceGxmSetVertexProgram(context, vertexProgram);
    sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
    sceGxmSetVertexStream(context, 0, vertexBase);
    sceGxmSetViewportEnable(context, SCE_GXM_VIEWPORT_ENABLED);

    const auto drawBatch = [&](const DrawBatch& batch, SceGxmTexture* texture, const std::uint32_t* indexStart,
                               unsigned count) {
        bool constantAlpha = false;
        SceGxmFragmentProgram* program = FragmentProgram(batch, constantAlpha);
        if (!program) {
            ++skippedBlends;
            return;
        }
        sceGxmSetFragmentProgram(context, program);
        const float vw = batch.viewport[2] * 0.5f, vh = batch.viewport[3] * 0.5f;
        sceGxmSetViewport(context, batch.viewport[0] + vw, vw, batch.viewport[1] + vh, vh, batch.depthRange[0],
            batch.depthRange[1] - batch.depthRange[0]);
        const int x0 = std::max(0, batch.scissor[0]), y0 = std::max(0, batch.scissor[1]);
        const int x1 = std::min<int>(kWidth, batch.scissor[0] + batch.scissor[2]);
        const int y1 = std::min<int>(kHeight, batch.scissor[1] + batch.scissor[3]);
        if (x1 <= x0 || y1 <= y0) return;
        sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, static_cast<unsigned>(x0), static_cast<unsigned>(y0),
            static_cast<unsigned>(x1 - 1), static_cast<unsigned>(y1 - 1));
        sceGxmSetFrontDepthFunc(context, batch.depthTest ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context, batch.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetFragmentTexture(context, 0, texture ? texture : &whiteTexture);
        void* uniforms{};
        sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
        const bool untextured = batch.untextured || !texture;
        const float mode[4] = {static_cast<float>(batch.textureFunction), static_cast<float>(batch.alphaTest),
            untextured ? 1.0f : 0.0f, batch.showcaseEnvironmentBlend ? 1.0f : 0.0f};
        const float blendValues[4] = {constantAlpha ? 1.0f : 0.0f, std::min(batch.blendConstant, 1.0f), 0.0f, 0.0f};
        sceGxmSetUniformDataF(uniforms, modeParameter, 0, 4, mode);
        sceGxmSetUniformDataF(uniforms, blendParameter, 0, 4, blendValues);
        sceGxmDraw(context, batch.lines ? SCE_GXM_PRIMITIVE_LINES : SCE_GXM_PRIMITIVE_TRIANGLES,
            SCE_GXM_INDEX_FORMAT_U32, indexStart, count);
    };

    // Clear colour to black, alpha 1 (the Vulkan clear); depth is cleared by the surface.
    DrawBatch clearBatch;
    clearBatch.blend = 0x00000202u;  // A=0, B=0, D=Cs: source overwrite, blending off
    clearBatch.untextured = true;
    clearBatch.viewport[2] = static_cast<float>(kWidth);
    clearBatch.viewport[3] = static_cast<float>(kHeight);
    clearBatch.scissor[2] = static_cast<std::int32_t>(kWidth);
    clearBatch.scissor[3] = static_cast<std::int32_t>(kHeight);
    drawBatch(clearBatch, nullptr, indexBase, 6);

    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto& batch = batches[i];
            if (batch.target != 0 || batch.sampledTarget >= 0 || batch.depthPalette) { // fog: not on GXM yet
                ++skippedSamples;
                continue;
            }
            if (batch.texture && !batch.untextured && !batchTextures[i]) continue;
            drawBatch(batch, batchTextures[i], indexBase + 6 + batch.firstIndex, batch.indexCount);
        }

    sceGxmEndScene(context, nullptr, nullptr);
    sceGxmPadHeartbeat(&colorSurface[backBuffer], displaySync[backBuffer]);
    DisplayData data{display[backBuffer].base};
    sceGxmDisplayQueueAddEntry(displaySync[frontBuffer], displaySync[backBuffer], &data);
    frontBuffer = backBuffer;
    backBuffer = (backBuffer + 1) % kBufferCount;
    // The geometry block and texture pool are single-buffered: wait for the GPU.
    sceGxmFinish(context);
    const auto end = Clock::now();

    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    buildMs += ms(built - start);
    uploadMs += ms(uploaded - built);
    drawMs += ms(end - uploaded);
    if (lastFrame.time_since_epoch().count()) frameMs += ms(start - lastFrame);
    lastFrame = start;
    if (frameNumber % 300 == 0) {
        const auto& s = builder.Statistics();
        char detail[400];
        std::snprintf(detail, sizeof(detail),
            "frames=%llu avg_frame_ms=%.2f build_ms=%.2f upload_ms=%.2f gpu_ms=%.2f commands=%u batches=%u "
            "triangles=%u skipped_passes=%u skipped_targets=%u skipped_samples=%u skipped_blends=%u overflow=%u "
            "textures=%u pool_used_kb=%u uploads=%u evictions=%u",
            static_cast<unsigned long long>(frameNumber), frameMs / 300.0, buildMs / 300.0, uploadMs / 300.0,
            drawMs / 300.0, s.commands, s.batches, s.triangles, s.skippedPasses, s.skippedTargets, skippedSamples,
            skippedBlends, overflow, static_cast<unsigned>(textures.size()), poolUsed / 1024, uploadsThisPeriod,
            evictionsThisPeriod);
        log("gxm.stats", detail);
        buildMs = uploadMs = drawMs = frameMs = 0;
        uploadsThisPeriod = evictionsThisPeriod = skippedSamples = skippedBlends = overflow = 0;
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
