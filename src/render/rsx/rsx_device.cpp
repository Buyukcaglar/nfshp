// PS3 RSX renderer. See rsx_device.hpp.
#include "src/render/rsx/rsx_device.hpp"

#include "src/render/common/draw_list.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/Texture.hpp"
#include "indep/inc/NativeRenderSettings.hpp"
#include "indep/inc/NativeProfile.hpp"
#include "indep/inc/NativePerfTrace.hpp"
#include "indep/inc/NativeAppend.hpp"

#include "hp2_f_program.h"
#include "hp2_fog_f_program.h"
#include "hp2_copy_f_program.h"
#include "hp2_depth_f_program.h"
#include "hp2_fxaa_f_program.h"
#include "hp2_fast0_f_program.h"
#include "hp2_fast1_f_program.h"
#include "hp2_fast2_f_program.h"
#include "hp2_lean_f_program.h"
#include "hp2_mod0_f_program.h"
#include "hp2_mod1_f_program.h"
#include "hp2_mod2_f_program.h"
#include "hp2_part0_f_program.h"
#include "hp2_part1_f_program.h"
#include "hp2_part2_f_program.h"
#include "hp2_v_program.h"

#include <ppu-asm.h>
#include <rsx/rsx.h>
#include <rsx/nv40.h> // NV40TCL_VP_UPLOAD_CONST_ID (SetConstant)
#include <sys/mutex.h>
#include <sys/systime.h>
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
std::atomic<bool> debugFilePresent{false};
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
// 0-255 as floats, for a byte's value as a float without the PPU's integer-to-float move,
// which goes through memory (a load-hit-store stall, 25 ns in rsx.bench).
struct ByteFloats {
    float value[256]{};
    constexpr ByteFloats() noexcept
    {
        for (int i = 0; i < 256; ++i) value[i] = static_cast<float>(i);
    }
};
constexpr ByteFloats kByteFloats{};
constexpr u8 kFrameLabel = 250;                     // GCM label the frame-done fence uses
constexpr u8 kBatchLabel = 251;                     // bring-up: last batch the GPU finished
// The label is written after every 32nd batch (every batch with debug flag L): a backend
// label after each of ~2,000 draws a frame cost GPU time, and a hang report only needs the
// neighbourhood.
constexpr u32 kBatchLabelStride = 32;

// Bring-up: RSX fault code from the GCM graphics handler (0 = none).
volatile u32 g_rsxFault = 0;
void GraphicsHandler(const u32 value) { g_rsxFault = value ? value : 0xffffffffu; }
// Flips the display has carried out (GCM flip handler): rsx.stats counts the frames shown and
// the vertical blanks of each period, since the render thread's frame time no longer waits
// for the blank (Flip).
std::atomic<u32> g_flipsDone{0};
void FlipHandler(const u32)
{
    const u32 ordinal = g_flipsDone.fetch_add(1, std::memory_order_relaxed) + 1u;
    // The callback ordinal is not a frame ID. Keep the callback free of GCM queries,
    // allocation and I/O; the display lane has this callback as its only writer.
    if (hp2::perf::Enabled())
        hp2::perf::Record(hp2::perf::Lane::Display, hp2::perf::Event::FlipShown, 0, ordinal);
}
constexpr unsigned kBufferCount = 3; // shown, waiting for its flip, being drawn (Flip)

std::uint32_t PerfFloatBits(double value) noexcept
{
    const float converted = static_cast<float>(value);
    std::uint32_t bits;
    std::memcpy(&bits, &converted, sizeof(bits));
    return bits;
}

unsigned AlignUp(unsigned value, unsigned alignment) { return (value + alignment - 1) & ~(alignment - 1); }

std::uint32_t ReadU32(const std::uint8_t* bytes)
{
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

// A content hash for texture change detection (equal storage, equal hash; only ever compared
// with an earlier value of itself). Eight bytes a step in four independent lanes: the bytewise
// FNV-1a this replaces took about 2 ms for each movie frame on the PPU (run 128).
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
    // RsxDevice::SetFourThree: the picture's width on the output and in the engine's square pixels.
    std::atomic<bool> fourThree{false};
    struct PictureSize {
        u32 width, logicalWidth;
    };
    PictureSize Picture(bool four) const noexcept
    {
        if (!four) return {width, width};
        const u32 square = height * 4 / 3;
        return {height > 576 ? square : width, square};
    }
    u32* color[kBufferCount]{};
    u32 colorOffset[kBufferCount]{};
    u32* depth{};
    u32 depthOffset{};
    // Tile regions 0..kBufferCount-1 hold the colour buffers and kBufferCount the depth buffer
    // (SetTiles); the buffers' sizes are whole 64 KB tile units.
    u32 colorBytes{}, depthBytes{};
    bool tilesBound{};
    void SetTiles(bool on);
    unsigned currentBuffer{};
    bool firstFlip{true};
    bool flipWaitsAfter{}; // the discipline of the last flip (rsx_debug D, Flip)
    u32 periodFlips{};     // g_flipsDone and the vertical blank count when the period began
    // Z-cull (on; rsx_debug z: off): region 0 covers the screen's depth buffer. Frames drawn
    // with it and frames that had to switch it off early (rsx.stats zcull=).
    bool zcullBound{};
    u64 zcullFrames{}, zcullBreaks{};
    u64 fxaaFrames{}; // frames filtered with FXAA (rsx.stats fxaa=)
    u64 periodBlanks{};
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
    // Vertex program constants (all float4) written straight into the command buffer: the six
    // words rsxSetVertexProgramParameter writes for a float4 (VP_UPLOAD_CONST_ID with five: the
    // register, then the values), the values stored as floats. PSL1GHT's makes two calls and
    // copies the values with integer loads, which wait for float stores still on their way (a
    // load-hit-store) when the values were just computed, as most of ours are: 82 ns a
    // constant even without that wait (rsx.bench, run 72). constantsChecked: the start-up
    // check (CheckInlineCommands) found PSL1GHT's words for every constant; inlineConstants:
    // that, and not rsx_debug i (A/B: PSL1GHT's calls, as before run 73), set every frame.
    bool constantsChecked{}, inlineConstants{};
    void SetConstant(const rsxProgramConst* constant, float x, float y, float z, float w)
    {
        ++loopConstants;
        u32* const out = context->current;
        if (!inlineConstants || out + 6 > context->end) {
            const float value[4] = {x, y, z, w};
            rsxSetVertexProgramParameter(context, vertexProgram, constant, value);
            return;
        }
        out[0] = (5u << 18) | NV40TCL_VP_UPLOAD_CONST_ID;
        out[1] = constant->index + vertexProgram->const_start;
        typedef float __attribute__((may_alias)) CommandFloat;
        auto* const values = reinterpret_cast<CommandFloat*>(out + 2);
        values[0] = x;
        values[1] = y;
        values[2] = z;
        values[3] = w;
        context->current = out + 6;
    }
    // Values in memory written well before (no store to wait for): PSL1GHT gets the pointer.
    void SetConstant(const rsxProgramConst* constant, const float* value)
    {
        if (!inlineConstants) {
            ++loopConstants;
            rsxSetVertexProgramParameter(context, vertexProgram, constant, value);
            return;
        }
        SetConstant(constant, value[0], value[1], value[2], value[3]);
    }
    void CheckInlineCommands();
    // The batch loop's other frequent commands, also written straight into the command buffer
    // (run 74): texture binds, fragment program loads and the vertex arrays. PSL1GHT's
    // functions load context->current, which the call before (or the same call, for each
    // group of words) has just stored, and on the PPU such a load waits for the store (a
    // load-hit-store): 175 ns a texture bind in rsx.bench (run 73). commandsChecked: the
    // start-up check found PSL1GHT's words for every test case (rsx.inline_commands);
    // inlineCommands: that, and not rsx_debug i (A/B, with the constants).
    bool commandsChecked{}, inlineCommands{};
    // A texture bind: the 15 words of rsxLoadTexture, rsxTextureControl (LOD 0 to 12, no
    // anisotropy), rsxTextureFilter (no bias, quincunx) and rsxTextureWrapMode (R clamped, no
    // unsigned remap or gamma, ZFUNC LESS).
    void EmitTexture(u8 unit, const gcmTexture& gcm, u8 minFilter, u8 magFilter, u8 wrapS, u8 wrapT)
    {
        u32* const out = context->current;
        if (!inlineCommands || out + 15 > context->end) {
            rsxLoadTexture(context, unit, &gcm);
            rsxTextureControl(context, unit, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
            rsxTextureFilter(context, unit, 0, minFilter, magFilter, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
            rsxTextureWrapMode(context, unit, wrapS, wrapT, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
            return;
        }
        constexpr u32 kOne = 1u << 18, kTwo = 2u << 18; // method headers: one or two words follow
        const u32 index = unit;
        out[0] = kTwo | NV40TCL_TEX_OFFSET(index);
        out[1] = gcm.offset;
        out[2] = (static_cast<u32>(gcm.location) + 1u) | (static_cast<u32>(gcm.cubemap) << 2) |
            (static_cast<u32>(gcm.dimension) << NV40TCL_TEX_FORMAT_DIMS_SHIFT) |
            (static_cast<u32>(gcm.format) << NV40TCL_TEX_FORMAT_FORMAT_SHIFT) |
            (static_cast<u32>(gcm.mipmap) << NV40TCL_TEX_FORMAT_MIPMAP_COUNT_SHIFT) | NV40TCL_TEX_FORMAT_NO_BORDER | 0x8000u;
        out[3] = kOne | NV40TCL_TEX_SWIZZLE(index);
        out[4] = gcm.remap;
        out[5] = kOne | NV40TCL_TEX_SIZE0(index);
        out[6] = (static_cast<u32>(gcm.width) << NV40TCL_TEX_SIZE0_W_SHIFT) | gcm.height;
        out[7] = kOne | NV40TCL_TEX_SIZE1(index);
        out[8] = (static_cast<u32>(gcm.depth) << NV40TCL_TEX_SIZE1_DEPTH_SHIFT) | gcm.pitch;
        out[9] = kOne | NV40TCL_TEX_ENABLE(index);
        out[10] = (static_cast<u32>(GCM_TRUE) << NV40TCL_TEX_ENABLE_SHIFT) | ((0u << 8) << NV40TCL_TEX_MINLOD_SHIFT) |
            ((12u << 8) << NV40TCL_TEX_MAXLOD_SHIFT) |
            (static_cast<u32>(GCM_TEXTURE_MAX_ANISO_1) << NV40TCL_TEX_MAXANISO_SHIFT);
        out[11] = kOne | NV40TCL_TEX_FILTER(index);
        out[12] = (static_cast<u32>(magFilter) << NV40TCL_TEX_FILTER_MAG_SHIFT) |
            (static_cast<u32>(minFilter) << NV40TCL_TEX_FILTER_MIN_SHIFT) |
            (static_cast<u32>(GCM_TEXTURE_CONVOLUTION_QUINCUNX) << NV40TCL_TEX_FILTER_CONV_SHIFT);
        out[13] = kOne | NV40TCL_TEX_WRAP(index);
        out[14] = (static_cast<u32>(wrapS) << NV40TCL_TEX_WRAP_S_SHIFT) | (static_cast<u32>(wrapT) << NV40TCL_TEX_WRAP_T_SHIFT) |
            (static_cast<u32>(GCM_TEXTURE_CLAMP_TO_EDGE) << NV40TCL_TEX_WRAP_R_SHIFT) |
            (static_cast<u32>(GCM_TEXTURE_ZFUNC_LESS) << NV40TCL_TEX_ZFUNC_SHIFT);
        context->current = out + 15;
    }
    // A fragment program load (in RSX memory): rsxLoadFragmentProgramLocation's FP_ADDRESS, a
    // TEX_COORD_CONTROL for each texture coordinate set the program reads, and FP_CONTROL.
    void EmitFragmentProgram(const rsxFragmentProgram* program, u32 offset)
    {
        u32* out = context->current;
        if (!inlineCommands || out + 36 > context->end) {
            rsxLoadFragmentProgramLocation(context, program, offset, GCM_LOCATION_RSX);
            return;
        }
        out[0] = (1u << 18) | NV40TCL_FP_ADDRESS;
        out[1] = (static_cast<u32>(GCM_LOCATION_RSX) + 1u) | (offset & 0x1fffffffu);
        out += 2;
        u32 texcoords = program->texcoords, texcoord2D = program->texcoord2D, texcoord3D = program->texcoord3D;
        for (u32 set = 0; texcoords; ++set) {
            if (texcoords & 1u) {
                out[0] = (1u << 18) | NV40TCL_TEX_COORD_CONTROL(set);
                out[1] = ((texcoord3D & 1u) << 4) | (texcoord2D & 1u);
                out += 2;
            }
            texcoords >>= 1;
            texcoord2D >>= 1;
            texcoord3D >>= 1;
        }
        const u32 registers = program->num_regs > 2 ? program->num_regs : 2u;
        out[0] = (1u << 18) | NV40TCL_FP_CONTROL;
        out[1] = program->fp_control | (registers << NV40TCL_FP_CONTROL_TEMP_COUNT_SHIFT) | (1u << 10);
        context->current = out + 2;
    }
    // A vertex attribute's array: rsxBindVertexArrayAttrib's VTXFMT and VTXBUF_ADDRESS (no
    // frequency divider), into out; returns the end.
    static u32* VertexArrayWords(u32* out, u8 attribute, u32 offset, u8 stride, u8 elements, u8 type, u8 location)
    {
        out[0] = (1u << 18) | NV40TCL_VTXFMT(attribute);
        out[1] = (static_cast<u32>(stride) << NV40TCL_VTXFMT_STRIDE_SHIFT) |
            (static_cast<u32>(elements) << NV40TCL_VTXFMT_SIZE_SHIFT) | type;
        out[2] = (1u << 18) | NV40TCL_VTXBUF_ADDRESS(attribute);
        out[3] = (static_cast<u32>(location) << 31) | offset;
        return out + 4;
    }
    void EmitVertexArray(u8 attribute, u32 offset, u8 stride, u8 elements, u8 type)
    {
        u32* const out = context->current;
        if (!inlineCommands || out + 4 > context->end) {
            rsxBindVertexArrayAttrib(context, attribute, 0, offset, stride, elements, type, GCM_LOCATION_RSX);
            return;
        }
        context->current = VertexArrayWords(out, attribute, offset, stride, elements, type, GCM_LOCATION_RSX);
    }
    // The same bits in n floats (word loads: no alignment needed beyond the floats').
    static bool SameBits(const float* a, const float* b, std::size_t n)
    {
        std::uint32_t diff = 0;
        for (std::size_t k = 0; k < n; ++k) {
            std::uint32_t x, y;
            std::memcpy(&x, a + k, sizeof(x));
            std::memcpy(&y, b + k, sizeof(y));
            diff |= x ^ y;
        }
        return diff == 0;
    }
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
    // Fragment programs besides hp2_f.fcg and the fog one, ucode in RSX memory. The draws
    // whose mode allows it use hp2_mod{0,1,2}_f.fcg (modulate, by alpha test): 16 to 23
    // instructions instead of hp2_f.fcg's 71, which is where the main view's GPU time went
    // (run 60). leanFragment: the GPU cost experiment rsx_debug q (hp2_lean_f.fcg).
    struct ExtraFragment {
        const rsxFragmentProgram* program{};
        u32* ucode{};
        u32 offset{};
    };
    ExtraFragment leanFragment;
    std::array<ExtraFragment, 3> modulateFragments;
    // Graphics: Performance (hp2::GraphicsPerformance: the player's choice, or rsx_debug 0 for
    // an A/B in one race): those draws use hp2_fast{0,1,2}_f.fcg, where the RSX picks the mip level from the
    // screen derivatives instead of the GS rule (9 to 12 instructions and 2 registers against
    // 16 to 19 and 3).
    std::array<ExtraFragment, 3> fastFragments;
    // Particle draws with such a mode use hp2_part{0,1,2}_f.fcg instead (rsx_debug p: the
    // modulate ones): the same result without the level-of-detail arithmetic, since every
    // particle quad has w = 1 and q = 1.
    std::array<ExtraFragment, 3> particleFragments;
    // sampled: the program samples uTexture, which must be on textureUnit; false for one that
    // samples nothing (hp2_depth_f.fcg).
    void LoadExtraFragment(const void* blob, ExtraFragment& out, const char* name, bool sampled = true);
    std::uint64_t residentTriangles{};
    // Draws per fragment program (hp2_mod0/1/2_f.fcg, hp2_f.fcg, hp2_part0/1/2_f.fcg) and, for
    // hp2_f.fcg, per mode (texture function * 1000 + alpha test * 100 + untextured * 10 +
    // premultiply/view).
    std::array<std::uint64_t, 5> fragmentDraws{};
    // hp2_f.fcg's modes, tallied on one frame in 16 (modeFrames of them in the period): the
    // key's four float-to-integer conversions each pass through memory on the PPU, and the
    // map lookup follows pointers, on every general batch of every frame before run 74.
    std::map<int, std::uint64_t> generalModes;
    unsigned modeFrames{};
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
        // Textures whose content changes while in use (movies): a second block of the same
        // size. Each new picture goes to the block the frame on the RSX does not read, so the
        // upload need not wait for it (run 129). Freed with memory, counted in textureBytes.
        std::uint8_t* spare{};
        unsigned bytes{};
        gcmTexture gcm{};
        u8 minFilter{GCM_TEXTURE_NEAREST}, magFilter{GCM_TEXTURE_NEAREST};
        u8 wrapS{GCM_TEXTURE_CLAMP_TO_EDGE}, wrapT{GCM_TEXTURE_CLAMP_TO_EDGE};
        // The smallest alpha byte of every uploaded level (0..255): above 0, no filtered sample
        // of it has alpha 0 (OpaqueAlphaTest).
        u8 minAlpha{};
        float zeroAlphaShare{}; // level 0's texels with alpha 0, as a share (diagnostics)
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
    // This frame's ResolveTexture results by TextureInfo: within a frame a texture resolves to
    // the same entry every time (Evict never takes one the frame uses), so a texture drawn
    // again skips the lookup and its checks. Direct-mapped; a slot of an older frame is empty.
    struct ResolvedSlot {
        const TextureInfo* info{};
        Texture* texture{};
        std::uint64_t frame{};
    };
    std::array<ResolvedSlot, 512> resolvedSlots{};
    // Each target's batches in frame order, rebuilt every frame (rsx_debug E: every pass
    // scans all the batches, as before).
    std::array<std::vector<u32>, 15> passBatches;
    unsigned textureBytes{};
    std::vector<std::uint8_t> textureStaging; // cached memory: RSX memory is written only by memcpy
    unsigned reuploadLogs{};                  // rsx.reupload lines left this period
    unsigned mipFailureLogs{8};               // rsx.mip_failed lines left
    std::vector<u32> swizzleX, swizzleY;      // Upload: swizzled offset bits of each column and row
    Texture white;
    // FXAA (hp2_fxaa_f.fcg; rsx_debug e: off). On a frame that marks where its HUD starts
    // (EcstasyFrame::MarkOverlayStart), the screen pass draws its 3D image into sceneColor,
    // and one screen triangle filters that into the display buffer, which the HUD then draws
    // on. sceneColor is laid out like a display buffer (a tile region); sceneTexture reads it
    // with bilinear filtering.
    ExtraFragment fxaaFragment;
    // Smoke and dust at 1080p (rsx_debug 3: off, the full-resolution draws as before): runs of
    // blended particle batches of the screen pass are drawn into a half-size layer against a
    // half-size copy of the depth buffer, then hp2_copy_f.fcg blends the layer over the
    // screen (screen * layer.a + layer.rgb). The layer starts each run as (0, 0, 0, 1); each
    // draw blends its colour as it would into the screen and multiplies the layer's alpha by
    // its destination factor, so the composite equals drawing the run at full size, at a
    // quarter of the pixels. Batches whose blend reads destination alpha or subtracts, that
    // write depth or sample a target are drawn at full size, and end the run before them, so
    // the frame's draw order is kept. FXAA is off at 1080p (rsx_debug 2: on).
    struct ParticleLayer {
        u32 width{}, height{}, pitch{}, bytes{};
        std::uint8_t* color{};
        std::uint8_t* depth{};
        u32 colorOffset{}, depthOffset{};
        Texture texture;
    } particleLayer;
    ExtraFragment copyFragment;
    ExtraFragment depthFragment; // hp2_depth_f.fcg: the depth pre-pass (rsx_debug 4)
    u64 prepassDraws{}, prepassFrames{};
    u64 alphaNoops{}; // alpha-tested draws drawn without the test, as it never discards (alpha_noop=)
    // Screen-pass alpha-tested draws that keep the test, by the first reason (alpha_keep=):
    // 0 a test other than 1 and 2, 1 not resident, 2 no texture/untextured/not modulate/
    // showcase, 3 a texel with alpha 0, 4 reflection or alphaScale 0, 5 the smallest alpha
    // may fall below the limit (rsx.texture_alpha counts the textures with alpha-0 texels).
    std::array<u64, 6> alphaKeeps{};
    // Screen-pass batches the pre-pass leaves out, by reason (prepass_skip=): 0 alpha test
    // (without rsx_debug 5), 1 blended, 2 no depth test or write, 3 particle/lines/sampled
    // target/showcase, 4 other; and where it stopped (prepass_stop=): 0 the pass's end, 1 fog,
    // 2 HUD, 3 a depth write without a test.
    std::array<u64, 5> prepassSkips{};
    std::array<u64, 4> prepassStops{};
    u64 layerRuns{}, layerBatches{}, layerFallbacks{}; // rsx.stats half_particles=runs/batches/full
    // Why particle batches of the screen pass stayed full size (rsx.stats half_reject=): blend
    // not reducible, not an add, reads destination alpha, writes depth, samples a target,
    // other (lines, resident, depth palette, Select Car blend).
    std::array<u64, 6> layerRejects{};
    u64 layerSmallRuns{}; // runs of eligible batches drawn at full size (too few pixels), half_small=
    u32* sceneColor{};
    u32 sceneOffset{};
    Texture sceneTexture;
    void WriteFxaaTriangle(std::size_t vertexByte, std::size_t indexByte);

    std::string screenshotPath;
    std::string debugFlags; // bring-up switches from USRDIR/rsx_debug.txt
    // The same switches, a bit for each character (Debug). The batch loop asks for about 15
    // of them a batch: a search of the string for each cost about 0.7 us a batch whenever the
    // file existed (run 72), so every flagged A/B run was slower than the game itself.
    std::array<std::uint64_t, 2> debugMask{};
    void SetDebugFlags(const std::string& flags)
    {
        debugFlags = flags;
        debugMask = {};
        for (const unsigned char c : flags)
            if (c < 128) debugMask[c >> 6] |= std::uint64_t{1} << (c & 63);
        inlineConstants = constantsChecked && !Debug('i');
        inlineCommands = commandsChecked && !Debug('i');
    }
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
    // The last frame's commands, posed strips and world polygons, from its retirement until the
    // end of its Render (run 83), where they are released, after the flip.
    EcstasyFrame::RetiredStorage retiredFrame;
    unsigned fragmentBytes{};
    bool overlapLogged{}, ucodeLogged{};
    void CheckAllocation(const void* memory, unsigned bytes);
    // The A/B test switches (NativeProfile.hpp) from the flags: X alternates them per frame.
    void ApplyTestSwitches() const
    {
        const bool alternate = Debug('X');
        hp2::hp2AbAlternate.store(alternate, std::memory_order_relaxed);
        const auto mode = [&](char letter) { return Debug(letter) ? (alternate ? 2 : 1) : 0; };
        hp2::hp2TestModes[hp2::kTestPlainAppend].store(mode('Z'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestNoPrefetch].store(mode('Y'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestPlainRelease].store(mode('U'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestNoMirror].store(mode('Q'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestNoEnvironment].store(mode('K'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestEarlyRelease].store(mode('B'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestPpuParticles].store(mode('J'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestParticleCheck].store(mode('F'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestNoDrawDigest].store(mode('I'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestDrawDigestCheck].store(mode('l'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestPpuParticleStep].store(mode('S'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestParticleStepCheck].store(mode('s'), std::memory_order_relaxed);
        hp2::hp2TestModes[hp2::kTestPerformance].store(mode('0'), std::memory_order_relaxed);
    }
    bool Debug(char flag) const
    {
        const auto c = static_cast<unsigned char>(flag);
        return c < 128 && ((debugMask[c >> 6] >> (c & 63)) & 1u) != 0;
    }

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
    unsigned frameBatches{}; // the batches of the frame being drawn (lastBatches is empty without L or n)

    // rsx.loop (run 72): the batch loop's timebase ticks and drawn batches, every frame; with
    // rsx_debug h, the ticks of its phases for each drawn batch. A batch that takes longer
    // than kLoopGapTicks is a gap instead (the render thread lost its hardware thread), so
    // the phases are the loop's own work.
    static constexpr unsigned kLoopPhases = 5; // checks, state, texture, resident, draw
    static constexpr std::uint64_t kLoopGapTicks = 1596; // 20 us of the 79.8 MHz timebase
    std::uint64_t loopTicks{}, loopDrawn{}, loopTimed{}, loopOtherTicks{}, loopGaps{}, loopGapTicks{};
    // Commands behind the batch loop's cost (rsx.loop, a drawn batch each): texture binds,
    // fragment program loads, vertex constants.
    std::uint64_t loopBinds{}, loopPrograms{}, loopConstants{}, loopArrays{};
    std::array<std::uint64_t, kLoopPhases> loopPhaseTicks{};
    void Benchmark(); // rsx.bench: the cost of the loop's building blocks, once at start-up

    DrawListBuilder builder{true}; // second PPU hardware thread builds half of each frame
    bool builderConfigured{};
    std::uint64_t frameNumber{};
    unsigned plainChecks = 8;          // Upload: plain-path uploads still compared with the general path
    std::uint32_t alternateUploads{}; // uploads into a texture's other block, without a GPU wait
    std::uint32_t uploadsThisPeriod{}, evictionsThisPeriod{}, skippedBlends{}, skippedSamples{}, overflow{},
        missingTextures{};
    double buildMs{}, uploadMs{}, submitMs{}, frameMs{}, waitMs{};
    unsigned periodFrames{};
    std::chrono::steady_clock::time_point periodStart{};
    std::chrono::steady_clock::time_point lastFrame{};
    // Opt-in trace state belongs to the current render invocation. Counters below
    // describe this frame, independently of the five-second aggregate reset.
    bool traceOn{}, traceRetired{};
    std::uint64_t traceFrame{}, traceTimingFrame{}, traceLastFlush{}, traceMaxFlushGap{};
    std::uint32_t traceUploadedBytes{}, traceEvictedBytes{}, traceResidentBytes{};
    std::uint32_t traceFlushes{}, traceEmptySupply{}, traceFlipOrdinal{};
    void TraceSupply();
    void TraceConfig() const;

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
    // The last slot is kept for the frame's end (StampFrameEnd), so total_ms is the whole
    // frame even when a frame has more stamps than slots: the time after the last stamp that
    // fitted is charged to `rest`.
    static constexpr unsigned kTimingSlots = 2000;
    static constexpr unsigned kTimingInterval = 150;
    static constexpr u16 kCostFog = 100, kCostFxaa = 101, kCostClear = 110, kCostPassSetup = 111, kCostPassEnd = 112, kCostRest = 113,
                         kCostLayerDepth = 114, kCostLayerComposite = 115, kCostLayerDraw = 116, kCostPrepass = 117,
                         kCostStart = 0xffff;
    bool timingFrame{}, timingPending{}, timingTruncated{};
    unsigned timingCount{};
    std::array<u16, kTimingSlots> timingCategory{};
    void Stamp(u16 category)
    {
        if (!timingFrame) return;
        if (timingCount >= kTimingSlots - 1) {
            timingTruncated = true;
            return;
        }
        WriteStamp(category);
    }
    void StampFrameEnd()
    {
        CloseRun();
        if (timingFrame && timingCount > 0) {
            WriteStamp(kCostRest);
            rsxSetZPixelCountEnable(context, GCM_FALSE);
        }
    }
    // Draws are timed in runs: consecutive draws of one category share the stamp written just
    // before the first draw of another category (TimeDraw) or at the pass's end (CloseRun), so
    // a frame of 3,000-5,000 draws fits the slots and the blended particles, drawn last, are
    // timed too instead of falling into `rest`. timingDraws counts the draws per category.
    u16 runCategory{};
    bool runOpen{};
    std::array<u32, 15 * 128> timingDraws{};
    // Particle quads of the timed frame and the screen pixels their bounding boxes cover
    // inside the scissor: with p0:particle's time, whether particles are bound by fill or by
    // their fragment program.
    u32 timingParticleQuads{};
    double timingParticlePixels{};
    // Of those, the quads whose centre is off the viewport (drawn only with rsx_debug c, which
    // keeps them; by default the game culls them as PAL does) and their pixels.
    u32 timingParticleOffCentre{};
    double timingParticleOffCentrePixels{};
    void TimeDraw(u16 category)
    {
        if (!timingFrame) return;
        if (runOpen && runCategory != category) Stamp(runCategory);
        runCategory = category;
        runOpen = true;
        if (category < timingDraws.size()) ++timingDraws[category];
    }
    void CloseRun()
    {
        if (!runOpen) return;
        runOpen = false;
        Stamp(runCategory);
    }
    void WriteStamp(u16 category)
    {
        if (timingCount == 0) {
            // Each report also carries the samples that passed the depth and stencil tests since
            // this clear: per category, the pixels drawn (overdraw), read by ReadGpuTiming.
            rsxSetZPixelCountEnable(context, GCM_TRUE);
            rsxSetClearReport(context, GCM_ZPASS_PIXEL_CNT);
        }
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
    bool Upload(const TextureInfo& texture, Texture& entry, bool alternate);
    void FreeTexture(Texture& entry); // its blocks (memory and spare); the GPU must be idle
    void DropTextures();
    void Evict(unsigned needed);
    Texture* ResolveTexture(const TextureInfo& texture);
    void BindTexture(const Texture& texture, bool interfaceFilter);
    void WriteScreenshot();
    void DrawTestPattern(unsigned byteOffset); // bring-up: known colours through every shader path
    Texture testTexture;
    void Render(EcstasyFrame& frame, std::uint64_t traceTicket);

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
    std::uint64_t pendingTraceTicket{};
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
    // 1080p is the target; 720p, 480p and then 576 lines are taken only where the display does not offer
    // the mode before them (owner's rule: no test or benchmark starts below 1080p).
    struct Mode {
        u8 id;
        unsigned lines;
    };
    // 576 is all that a PAL TV on the standard-definition output offers.
    static const Mode modes[] = {{static_cast<u8>(VIDEO_RESOLUTION_1080), 1080},
        {static_cast<u8>(VIDEO_RESOLUTION_720), 720}, {static_cast<u8>(VIDEO_RESOLUTION_480), 480},
        {static_cast<u8>(VIDEO_RESOLUTION_576), 576}};
    videoResolution resolution{};
    u8 chosen = 0;
    char offered[96]{};
    int length = 0;
    for (const Mode& mode : modes) {
        const int available = videoGetResolutionAvailability(VIDEO_PRIMARY, mode.id, VIDEO_ASPECT_AUTO, 0);
        if (length < static_cast<int>(sizeof(offered)))
            length += std::snprintf(offered + length, sizeof(offered) - static_cast<std::size_t>(length), "%s%u=%d",
                length ? " " : "", mode.lines, available);
        if (chosen || available != 1) continue;
        if (videoGetResolution(mode.id, &resolution) == 0) chosen = mode.id;
    }
    if (!chosen) throw std::runtime_error("No usable video resolution (1080p, 720p, 480 or 576 lines)");
    videoConfiguration config{};
    config.resolution = chosen;
    config.format = VIDEO_BUFFER_FORMAT_XRGB;
    config.aspect = VIDEO_ASPECT_AUTO;
    // The scan-out reads the display buffers with this pitch: it has to be the buffers' own
    // (the tiled pitch, 8192 bytes at 1920 wide; at 1280 it equals width * 4).
    colorPitch = gcmGetTiledPitchSize(static_cast<u32>(resolution.width) * 4);
    if (colorPitch < static_cast<u32>(resolution.width) * 4) colorPitch = static_cast<u32>(resolution.width) * 4;
    config.pitch = colorPitch;
    if (videoConfigure(VIDEO_PRIMARY, &config, nullptr, 0) != 0) throw std::runtime_error("videoConfigure failed");
    width = resolution.width;
    height = resolution.height;
    char detail[200];
    std::snprintf(detail, sizeof(detail), "width=%u height=%u pitch=%u offered: %s",
        static_cast<unsigned>(width), static_cast<unsigned>(height), static_cast<unsigned>(colorPitch), offered);
    log("rsx.video_mode", detail);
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
                frameBatches, Debug('L') ? 1u : kBatchLabelStride);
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
    gcmSetFlipHandler(FlipHandler);
    if (std::FILE* flags = std::fopen(kDebugFile, "r")) {
        char text[32]{};
        if (std::fgets(text, sizeof(text), flags)) SetDebugFlags(text);
        std::fclose(flags);
        log("rsx.debug_flags", debugFlags.c_str());
    }
    materializeOrder.store(debugFlags.find('M') != std::string::npos, std::memory_order_relaxed);
    ApplyBoundsMode();
    // c: keep the particles whose centre is off screen (the PC behaviour; A/B).
    hp2::nativeParticleCenterCull.store(debugFlags.find('c') == std::string::npos, std::memory_order_relaxed);
    // j: the scene jobs (particle projection, model capture, scenery) run on the calling thread.
    hp2::nativeSceneSerialJobs.store(debugFlags.find('j') != std::string::npos, std::memory_order_relaxed);
    // y: catch-up captures that are never drawn do all of a capture's work (A/B, run 69).
    hp2::testFullCatchUpCaptures.store(debugFlags.find('y') != std::string::npos, std::memory_order_relaxed);
    // m: the audio device lock also takes a kernel mutex, as before run 72 (A/B).
    hp2::testAudioKernelLock.store(debugFlags.find('m') != std::string::npos, std::memory_order_relaxed);
    hp2::testGeneralMixer.store(debugFlags.find('o') != std::string::npos, std::memory_order_relaxed);
    hp2::testMixerCheck.store(debugFlags.find('A') != std::string::npos, std::memory_order_relaxed);
    ApplyTestSwitches();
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

    // The buffers are laid out so that they can be tile regions (SetTiles): a pitch the tile
    // hardware takes (gcmGetTiledPitchSize: 5120 bytes at 1280 wide, 8192 at 1920), whole 32-row
    // tile heights, 64 KB boundaries and sizes.
    // ConfigureVideo chose colorPitch (width * 4 where no tiled pitch fits: SetTiles declines).
    depthPitch = colorPitch;
    colorBytes = AlignUp(AlignUp(height, GCM_TILE_LOCAL_ALIGN_HEIGHT) * colorPitch, GCM_TILE_ALIGN_SIZE);
    for (unsigned i = 0; i < kBufferCount; ++i) {
        color[i] = static_cast<u32*>(rsxMemalign(GCM_TILE_ALIGN_OFFSET, colorBytes));
        if (!color[i]) throw std::runtime_error("RSX colour buffer allocation failed");
        std::memset(color[i], 0, colorBytes);
        rsxAddressToOffset(color[i], &colorOffset[i]);
        gcmSetDisplayBuffer(static_cast<u8>(i), colorOffset[i], colorPitch, width, height);
    }
    // Z-cull wants the buffer on a 4 KB boundary (64 KB here) and covers whole 64x64 blocks.
    const u32 zcullWidth = AlignUp(width, GCM_ZCULL_ALIGN_WIDTH), zcullHeight = AlignUp(height, GCM_ZCULL_ALIGN_HEIGHT);
    depthBytes = AlignUp(zcullHeight * depthPitch, GCM_TILE_ALIGN_SIZE);
    depth = static_cast<u32*>(rsxMemalign(GCM_TILE_ALIGN_OFFSET, depthBytes));
    if (!depth) throw std::runtime_error("RSX depth buffer allocation failed");
    rsxAddressToOffset(depth, &depthOffset);
    // FXAA's scene image, laid out like a display buffer. Without the memory there is no FXAA.
    sceneColor = static_cast<u32*>(rsxMemalign(GCM_TILE_ALIGN_OFFSET, colorBytes));
    if (sceneColor) rsxAddressToOffset(sceneColor, &sceneOffset);
    else log("rsx.fxaa", "unavailable: no RSX memory for the scene image");
    // The particle layer (ParticleLayer), laid out for tile regions like the screen buffers.
    if (height >= 1080) {
        auto& layer = particleLayer;
        layer.width = (width + 1) / 2;
        layer.height = (height + 1) / 2;
        layer.pitch = gcmGetTiledPitchSize(layer.width * 4);
        if (layer.pitch < layer.width * 4) layer.pitch = AlignUp(layer.width * 4, 64);
        layer.bytes = AlignUp(AlignUp(layer.height, GCM_TILE_LOCAL_ALIGN_HEIGHT) * layer.pitch, GCM_TILE_ALIGN_SIZE);
        layer.color = static_cast<std::uint8_t*>(rsxMemalign(GCM_TILE_ALIGN_OFFSET, layer.bytes));
        layer.depth = static_cast<std::uint8_t*>(rsxMemalign(GCM_TILE_ALIGN_OFFSET, layer.bytes));
        if (!layer.color || !layer.depth) {
            if (layer.color) rsxFree(layer.color);
            if (layer.depth) rsxFree(layer.depth);
            layer = ParticleLayer{};
            log("rsx.particle_layer", "unavailable: no RSX memory");
        } else {
            rsxAddressToOffset(layer.color, &layer.colorOffset);
            rsxAddressToOffset(layer.depth, &layer.depthOffset);
        }
    }
    SetTiles(debugFlags.find('N') == std::string::npos);
    zcullBound = gcmBindZcull(0, depthOffset, zcullWidth, zcullHeight, 0, GCM_ZCULL_Z24S8, GCM_SURFACE_CENTER_1,
        GCM_ZCULL_LESS, GCM_ZCULL_LONES, GCM_SCULL_SFUNC_ALWAYS, 0, 0xff) == 0;
    if (!zcullBound) log("rsx.zcull", "unavailable");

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
    LoadExtraFragment(hp2_lean_f_program, leanFragment, "hp2_lean_f");
    LoadExtraFragment(hp2_mod0_f_program, modulateFragments[0], "hp2_mod0_f");
    LoadExtraFragment(hp2_mod1_f_program, modulateFragments[1], "hp2_mod1_f");
    LoadExtraFragment(hp2_mod2_f_program, modulateFragments[2], "hp2_mod2_f");
    LoadExtraFragment(hp2_fast0_f_program, fastFragments[0], "hp2_fast0_f");
    LoadExtraFragment(hp2_fast1_f_program, fastFragments[1], "hp2_fast1_f");
    LoadExtraFragment(hp2_fast2_f_program, fastFragments[2], "hp2_fast2_f");
    LoadExtraFragment(hp2_part0_f_program, particleFragments[0], "hp2_part0_f");
    LoadExtraFragment(hp2_part1_f_program, particleFragments[1], "hp2_part1_f");
    LoadExtraFragment(hp2_part2_f_program, particleFragments[2], "hp2_part2_f");
    LoadExtraFragment(hp2_fxaa_f_program, fxaaFragment, "hp2_fxaa_f");
    if (!fxaaFragment.ucode) log("rsx.fxaa", "unavailable: hp2_fxaa_f.fcg did not load");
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
    // FXAA's view of the scene image: bilinear, clamped at the screen's edges.
    sceneTexture.gcm = white.gcm;
    sceneTexture.gcm.width = static_cast<u16>(width);
    sceneTexture.gcm.height = static_cast<u16>(height);
    sceneTexture.gcm.pitch = colorPitch;
    sceneTexture.gcm.offset = sceneOffset;
    sceneTexture.minFilter = sceneTexture.magFilter = GCM_TEXTURE_LINEAR;

    LoadExtraFragment(hp2_copy_f_program, copyFragment, "hp2_copy_f");
    LoadExtraFragment(hp2_depth_f_program, depthFragment, "hp2_depth_f", false);
    if (particleLayer.color) {
        auto& layer = particleLayer;
        {
            layer.texture.gcm = white.gcm;
            layer.texture.gcm.width = static_cast<u16>(layer.width);
            layer.texture.gcm.height = static_cast<u16>(layer.height);
            layer.texture.gcm.pitch = layer.pitch;
            layer.texture.gcm.offset = layer.colorOffset;
            layer.texture.minFilter = layer.texture.magFilter = GCM_TEXTURE_LINEAR;
            char layerDetail[96];
            std::snprintf(layerDetail, sizeof(layerDetail), "size=%ux%u pitch=%u bytes=%u", layer.width, layer.height,
                layer.pitch, layer.bytes * 2);
            log("rsx.particle_layer", layerDetail);
        }
    }

    SetRenderTarget(currentBuffer);
    Benchmark();
    CheckInlineCommands();
    loopBinds = loopPrograms = loopConstants = loopArrays = 0; // the bench's and the check's
    char detail[200];
    std::snprintf(detail, sizeof(detail), "width=%u height=%u buffers=%u texture_budget_kb=%u geometry_kb=%u",
        static_cast<unsigned>(width), static_cast<unsigned>(height), kBufferCount, kTextureBudget / 1024,
        kGeometryBytes / 1024);
    log("rsx.ready", detail);
}

// rsx.bench (run 72): what the batch loop's building blocks cost on this PPU, measured once at
// start-up. The commands go after the context's current position and are dropped again
// (current is put back): the RSX never fetches them, since the put pointer does not move.
void RsxDevice::Impl::Benchmark()
{
    const double nsPerTick = 1e9 / static_cast<double>(sysGetTimebaseFrequency());
    u32* const saved = context->current;
    constexpr unsigned kCalls = 10000;
    const auto time = [&](auto&& body) {
        const std::uint64_t begin = __builtin_ppc_get_timebase();
        body();
        const std::uint64_t ticks = __builtin_ppc_get_timebase() - begin;
        context->current = saved;
        return static_cast<double>(ticks) * nsPerTick;
    };
    volatile std::uint64_t sink = 0;
    const double timebase = time([&] {
        std::uint64_t sum = 0;
        for (unsigned k = 0; k < kCalls; ++k) sum += __builtin_ppc_get_timebase();
        sink = sum;
    }) / kCalls;
    // Word stores into 1 MB, twice the L2, so each line misses: the command buffer (mapped
    // for the RSX) against the heap. The first pass of each only touches the memory.
    constexpr unsigned kWords = 256u * 1024u;
    std::vector<u32> heap(kWords);
    const auto fill = [](volatile u32* to) {
        for (unsigned k = 0; k < kWords; ++k) to[k] = k;
    };
    fill(saved);
    fill(heap.data());
    const double commandPerKb = time([&] { fill(saved); }) / 1024.0;
    const double heapPerKb = time([&] { fill(heap.data()); }) / 1024.0;
    static const float kValue[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    const double vertexParameter = time([&] {
        for (unsigned k = 0; k < kCalls; ++k) rsxSetVertexProgramParameter(context, vertexProgram, modeConstant, kValue);
    }) / kCalls;
    // The same constant through SetConstant's inline path (CheckInlineCommands runs later).
    const bool inlineWas = inlineConstants;
    inlineConstants = true;
    const double vertexInline = time([&] {
        for (unsigned k = 0; k < kCalls; ++k) SetConstant(modeConstant, kValue);
    }) / kCalls;
    inlineConstants = inlineWas;
    const bool texturesWere = inlineCommands;
    inlineCommands = false;
    const double bindTexture = time([&] {
        for (unsigned k = 0; k < kCalls; ++k) BindTexture(white, false);
    }) / kCalls;
    inlineCommands = true;
    const double bindInline = time([&] {
        for (unsigned k = 0; k < kCalls; ++k) BindTexture(white, false);
    }) / kCalls;
    inlineCommands = texturesWere;
    const double draw = time([&] {
        for (unsigned k = 0; k < kCalls; ++k)
            rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, geometryOffset, 6, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
    }) / kCalls;
    volatile float logInput = 1.7f;
    const double logarithm = time([&] {
        double sum = 0.0;
        for (unsigned k = 0; k < kCalls; ++k) sum += std::log(std::fabs(logInput)) * 1.4426950408889634;
        sink = static_cast<std::uint64_t>(sum);
    }) / kCalls;
    volatile int intInput = 3;
    const double intToFloat = time([&] { // the PPU moves the integer to a float register through memory
        float sum = 0.0f;
        for (unsigned k = 0; k < kCalls; ++k) sum += static_cast<float>(intInput + static_cast<int>(k));
        sink = static_cast<std::uint64_t>(sum);
    }) / kCalls;
    // A load that misses the L2 and that the next load depends on: a chain through 4 MB, one
    // step per 128-byte line, in a shuffled order.
    constexpr unsigned kLines = 4u * 1024u * 1024u / 128u, kStride = 128u / sizeof(std::uint32_t);
    std::vector<std::uint32_t> order(kLines), chain(kLines * kStride);
    for (unsigned k = 0; k < kLines; ++k) order[k] = k;
    std::uint32_t random = 20261203u;
    for (unsigned k = kLines - 1; k > 0; --k) {
        random = random * 1664525u + 1013904223u;
        std::swap(order[k], order[(random >> 8) % (k + 1)]);
    }
    for (unsigned k = 0; k < kLines; ++k) chain[order[k] * kStride] = order[(k + 1) % kLines] * kStride;
    const double miss = time([&] {
        std::uint32_t at = 0;
        for (unsigned k = 0; k < kCalls; ++k) at = chain[at];
        sink = at;
    }) / kCalls;
    // A lock and an unlock with no other thread in the way: a std::mutex (an lv2 kernel mutex
    // here, ps3_pthread.c) and the firmware's lightweight mutex.
    std::mutex kernelMutex;
    const double kernelPair = time([&] {
        for (unsigned k = 0; k < kCalls; ++k) {
            kernelMutex.lock();
            kernelMutex.unlock();
        }
    }) / kCalls;
    double lightweightPair = -1.0;
    sys_lwmutex_t lightweight{};
    sys_lwmutex_attr_t attributes{};
    attributes.attr_protocol = SYS_LWMUTEX_PROTOCOL_PRIO;
    attributes.attr_recursive = SYS_LWMUTEX_ATTR_NOT_RECURSIVE;
    std::memcpy(attributes.name, "hp2bench", sizeof(attributes.name));
    if (sysLwMutexCreate(&lightweight, &attributes) == 0) {
        lightweightPair = time([&] {
            for (unsigned k = 0; k < kCalls; ++k) {
                sysLwMutexLock(&lightweight, 0);
                sysLwMutexUnlock(&lightweight);
            }
        }) / kCalls;
        sysLwMutexDestroy(&lightweight);
    }
    char detail[360];
    std::snprintf(detail, sizeof(detail),
        "timebase_ns=%.1f command_ns_per_kb=%.0f heap_ns_per_kb=%.0f vertex_parameter_ns=%.1f vertex_inline_ns=%.1f "
        "bind_texture_ns=%.1f bind_inline_ns=%.1f draw_ns=%.1f log_ns=%.1f int_to_float_ns=%.1f miss_ns=%.1f "
        "mutex_pair_ns=%.0f lwmutex_pair_ns=%.0f",
        timebase, commandPerKb, heapPerKb, vertexParameter, vertexInline, bindTexture, bindInline, draw, logarithm,
        intToFloat, miss, kernelPair, lightweightPair);
    log("rsx.bench", detail);
}

void RsxDevice::Impl::CheckInlineCommands()
{
    // Every constant the programs use, written both ways into the command buffer's free space
    // (as in Benchmark: nothing is submitted) and compared word for word.
    u32* const saved = context->current;
    static const float kValue[4] = {1.5f, -2.25f, 3.0e-7f, 65504.0f};
    const rsxProgramConst* constants[2 + kResidentConstants] = {modeConstant, lodConstant};
    std::copy(std::begin(residentConstants), std::end(residentConstants), constants + 2);
    unsigned notFloat4 = 0, differ = 0;
    for (const auto* constant : constants) {
        if (constant->type != PARAM_FLOAT4) {
            ++notFloat4;
            continue;
        }
        context->current = saved;
        rsxSetVertexProgramParameter(context, vertexProgram, constant, kValue);
        const auto theirs = context->current - saved;
        u32 expected[6]{};
        if (theirs == 6) std::memcpy(expected, saved, sizeof(expected));
        context->current = saved;
        inlineConstants = true;
        SetConstant(constant, kValue[0], kValue[1], kValue[2], kValue[3]);
        inlineConstants = false;
        if (theirs != 6 || context->current - saved != 6 || std::memcmp(expected, saved, sizeof(expected)) != 0) ++differ;
    }
    context->current = saved;
    constantsChecked = notFloat4 == 0 && differ == 0;
    inlineConstants = constantsChecked && !Debug('i');
    char detail[96];
    std::snprintf(detail, sizeof(detail), "checked=%u not_float4=%u differ=%u inline=%d",
        static_cast<unsigned>(sizeof(constants) / sizeof(constants[0])), notFloat4, differ, constantsChecked ? 1 : 0);
    log("rsx.inline_constants", detail);

    // Texture binds: the white texture and two made-up ones that set every field, with each
    // filter and wrap the renderer uses, through the main unit and the last one.
    gcmTexture large = white.gcm, small = white.gcm;
    large.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    large.mipmap = 11;
    large.dimension = GCM_TEXTURE_DIMS_2D;
    large.cubemap = GCM_FALSE;
    large.remap = 0xaae4u;
    large.width = 1024;
    large.height = 512;
    large.depth = 1;
    large.location = GCM_LOCATION_CELL;
    large.pitch = 4096;
    large.offset = 0x0123'4500u;
    small.format = GCM_TEXTURE_FORMAT_B8;
    small.mipmap = 1;
    small.cubemap = GCM_TRUE;
    small.width = 1;
    small.height = 3;
    small.depth = 4095;
    small.location = GCM_LOCATION_RSX;
    small.pitch = 64;
    small.offset = 0x0fff'ff00u;
    const gcmTexture* tests[] = {&white.gcm, &large, &small};
    const u8 units[] = {textureUnit, 15};
    const u8 filters[][2] = {{GCM_TEXTURE_NEAREST, GCM_TEXTURE_NEAREST}, {GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR},
        {GCM_TEXTURE_LINEAR_MIPMAP_LINEAR, GCM_TEXTURE_LINEAR}, {GCM_TEXTURE_NEAREST_MIPMAP_LINEAR, GCM_TEXTURE_NEAREST}};
    const u8 wraps[][2] = {{GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE}, {GCM_TEXTURE_REPEAT, GCM_TEXTURE_REPEAT},
        {GCM_TEXTURE_MIRRORED_REPEAT, GCM_TEXTURE_REPEAT}, {GCM_TEXTURE_REPEAT, GCM_TEXTURE_CLAMP_TO_EDGE}};
    unsigned bindings = 0, bindDiffer = 0;
    for (const auto* test : tests)
        for (const auto unit : units)
            for (const auto& filter : filters)
                for (const auto& wrap : wraps) {
                    ++bindings;
                    context->current = saved;
                    inlineCommands = false;
                    EmitTexture(unit, *test, filter[0], filter[1], wrap[0], wrap[1]);
                    const auto theirs = context->current - saved;
                    u32 expected[15]{};
                    if (theirs == 15) std::memcpy(expected, saved, sizeof(expected));
                    context->current = saved;
                    inlineCommands = true;
                    EmitTexture(unit, *test, filter[0], filter[1], wrap[0], wrap[1]);
                    if (theirs != 15 || context->current - saved != 15 || std::memcmp(expected, saved, sizeof(expected)) != 0)
                        ++bindDiffer;
                }
    // Fragment program loads: every program the batch loop uses, at two offsets.
    const rsxFragmentProgram* programs[] = {fragmentProgram, fogProgram, leanFragment.program, modulateFragments[0].program,
        modulateFragments[1].program, modulateFragments[2].program, fastFragments[0].program,
        fastFragments[1].program, fastFragments[2].program, particleFragments[0].program,
        particleFragments[1].program, particleFragments[2].program, fxaaFragment.program, copyFragment.program,
        depthFragment.program};
    unsigned loads = 0, loadDiffer = 0;
    for (const auto* program : programs)
        for (const u32 offset : {fragmentOffset, 0x0abc'de40u}) {
            if (!program) continue;
            ++loads;
            context->current = saved;
            inlineCommands = false;
            EmitFragmentProgram(program, offset);
            const auto theirs = context->current - saved;
            u32 expected[36]{};
            if (theirs <= 36) std::memcpy(expected, saved, static_cast<std::size_t>(theirs) * sizeof(u32));
            context->current = saved;
            inlineCommands = true;
            EmitFragmentProgram(program, offset);
            if (theirs > 36 || context->current - saved != theirs ||
                std::memcmp(expected, saved, static_cast<std::size_t>(theirs) * sizeof(u32)) != 0)
                ++loadDiffer;
        }
    // Vertex arrays: each attribute with both layouts' strides, sizes and offsets.
    unsigned arrays = 0, arrayDiffer = 0;
    for (const u8 attribute : {positionAttribute, normalAttribute, texcoordAttribute, colorAttribute, u8{15}})
        for (const auto& layout : {std::array<u32, 3>{{geometryOffset + 16u, sizeof(DrawVertex), 4}},
                 std::array<u32, 3>{{residentOffset + 32u, kResidentStride, 3}}, std::array<u32, 3>{{0x0fff'fffcu, 255, 2}}}) {
            ++arrays;
            const auto offset = layout[0];
            const auto stride = static_cast<u8>(layout[1]), elements = static_cast<u8>(layout[2]);
            context->current = saved;
            inlineCommands = false;
            EmitVertexArray(attribute, offset, stride, elements, GCM_VERTEX_DATA_TYPE_F32);
            const auto theirs = context->current - saved;
            u32 expected[4]{};
            if (theirs == 4) std::memcpy(expected, saved, sizeof(expected));
            context->current = saved;
            inlineCommands = true;
            EmitVertexArray(attribute, offset, stride, elements, GCM_VERTEX_DATA_TYPE_F32);
            if (theirs != 4 || context->current - saved != 4 || std::memcmp(expected, saved, sizeof(expected)) != 0)
                ++arrayDiffer;
        }
    context->current = saved;
    commandsChecked = bindDiffer == 0 && loadDiffer == 0 && arrayDiffer == 0;
    inlineCommands = commandsChecked && !Debug('i');
    std::snprintf(detail, sizeof(detail), "textures=%u programs=%u arrays=%u differ=%u,%u,%u inline=%d", bindings, loads,
        arrays, bindDiffer, loadDiffer, arrayDiffer, commandsChecked ? 1 : 0);
    log("rsx.inline_commands", detail);
}

// One more fragment program: its ucode copied to RSX memory. It must read its texture through
// the same unit as hp2_f.fcg; a program that cannot be used is logged and left empty.
void RsxDevice::Impl::LoadExtraFragment(const void* blob, ExtraFragment& out, const char* name, bool sampled)
{
    out = {};
    const auto* program = reinterpret_cast<const rsxFragmentProgram*>(blob);
    void* source = nullptr;
    u32 size = 0;
    rsxFragmentProgramGetUCode(program, &source, &size);
    const auto* sampler = rsxFragmentProgramGetAttrib(program, "uTexture");
    const bool samplerFits = sampled ? sampler && sampler->index == textureUnit : true;
    auto* ucode = samplerFits && size ? static_cast<u32*>(rsxMemalign(64, size)) : nullptr;
    if (!ucode) {
        log("rsx.fragment_program", (std::string(name) + " unavailable: hp2_f.fcg draws instead").c_str());
        return;
    }
    std::memcpy(ucode, source, size);
    out.program = program;
    out.ucode = ucode;
    rsxAddressToOffset(ucode, &out.offset);
}

// The FXAA screen triangle after the frame's geometry: clip (-1,-1), (3,-1), (-1,3) covers the
// screen and its uv the same pixels (rsxSetSurface's window puts pixel centres at x + 0.5, so
// every pixel samples its own texel's centre); the colour carries one pixel in uv for
// hp2_fxaa_f.fcg. RSX memory is mapped uncached, where a misaligned 8-byte store faults:
// written one 32-bit word at a time.
void RsxDevice::Impl::WriteFxaaTriangle(std::size_t vertexByte, std::size_t indexByte)
{
    const float corners[3][4] = {{-1.0f, -1.0f, 0.0f, 0.0f}, {3.0f, -1.0f, 2.0f, 0.0f}, {-1.0f, 3.0f, 0.0f, 2.0f}};
    auto* out = reinterpret_cast<volatile float*>(geometry + vertexByte);
    for (const auto& corner : corners) {
        DrawVertex vertex{};
        vertex.position[0] = corner[0];
        vertex.position[1] = corner[1];
        vertex.position[3] = 1.0f;
        vertex.uvq[0] = corner[2];
        vertex.uvq[1] = corner[3];
        vertex.uvq[2] = 1.0f;
        vertex.color[0] = 1.0f / static_cast<float>(width);
        vertex.color[1] = 1.0f / static_cast<float>(height);
        vertex.color[3] = 1.0f;
        const auto* words = reinterpret_cast<const float*>(&vertex);
        for (std::size_t k = 0; k < sizeof(DrawVertex) / sizeof(float); ++k) *out++ = words[k];
    }
    auto* index = reinterpret_cast<volatile std::uint32_t*>(geometry + indexByte);
    const auto first = static_cast<std::uint32_t>(vertexByte / sizeof(DrawVertex));
    for (std::uint32_t k = 0; k < 3; ++k) index[k] = first + k;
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
    for (auto& entry : textures) FreeTexture(entry.second);
    textures.clear();
    if (white.memory) rsxFree(white.memory);
    white.memory = nullptr;
    if (geometry) rsxFree(geometry);
    geometry = nullptr;
    if (fragmentUcode) rsxFree(fragmentUcode);
    fragmentUcode = nullptr;
    if (fogUcode) rsxFree(fogUcode);
    fogUcode = nullptr;
    for (auto* extra : {&leanFragment, &modulateFragments[0], &modulateFragments[1], &modulateFragments[2],
             &fastFragments[0], &fastFragments[1], &fastFragments[2],
             &particleFragments[0], &particleFragments[1], &particleFragments[2], &fxaaFragment, &copyFragment, &depthFragment}) {
        if (extra->ucode) rsxFree(extra->ucode);
        *extra = {};
    }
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

// Flips wait for a vertical blank (GCM_FLIP_VSYNC). The RSX waits for the previous flip
// right before it queues this one, so at most one flip is waiting and neither the RSX nor the
// PPU waits for the blank after a frame: with three colour buffers the next frame draws into
// the one that is neither shown nor waiting. The game thread then no longer waits for the
// blank in SubmitFrame, and a frame that misses one is shown at the next instead of holding
// up the frame after it.
// rsx_debug D (A/B): the previous discipline, two buffers' worth: the PPU waits for the
// previous flip before queueing this one, and the RSX waits for this one before the next
// frame's draws.
void RsxDevice::Impl::Flip()
{
    const bool waitAfter = Debug('D');
    bool first = firstFlip;
    if (!first && waitAfter != flipWaitsAfter) {
        // A change of discipline: let every queued flip complete first.
        gcmSetWaitFlip(context);
        rsxSetWriteBackendLabel(context, kFrameLabel, ++labelValue);
        rsxFlushBuffer(context);
        WaitForLabel(labelValue);
        first = true;
    }
    if (waitAfter) {
        if (!first)
            while (gcmGetFlipStatus() != 0) usleep(200);
        gcmResetFlipStatus();
        gcmSetFlip(context, static_cast<u8>(currentBuffer));
        TraceSupply();
        rsxFlushBuffer(context);
        gcmSetWaitFlip(context);
    } else {
        if (!first) gcmSetWaitFlip(context);
        gcmResetFlipStatus();
        gcmSetFlip(context, static_cast<u8>(currentBuffer));
        TraceSupply();
        rsxFlushBuffer(context);
    }
    flipWaitsAfter = waitAfter;
    ++traceFlipOrdinal;
    if (traceOn) {
        // This identifies a queue request, not proof that its image was displayed.
        const u64 blank = gcmGetVBlankCount();
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::FlipQueued, traceFrame,
            traceFlipOrdinal, currentBuffer, static_cast<u32>(blank));
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::FlipQueueVblank, traceFrame,
            static_cast<u32>(blank), static_cast<u32>(blank >> 32));
    }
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
    else if (overlaps(depth, depthBytes)) what = "depth buffer";
    else if (overlaps(white.memory, 128)) what = "white texture";
    for (unsigned i = 0; i < kBufferCount && !what; ++i)
        if (overlaps(color[i], colorBytes)) what = "colour buffer";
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
        const unsigned blocks = it->second.bytes * (it->second.spare ? 2u : 1u);
        if (traceOn) traceEvictedBytes += blocks;
        FreeTexture(it->second);
        freed += blocks;
        textures.erase(it);
        ++evictionsThisPeriod;
        if (freed >= needed * 2) break;
    }
}

void RsxDevice::Impl::FreeTexture(Texture& entry)
{
    for (auto** block : {&entry.memory, &entry.spare})
        if (*block) {
            rsxFree(*block);
            textureBytes -= entry.bytes;
            *block = nullptr;
        }
}

void RsxDevice::Impl::DropTextures()
{
    EnsureGpuIdle();
    for (auto& entry : textures) FreeTexture(entry.second);
    textures.clear();
    textureBytes = 0;
}

// Tile regions (PSL1GHT's rsxtest_tile recipe): the RSX memory controller stores a bound region
// in tiles, so a block of pixels the RSX draws lies in a few DRAM pages instead of one page per
// row; every reader (the display, the fog program's depth texture, screenshots) still sees the
// linear buffer. Colour in bank 0 and depth in bank 2, both uncompressed (Z compression would
// change the depth bytes the fog program reads). rsx_debug N: unbound, also when switched at the
// 300-frame reload, with the GPU idle; the frame shown then may be scrambled once.
void RsxDevice::Impl::SetTiles(bool on)
{
    if (on == tilesBound) return;
    s32 failed = 0;
    unsigned bound = 0;
    // Regions: the display buffers, the depth buffer, FXAA's scene image when there is one,
    // then the particle layer's colour and depth (blending into a linear surface costs 3-4
    // times as much a pixel, run 66).
    struct Region {
        u32 offset, bytes, pitch;
        u8 bank;
    };
    std::vector<Region> regions;
    for (unsigned i = 0; i < kBufferCount; ++i) regions.push_back({colorOffset[i], colorBytes, colorPitch, 0});
    regions.push_back({depthOffset, depthBytes, depthPitch, 2});
    if (sceneColor) regions.push_back({sceneOffset, colorBytes, colorPitch, 1});
    if (particleLayer.color) {
        regions.push_back({particleLayer.colorOffset, particleLayer.bytes, particleLayer.pitch, 3});
        regions.push_back({particleLayer.depthOffset, particleLayer.bytes, particleLayer.pitch, 2});
    }
    for (unsigned i = 0; i < regions.size(); ++i) {
        const auto& region = regions[i];
        const auto index = static_cast<u8>(i);
        if (!on) {
            const s32 result = gcmUnbindTile(index);
            if (result != 0 && failed == 0) failed = result;
            continue;
        }
        if (gcmGetTiledPitchSize(region.pitch) != region.pitch) {
            failed = -1;
            break;
        }
        s32 result = gcmSetTileInfo(index, GCM_LOCATION_RSX, region.offset, region.bytes, region.pitch,
            GCM_COMPMODE_DISABLED, 0, region.bank);
        if (result == 0) result = gcmBindTile(index);
        if (result != 0) {
            failed = result;
            break;
        }
        ++bound;
    }
    if (on && failed != 0)
        for (unsigned i = 0; i < bound; ++i) gcmUnbindTile(static_cast<u8>(i));
    tilesBound = on && failed == 0;
    char detail[160];
    std::snprintf(detail, sizeof(detail), "frame=%llu wanted=%d bound=%d result=%d pitch=%u colour_bytes=%u depth_bytes=%u",
        static_cast<unsigned long long>(frameNumber), on ? 1 : 0, tilesBound ? 1 : 0, static_cast<int>(failed),
        static_cast<unsigned>(colorPitch), static_cast<unsigned>(colorBytes), static_cast<unsigned>(depthBytes));
    log("rsx.tiles", detail);
}

void RsxDevice::Impl::EnsureGpuIdle()
{
    if (gpuIdle) return;
    if (traceOn)
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuWaitBegin,
            traceFrame, traceRetired ? 1u : 0u, labelValue);
    const auto waitStart = std::chrono::steady_clock::now();
    WaitForLabel(labelValue);
    waitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
    gpuIdle = true;
    if (traceOn)
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuWaitEnd,
            traceFrame, traceRetired ? 1u : 0u, labelValue);
}

void RsxDevice::Impl::TraceSupply()
{
    if (!traceOn) return;
    const auto now = hp2::perf::Now();
    if (traceLastFlush) traceMaxFlushGap = std::max(traceMaxFlushGap, now - traceLastFlush);
    traceLastFlush = now;
    ++traceFlushes;
    gcmControlRegister volatile* control = gcmGetControlRegister();
    // A point observation before an existing flush, not an elapsed GPU-idle time.
    // These reads neither advance put nor add commands or synchronization.
    if (control->get == control->put) ++traceEmptySupply;
}

void RsxDevice::Impl::TraceConfig() const
{
    if (!traceOn) return;
    hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderConfig, traceFrame,
        static_cast<u32>(debugMask[0]), static_cast<u32>(debugMask[0] >> 32), threaded ? 1u : 0u);
    hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderConfigHigh, traceFrame,
        static_cast<u32>(debugMask[1]), static_cast<u32>(debugMask[1] >> 32), static_cast<u32>(shotStage));
}

void RsxDevice::Impl::ReadGpuTiming()
{
    timingPending = false;
    static const char* const kKinds[17] = {"ui", "solid", "worldpoly", "rtpoly", "particle", "mirrorover", "worldstrip",
        "rtstrip", "reflect", "filter", "specular", "screen", "fogkind", "focus", "dof", "bw", "dstfilter"};
    struct Cost { double ms{}; unsigned stamps{}; double pixels{}; };
    std::map<u16, Cost> costs;
    std::array<double, 15> passMs{};
    const u64 first = gcmGetTimeStamp(0);
    u64 previous = first;
    u32 previousPixels = gcmGetReportDataAddress(0)->value;
    double pass0Pixels = 0.0;
    bool traceInvalidTiming = first == 0;
    for (unsigned k = 1; k < timingCount; ++k) {
        const u64 now = gcmGetTimeStamp(k);
        traceInvalidTiming = traceInvalidTiming || now == 0 || now < previous;
        const double ms = now >= previous ? static_cast<double>(now - previous) / 1e6 : 0.0; // nanoseconds
        previous = now;
        const u16 category = timingCategory[k];
        const u32 pixels = gcmGetReportDataAddress(k)->value;
        auto& cost = costs[category];
        cost.ms += ms;
        if (pixels >= previousPixels) {
            cost.pixels += pixels - previousPixels;
            if (category / 128 == 0) pass0Pixels += pixels - previousPixels;
        }
        previousPixels = pixels;
        ++cost.stamps;
        if (category / 128 < passMs.size()) passMs[category / 128] += ms;
    }
    const double total = static_cast<double>(previous - first) / 1e6;
    if (traceOn) {
        // Reuse only reports already requested by the renderer. Their original
        // submission ticket survives the next Render that consumes them.
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuSample,
            traceTimingFrame, PerfFloatBits(total), timingCount,
            (timingTruncated ? 1u : 0u) | (traceInvalidTiming ? 2u : 0u));
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderParticleCoverage,
            traceTimingFrame, timingParticleQuads, PerfFloatBits(timingParticlePixels / 1000.0),
            timingParticleOffCentre);
        for (const auto& entry : costs) {
            const unsigned category = entry.first, sub = category % 128;
            const bool run = sub < 64 || sub == kCostFog || sub == kCostFxaa || sub == kCostLayerDraw || sub == kCostPrepass;
            hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuCategory,
                traceTimingFrame, category, PerfFloatBits(entry.second.ms),
                run && category < timingDraws.size() ? timingDraws[category] : entry.second.stamps);
        }
    }
    char line[600];
    int n = std::snprintf(line, sizeof(line),
        "frame=%llu total_ms=%.2f stamps=%u%s particle_quads=%u particle_kpixels=%.0f particle_offcentre=%u/%.0f",
        static_cast<unsigned long long>(frameNumber - 1), total, timingCount, timingTruncated ? " (truncated)" : "",
        timingParticleQuads, timingParticlePixels / 1000.0, timingParticleOffCentre, timingParticleOffCentrePixels / 1000.0);
    for (unsigned pass = 0; pass < passMs.size() && n < 540; ++pass)
        if (passMs[pass] > 0.0) n += std::snprintf(line + n, sizeof(line) - n, " pass%u=%.2f", pass, passMs[pass]);
    log("rsx.gputime", line);
    std::vector<std::pair<double, u16>> order;
    for (const auto& entry : costs) order.emplace_back(entry.second.ms, entry.first);
    std::sort(order.rbegin(), order.rend());
    n = 0;
    line[0] = 0;
    // name=ms/draws (fog included); the fixed costs (clear, setup, passend, rest): name=ms/stamps.
    for (std::size_t i = 0; i < order.size() && i < 16 && n < 540; ++i) {
        const u16 category = order[i].second;
        const unsigned pass = category / 128, sub = category % 128;
        char name[24];
        if (sub == kCostFog) std::snprintf(name, sizeof(name), "fog");
        else if (sub == kCostFxaa) std::snprintf(name, sizeof(name), "fxaa");
        else if (sub == kCostClear) std::snprintf(name, sizeof(name), "clear");
        else if (sub == kCostPassSetup) std::snprintf(name, sizeof(name), "setup");
        else if (sub == kCostPassEnd) std::snprintf(name, sizeof(name), "passend");
        else if (sub == kCostRest) std::snprintf(name, sizeof(name), "rest");
        else if (sub == kCostLayerDepth) std::snprintf(name, sizeof(name), "pdepth");
        else if (sub == kCostLayerComposite) std::snprintf(name, sizeof(name), "pcomp");
        else if (sub == kCostLayerDraw) std::snprintf(name, sizeof(name), "player");
        else if (sub == kCostPrepass) std::snprintf(name, sizeof(name), "zpre");
        else std::snprintf(name, sizeof(name), "%s%s", (sub & 31) < 17 ? kKinds[sub & 31] : "?", sub >= 32 ? "+b" : "");
        const bool run = sub < 64 || sub == kCostFog || sub == kCostFxaa || sub == kCostLayerDraw || sub == kCostPrepass;
        n += std::snprintf(line + n, sizeof(line) - n, "%sp%u:%s=%.2f/%u", n ? " " : "", pass, name, order[i].first,
            run && category < timingDraws.size() ? timingDraws[category] : costs[category].stamps);
    }
    log("rsx.gpucost", line);
    // Samples that passed the depth test, per category (kilopixels), and pass 0's total as
    // screens' worth: the overdraw a depth pre-pass could remove from the shaded pixels.
    std::vector<std::pair<double, u16>> byPixels;
    for (const auto& entry : costs)
        if (entry.second.pixels > 0.0) byPixels.emplace_back(entry.second.pixels, entry.first);
    std::sort(byPixels.rbegin(), byPixels.rend());
    const double screen = static_cast<double>(width) * height;
    n = std::snprintf(line, sizeof(line), "frame=%llu screen_kpix=%.0f pass0_kpix=%.0f pass0_screens=%.2f",
        static_cast<unsigned long long>(frameNumber - 1), screen / 1000.0, pass0Pixels / 1000.0,
        screen > 0.0 ? pass0Pixels / screen : 0.0);
    for (std::size_t i = 0; i < byPixels.size() && i < 10 && n < 540; ++i) {
        const u16 category = byPixels[i].second;
        const unsigned pass = category / 128, sub = category % 128;
        const char* kind = sub < 64 && (sub & 31) < 17 ? kKinds[sub & 31] : sub == kCostPrepass ? "zpre" : "other";
        n += std::snprintf(line + n, sizeof(line) - n, " p%u:%s%s=%.0f", pass, kind, sub >= 32 && sub < 64 ? "+b" : "",
            byPixels[i].first / 1000.0);
    }
    log("rsx.zpass", line);
}

bool RsxDevice::Impl::Upload(const TextureInfo& texture, Texture& entry, bool alternate)
{
    const auto* wire = texture.descriptor->authoredRecord;
    const auto baseBytes = static_cast<std::size_t>(ReadU32(wire + 0x44));
    // The authored mip chain (descriptor 0x6E: levels - 1), as the PC renderer uploads it
    // (DecodeTextureUpload): each level follows the previous one in the source, a quarter of
    // its size. The RSX samples mip levels only from swizzled textures. rsx_debug P: level 0
    // in the linear layout, the upload before the mip chains.
    const unsigned authoredLevels = linearTextures ? 1u : std::min(static_cast<unsigned>(wire[0x6e]) + 1u, 7u);
    std::array<std::vector<std::uint8_t>, 7> rgba;
    std::uint32_t textureWidth{}, textureHeight{};
    // Plain 32-bit textures of one level (PSMCT32/24: the menus' movie frame, uploaded again for
    // each new movie picture, run 128) are converted straight into the upload layout below: the
    // texels DecodeTextureMipRgba would return (its repeated padding included), without its
    // per-texel division, the intermediate copy and the second pass. Anything else, or a
    // descriptor that the general path would refuse, takes the general path.
    const auto psm = wire[0x4a];
    const std::uint32_t plainWidth = static_cast<std::uint32_t>(wire[0x24]) | (static_cast<std::uint32_t>(wire[0x25]) << 8);
    const std::uint32_t plainHeight = static_cast<std::uint32_t>(wire[0x26]) | (static_cast<std::uint32_t>(wire[0x27]) << 8);
    const bool plain = (psm == 0 || psm == 1) && authoredLevels == 1 && wire[0x48] <= 12 && wire[0x49] <= 12 &&
        plainWidth && plainHeight && plainWidth <= (1u << wire[0x48]) && plainHeight <= (1u << wire[0x49]) &&
        static_cast<std::size_t>(plainWidth) * plainHeight * 4 <= baseBytes && baseBytes <= texture.pixels.size &&
        !Debug('7');
    if (plain) {
        textureWidth = 1u << wire[0x48];
        textureHeight = 1u << wire[0x49];
    } else {
        rgba[0] = DecodeTextureMipRgba(texture, 0, 0, baseBytes, textureWidth, textureHeight, true);
    }
    if (!textureWidth || !textureHeight || textureWidth > 4096 || textureHeight > 4096 ||
        (!plain && rgba[0].size() < static_cast<std::size_t>(textureWidth) * textureHeight * 4))
        return false;
    unsigned levels = 1;
    for (std::size_t sourceOffset = baseBytes; !plain && levels < authoredLevels; ++levels) {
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
    // A texture whose content changes (alternate: not published read-only) and keeps its size
    // takes its other block: the frame on the RSX reads only the block it was encoded with, and
    // the frame before that one has finished (this thread waited for it before encoding the
    // previous frame). Its first change allocates that block. rsx_debug 8: wait instead.
    alternate = alternate && entry.memory && entry.bytes == bytes && !Debug('8');
    if (alternate && !entry.spare && textureBytes + bytes <= kTextureBudget) {
        entry.spare = static_cast<std::uint8_t*>(rsxMemalign(128, bytes));
        CheckAllocation(entry.spare, bytes);
        if (entry.spare) textureBytes += bytes;
    }
    if (alternate && entry.spare) {
        std::swap(entry.memory, entry.spare);
        ++alternateUploads;
    } else {
        EnsureGpuIdle(); // frees, evicts and writes texture memory
    }
    if (entry.bytes != bytes || !entry.memory) {
        FreeTexture(entry);
        entry.bytes = 0;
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
        if (level == 0) entry.minAlpha = 255;
        if (plain) {
            static_assert(__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__, "texel words are stored as A, R, G, B bytes");
            const auto* source = texture.pixels.Data();
            const bool repeatS = plainWidth < w && (wire[0x4c] & 1u) != 0;
            const bool repeatT = plainHeight < h && (wire[0x4c] & 2u) != 0;
            const std::uint32_t opaque = psm == 1 ? 0x80000000u : 0u;
            std::uint32_t minimum = 255;
            std::size_t zero = 0;
            for (std::uint32_t row = 0; row < h; ++row) {
                const bool rowEmpty = row >= plainHeight && !repeatT;
                const auto* in = source + static_cast<std::size_t>(row < plainHeight ? row : row % plainHeight) * plainWidth * 4;
                for (std::uint32_t x = 0; x < w; ++x) {
                    std::uint32_t texel = 0; // A, R, G, B
                    if (!rowEmpty && (x < plainWidth || repeatS)) {
                        std::uint32_t rgbaWord; // R, G, B, A
                        std::memcpy(&rgbaWord, in + static_cast<std::size_t>(x < plainWidth ? x : x % plainWidth) * 4, 4);
                        texel = psm == 1 ? (rgbaWord >> 8) | opaque : (rgbaWord >> 8) | (rgbaWord << 24);
                    }
                    const std::uint32_t alpha = texel >> 24;
                    if (alpha < minimum) minimum = alpha;
                    zero += alpha == 0;
                    const auto at = swizzled ? static_cast<std::size_t>(swizzleX[x] | swizzleY[row]) * 4
                                             : static_cast<std::size_t>(row) * pitch + x * 4;
                    std::memcpy(base + at, &texel, 4);
                }
            }
            entry.minAlpha = static_cast<u8>(minimum);
            entry.zeroAlphaShare = static_cast<float>(zero) / (static_cast<float>(w) * h);
            if (plainChecks) {
                // Bring-up: the first uploads compare every texel with the general path's.
                --plainChecks;
                std::uint32_t checkWidth{}, checkHeight{};
                const auto expected = DecodeTextureMipRgba(texture, 0, 0, baseBytes, checkWidth, checkHeight, true);
                std::size_t differing = 0;
                for (std::uint32_t row = 0; row < h && checkWidth == w && checkHeight == h; ++row)
                    for (std::uint32_t x = 0; x < w; ++x) {
                        const auto* in = expected.data() + (static_cast<std::size_t>(row) * w + x) * 4;
                        const auto* out = base + (swizzled ? static_cast<std::size_t>(swizzleX[x] | swizzleY[row]) * 4
                                                           : static_cast<std::size_t>(row) * pitch + x * 4);
                        differing += out[0] != in[3] || out[1] != in[0] || out[2] != in[1] || out[3] != in[2];
                    }
                char detail[160];
                std::snprintf(detail, sizeof(detail), "texture=%p psm=%u size=%ux%u authored=%ux%u differing_texels=%zu shape=%d",
                    static_cast<const void*>(&texture), psm, w, h, plainWidth, plainHeight, differing,
                    checkWidth == w && checkHeight == h ? 1 : 0);
                log("rsx.plain_check", detail);
            }
            continue;
        }
        for (std::uint32_t row = 0; row < h; ++row) {
            const auto* in = rgba[level].data() + static_cast<std::size_t>(row) * w * 4;
            for (std::uint32_t x = 0; x < w; ++x, in += 4) {
                auto* out = base + (swizzled ? static_cast<std::size_t>(swizzleX[x] | swizzleY[row]) * 4
                                             : static_cast<std::size_t>(row) * pitch + x * 4);
                out[0] = in[3];
                if (in[3] < entry.minAlpha) entry.minAlpha = in[3];
                
                out[1] = in[0];
                out[2] = in[1];
                out[3] = in[2];
            }
        }
    }
    std::memcpy(entry.memory, textureStaging.data(), bytes);
    if (!plain) {
        std::size_t zero = 0;
        for (std::size_t k = 3; k < static_cast<std::size_t>(textureWidth) * textureHeight * 4; k += 4) zero += rgba[0][k] == 0;
        entry.zeroAlphaShare = static_cast<float>(zero) / (static_cast<float>(textureWidth) * textureHeight);
    }
    if (traceOn) traceUploadedBytes += bytes;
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
        if (!Upload(texture, entry, !immutable)) {
            EnsureGpuIdle();
            FreeTexture(entry);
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
    ++loopBinds;
    // Texels are filtered bilinearly for every texture (owner's decision, 4 Dec), like the PC's
    // bilinear/trilinear filters: the PS2's nearest-sampled textures show hard texel blocks at
    // 1080p, about 2.4 times wider than on the PS2's screen. The sky is the visible case: the GS
    // level of detail (from depth) puts it above level 0, so it takes the minification filter
    // even where its texels cover several pixels (runs 132-133). Each texture keeps its authored
    // mip mode (nearest or blended levels). rsx_debug 9 keeps the authored GS MMIN/MMAG.
    const bool authored = Debug('9');
    u8 minFilter = interfaceFilter ? GCM_TEXTURE_LINEAR : texture.minFilter;
    if (!authored) {
        if (minFilter == GCM_TEXTURE_NEAREST) minFilter = GCM_TEXTURE_LINEAR;
        else if (minFilter == GCM_TEXTURE_NEAREST_MIPMAP_NEAREST) minFilter = GCM_TEXTURE_LINEAR_MIPMAP_NEAREST;
        else if (minFilter == GCM_TEXTURE_NEAREST_MIPMAP_LINEAR) minFilter = GCM_TEXTURE_LINEAR_MIPMAP_LINEAR;
    }
    const u8 magFilter = authored ? texture.magFilter : GCM_TEXTURE_LINEAR;
    EmitTexture(textureUnit, texture.gcm, minFilter, magFilter, texture.wrapS, texture.wrapT);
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
        if (traceOn) traceResidentBytes += unique * kResidentStride + count * 4u;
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
        SetConstant(modeConstant, row == 2 ? 1.0f : 0.0f, 0.0f, row == 0 ? 1.0f : 0.0f, 0.0f);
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

void RsxDevice::Impl::Render(EcstasyFrame& frame, std::uint64_t traceTicket)
{
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    ++frameNumber;
    traceOn = hp2::perf::Enabled();
    traceFrame = traceTicket;
    traceRetired = false;
    traceUploadedBytes = traceEvictedBytes = traceResidentBytes = 0;
    traceFlushes = traceEmptySupply = 0;
    traceLastFlush = traceMaxFlushGap = 0;
    const auto traceUploadsBefore = uploadsThisPeriod, traceEvictionsBefore = evictionsThisPeriod;
    const auto traceResidentsBefore = residentUploads, traceResetsBefore = residentResets;
    const auto traceDrawnBefore = loopDrawn, traceTrianglesBefore = residentTriangles;
    const auto traceWrapsBefore = commandWraps;
    // Declared first so its destructor runs after late frame release and local
    // staging destruction. Failure marks the incomplete render, rather than
    // inventing a successful retirement/flip.
    struct TraceEnd {
        Impl& self;
        int exceptions;
        ~TraceEnd()
        {
            if (self.traceOn)
                hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderEnd,
                    self.traceFrame, std::uncaught_exceptions() > exceptions ? 1u : 0u);
        }
    } traceEnd{*this, traceOn ? std::uncaught_exceptions() : 0};
    if (traceOn) {
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderBegin, traceFrame,
            static_cast<u32>(frame.Commands().size()), width, height);
        gcmControlRegister volatile* control = gcmGetControlRegister();
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuPointers,
            traceFrame, control->get, control->put, 0);
    }

    // The previous Render queued its frame after its own EnsureGpuIdle, so the GPU is not idle
    // now: the live switches below (P drops textures, N rebinds tiles) must really wait.
    gpuIdle = false;
    HP2_RENDER_DETAIL(1001);
    // A/B tests: rsx_debug.txt is read again every 300 frames (S still only at start-up).
    if (frameNumber % 300 == 0 && !shotStage) {
        std::string text;
        if (std::FILE* file = debugFilePresent.load(std::memory_order_relaxed) ? std::fopen(kDebugFile, "r") : nullptr) {
            char line[32]{};
            if (std::fgets(line, sizeof(line), file)) text = line;
            std::fclose(file);
        }
        if (text != debugFlags) {
            SetDebugFlags(text);
            materializeOrder.store(debugFlags.find('M') != std::string::npos, std::memory_order_relaxed);
            ApplyBoundsMode();
            hp2::nativeParticleCenterCull.store(debugFlags.find('c') == std::string::npos, std::memory_order_relaxed);
            hp2::nativeSceneSerialJobs.store(debugFlags.find('j') != std::string::npos, std::memory_order_relaxed);
            hp2::testFullCatchUpCaptures.store(debugFlags.find('y') != std::string::npos, std::memory_order_relaxed);
            hp2::testAudioKernelLock.store(debugFlags.find('m') != std::string::npos, std::memory_order_relaxed);
            hp2::testGeneralMixer.store(debugFlags.find('o') != std::string::npos, std::memory_order_relaxed);
            hp2::testMixerCheck.store(debugFlags.find('A') != std::string::npos, std::memory_order_relaxed);
            ApplyTestSwitches();
            const bool linear = debugFlags.find('P') != std::string::npos;
            if (linear != linearTextures) {
                linearTextures = linear;
                DropTextures();
            }
            const bool tiles = debugFlags.find('N') == std::string::npos;
            if (tiles != tilesBound) {
                EnsureGpuIdle(); // nothing may read or write a region while its layout changes
                SetTiles(tiles);
            }
            char detail[64];
            std::snprintf(detail, sizeof(detail), "frame=%llu flags=%s", static_cast<unsigned long long>(frameNumber),
                debugFlags.c_str());
            log("rsx.debug_flags", detail);
        }
    }
    TraceConfig();
    DrawListOptions options;
    const auto picture = Picture(fourThree.load(std::memory_order_relaxed));
    options.width = picture.width;
    options.originX = (width - picture.width) / 2;
    options.surfaceWidth = width;
    options.height = height;
    // The host reports the logical size to the engine, so target 0 is laid out in it: logical
    // and output pixels are the same (the PC host does the same with its canvas), but for a
    // 4:3 picture in the 480 and 576 modes.
    options.logicalWidth = picture.logicalWidth;
    options.logicalHeight = height;
    // O: A/B, the previous CPU paths of everything the game thread waits for (the draw-list
    // split, strip prefetch and raster reuse in the builder, the texture lookups, the fog
    // palette scan and the per-frame ucode check).
    const bool legacy = Debug('O');
    options.legacyBuild = legacy;
    // The offscreen targets this frame draws into or samples: one pass over the commands in
    // capture order, fetching ahead (each miss stalls the PPU).
    const auto& commands = frame.Commands();
    for (std::size_t c = 0; c < commands.size(); ++c) {
        if (!legacy && c + 8 < commands.size()) __builtin_prefetch(&commands[c + 8].target);
        const auto& draw = commands[c];
        for (const auto* target : {draw.target, draw.sampledTarget})
            if (target && target->id >= 7 && target->id <= 14 && !options.targetSize[target->id][0] &&
                EnsureOffscreen(target->id, target->width, target->height))
                options.targetSize[target->id] = {offscreen[target->id].width, offscreen[target->id].height};
    }
    options.residentSolidStrips = debugFlags.find('R') == std::string::npos; // R: CPU path (bring-up)
    options.residentGeneration = residentGeneration;
    options.unsharedResidentState = debugFlags.find('H') != std::string::npos; // H: A/B, no shared transforms/lighting
    options.textureLod = true;
    if (!builderConfigured) {
        builder.KeepPartsSeparate(true);
        builderConfigured = true;
    }
    HP2_RENDER_DETAIL(1012); // the builder's split and set-up, until its per-command phases
    builder.Build(frame, options);
    HP2_RENDER_DETAIL(1002);
    const auto built = Clock::now();
    if (traceOn)
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderBuilt, traceFrame,
            static_cast<u32>(builder.Batches().size()), static_cast<u32>(builder.VertexCount()),
            static_cast<u32>(builder.IndexCount()));

    // The geometry buffer, residents and texture memory are single-buffered: see EnsureGpuIdle
    // (gpuIdle is cleared at the top of Render).
    if (Debug('W')) EnsureGpuIdle(); // A/B: wait for the GPU before retirement (old order)
    HP2_RENDER_DETAIL(1004);
    PrepareResidents(builder.Residents(), builder.MissingResidents());
    HP2_RENDER_DETAIL(1009); // ucode check, fog palettes
    HP2_PROFILE_SWITCH(hp2::kProfileUpload);
    // Bring-up check, every 300 frames (O: every frame): the PPU reads RSX memory uncached,
    // one slow transfer per load.
    if (!ucodeLogged && fragmentUcode && (legacy || frameNumber % 300 == 0) &&
        std::memcmp(fragmentUcode, fragmentCopy.data(), fragmentBytes) != 0) {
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
        SetDebugFlags(savedFlags);
        shotStage = 0;
        TraceConfig();
    }
    const bool logColours = shotStage == 1 && !firstFlip; // bring-up: per-kind audit of the shown frame
    if (logColours) {
        savedFlags = debugFlags;
        SetDebugFlags(shotFlags);
        shotStage = 2;
        TraceConfig();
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
    // Fog palettes (256x1 A8R8G8B8 textures) follow the indices, one per distinct palette. The
    // builder lists them (O: found by a scan of every batch, as before).
    std::vector<std::pair<const std::array<std::uint32_t, 256>*, u32>> palettes;
    if (legacy) {
        for (const auto& batch : batches)
            if (batch.depthPalette && std::none_of(palettes.begin(), palettes.end(),
                                          [&](const auto& p) { return p.first == batch.depthPalette; }))
                palettes.emplace_back(batch.depthPalette, 0u);
    } else {
        for (const auto* palette : builder.DepthPalettes()) palettes.emplace_back(palette, 0u);
    }
    const std::size_t paletteStart = AlignUp(static_cast<unsigned>(indexStart + indexCount * sizeof(std::uint32_t)), 128);
    const bool fits = paletteStart + palettes.size() * 1024u <= kGeometryBytes;
    // FXAA (rsx_debug e: off) on frames that mark where their HUD starts: its screen triangle
    // follows the palettes (3 vertices on a vertex boundary, then 3 indices).
    const std::size_t fxaaVertexByte =
        (paletteStart + palettes.size() * 1024u + sizeof(DrawVertex) - 1) / sizeof(DrawVertex) * sizeof(DrawVertex);
    const std::size_t fxaaIndexByte = AlignUp(static_cast<unsigned>(fxaaVertexByte + 3 * sizeof(DrawVertex)), 16);
    const bool fxaaFrame = fits && fxaaIndexByte + 3 * sizeof(std::uint32_t) <= kGeometryBytes && !batches.empty() &&
        frame.HasOverlay() && sceneColor && fxaaFragment.ucode && !Debug('e') && (height < 1080 || Debug('2'));
    // The particle layer's composite uses the same screen triangle.
    const bool layerFrame = fits && fxaaIndexByte + 3 * sizeof(std::uint32_t) <= kGeometryBytes && particleLayer.color &&
        copyFragment.ucode &&
        !Debug('3') && !Debug('E');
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
        if (fxaaFrame || layerFrame) WriteFxaaTriangle(fxaaVertexByte, fxaaIndexByte);
        if (traceOn)
            hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderCopyDone, traceFrame,
                static_cast<u32>(vertexBytes), static_cast<u32>(indexCount * sizeof(std::uint32_t)),
                copyEarly ? 1u : 0u);
    };
    if (fits && copyEarly) {
        EnsureGpuIdle();
        copyGeometry();
    }

    // Resolve every texture while the frame still lends its bytes.
    HP2_PROFILE_SWITCH(hp2::kProfileTextures);
    std::vector<Texture*> batchTextures(batches.size(), nullptr);
    const bool prefetchBatches = !legacy && !hp2::TestActive(hp2::kTestNoPrefetch);
    if (fits)
        for (std::size_t i = 0; i < batches.size(); ++i) {
            // The batch four ahead (128 bytes, two lines unless aligned): the builder's output
            // has mostly left the cache by now, and each miss stalls the PPU.
            if (prefetchBatches && i + 4 < batches.size()) {
                const auto* ahead = reinterpret_cast<const char*>(&batches[i + 4]);
                __builtin_prefetch(ahead);
                __builtin_prefetch(ahead + sizeof(DrawBatch) - 1);
            }
            if (batches[i].sampledTarget < 0 && batches[i].texture && !batches[i].untextured)
            {
                HP2_RENDER_DETAIL(200000 + static_cast<int>(i));
                const auto* info = batches[i].texture;
                if (legacy) {
                    batchTextures[i] = ResolveTexture(*info);
                    continue;
                }
                const auto hash = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info) >> 4) * 0x9e3779b1u;
                auto& slot = resolvedSlots[hash >> 23];
                if (slot.frame != frameNumber || slot.info != info) slot = {info, ResolveTexture(*info), frameNumber};
                batchTextures[i] = slot.texture;
            }
        }
    HP2_RENDER_DETAIL(1005);
    HP2_PROFILE_SWITCH(hp2::kProfileRelease);
    frame.MarkSubmitted();
    HP2_RENDER_DETAIL(1010); // the frame's release, texture animations
    // The frame's commands, posed strips and world polygons are destroyed at the end of this
    // call, after the flip, not while the game thread waits for retirement (run 83; rsx_debug
    // B: here, as before). They are this device's by then: the frame may be gone.
    const bool lateRelease = !hp2::TestActive(hp2::kTestEarlyRelease);
    if (traceOn)
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderReleaseBegin, traceFrame, 0);
    frame.Complete(lateRelease ? &retiredFrame : nullptr);
    if (traceOn)
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderReleaseEnd, traceFrame, 0);
    struct LateRelease {
        EcstasyFrame::RetiredStorage* storage;
        std::uint64_t traceTicket;
        bool trace;
        ~LateRelease()
        {
            if (!storage) return;
            HP2_PROFILE_SWITCH(hp2::kProfileReleaseLate);
            HP2_RENDER_DETAIL(1013); // the frame's release after the flip
            if (trace)
                hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderReleaseBegin, traceTicket, 1);
            storage->Release();
            if (trace)
                hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderReleaseEnd, traceTicket, 1);
        }
    } releaseAtEnd{lateRelease ? &retiredFrame : nullptr, traceFrame, traceOn};
    HP2_PROFILE_SWITCH(hp2::kProfileCommands);
    const auto uploaded = Clock::now(); // retirement: upload_ms is what the game thread waits for
    traceRetired = true;
    if (traceOn) {
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderRetired, traceFrame,
            uploadsThisPeriod - traceUploadsBefore, residentUploads - traceResidentsBefore,
            residentResets - traceResetsBefore);
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderResourceBytes, traceFrame,
            traceUploadedBytes, evictionsThisPeriod - traceEvictionsBefore, textureBytes);
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderEvictionBytes, traceFrame,
            traceEvictedBytes, traceResidentBytes);
    }
    SignalRetired(); // the game thread may continue; nothing below reads the frame
    HP2_RENDER_DETAIL(1011); // waiting for the RSX to finish the previous frame
    EnsureGpuIdle();
    if (timingPending) ReadGpuTiming(); // the previous frame is finished on the GPU
    // g: every 15th frame, for effects that last a few seconds (race-start smoke).
    timingFrame = frameNumber % (Debug('g') ? 15u : kTimingInterval) == 0;
    if (timingFrame) traceTimingFrame = traceFrame;
    timingCount = 0;
    timingTruncated = false;
    runOpen = false;
    if (timingFrame) {
        timingDraws.fill(0);
        timingParticleQuads = timingParticleOffCentre = 0;
        timingParticlePixels = timingParticleOffCentrePixels = 0.0;
    }
    HP2_RENDER_DETAIL(1003);
    RewindCommandBuffer();
    HP2_PROFILE_SWITCH(hp2::kProfileUpload);
    if (fits && !copyEarly) copyGeometry(); // before any command: a full command buffer is flushed
    HP2_PROFILE_SWITCH(hp2::kProfileCommands);
    if (traceOn) traceLastFlush = hp2::perf::Now(); // start of command supply, before its first flush

    // The screen pass's colour: FXAA's scene image while the filter is pending, else the
    // display buffer.
    const auto bindScreen = [&] {
        if (fxaaFrame) BindSurface(sceneOffset, colorPitch, depthOffset, depthPitch, width, height);
        else SetRenderTarget(currentBuffer);
    };
    // Frame state.
    bindScreen();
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
        SetConstant(residentConstants[kResident], kNotResident);
        SetConstant(residentConstants[kReflect], kNotResident);
        std::array<float, 4> residentReflect{}, residentFlag{};
        bool residentMode = false, overlayOffset = false;
        rsxSetPolygonOffsetFillEnable(context, GCM_FALSE);
        bool residentMatrixValid = false, residentLightValid = false;
        std::array<float, 20> residentMatrix{};
        EcstasyGpuLighting residentLight;
        const auto useResident = [&](bool resident) {
            if (resident == residentMode) return;
            residentMode = resident;
            ++loopArrays;
            if (resident) {
                const u32 base = residentOffset;
                EmitVertexArray(positionAttribute, base, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(normalAttribute, base + 12, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(texcoordAttribute, base + 24, kResidentStride, 2, GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(colorAttribute, base + 32, kResidentStride, 3, GCM_VERTEX_DATA_TYPE_F32);
            } else {
                EmitVertexArray(positionAttribute, geometryOffset + offsetof(DrawVertex, position), sizeof(DrawVertex), 4,
                    GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(normalAttribute, geometryOffset + offsetof(DrawVertex, position), sizeof(DrawVertex), 3,
                    GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(texcoordAttribute, geometryOffset + offsetof(DrawVertex, uvq), sizeof(DrawVertex), 3,
                    GCM_VERTEX_DATA_TYPE_F32);
                EmitVertexArray(colorAttribute, geometryOffset + offsetof(DrawVertex, color), sizeof(DrawVertex), 4,
                    GCM_VERTEX_DATA_TYPE_F32);
                SetConstant(residentConstants[kResident], kNotResident);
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
                SetConstant(residentConstants[kResident], flag[0], flag[1], flag[2], flag[3]);
                residentFlag = flag;
            }
            const std::array<float, 4> reflect{{strip.reflection ? 1.0f : 0.0f, strip.reflectionColour ? 1.0f : 0.0f,
                strip.reflectionAlphaScale, 0.0f}};
            if (reflect != residentReflect) {
                SetConstant(residentConstants[kReflect], reflect[0], reflect[1], reflect[2], reflect[3]);
                residentReflect = reflect;
            }
            if (!residentMatrixValid || strip.transform != loadedTransform) {
                const auto& transform = residentTransforms[strip.transform];
                // Compared and uploaded from the transform itself (a copy would be read back
                // while its stores are still on their way); equal bits, not equal values.
                if (!residentMatrixValid || !SameBits(transform.modelToClip.data(), residentMatrix.data(), 16) ||
                    !SameBits(transform.unit.data(), residentMatrix.data() + 16, 4)) {
                    for (int c = 0; c < 4; ++c) SetConstant(residentConstants[kColumn0 + c], transform.modelToClip.data() + c * 4);
                    SetConstant(residentConstants[kUnit], transform.unit.data());
                    std::memcpy(residentMatrix.data(), transform.modelToClip.data(), 16 * sizeof(float));
                    std::memcpy(residentMatrix.data() + 16, transform.unit.data(), 4 * sizeof(float));
                }
                residentMatrixValid = true;
                loadedTransform = strip.transform;
            }
            if (residentLightValid && strip.lighting == loadedLighting) return;
            loadedLighting = strip.lighting;
            const auto& l = residentLightings[strip.lighting];
            if (residentLightValid && std::memcmp(&l, &residentLight, sizeof(l)) == 0) return;
            SetConstant(residentConstants[kLight], l.lit ? 1.0f : 0.0f, l.alphaLit ? 1.0f : 0.0f, l.colourScale,
                l.alphaSpecularScale);
            SetConstant(residentConstants[kAmbient], l.ambient.data());
            for (int k = 0; k < 3; ++k) {
                SetConstant(residentConstants[kDiffuse0 + k], l.diffuse[k].data());
                SetConstant(residentConstants[kDirection0 + k], l.direction[k].data());
                SetConstant(residentConstants[kSpecular0 + k], l.specular[k].data());
            }
            SetConstant(residentConstants[kEye], l.eye.data());
            SetConstant(residentConstants[kShine], l.exponent, l.amplitude, l.alphaExponent, l.alphaAmplitude);
            SetConstant(residentConstants[kShine2], l.minimumBase, l.litSpecular ? 1.0f : 0.0f, l.alphaSpecular ? 1.0f : 0.0f,
                l.alphaBase);
            for (int k = 0; k < 3; ++k) SetConstant(residentConstants[kEnvironment0 + k], l.environment[k].data());
            SetConstant(residentConstants[kEnvironmentAlpha], l.environmentAlphaBase, l.environmentAlphaScale, 0.0f, 0.0f);
            std::memcpy(&residentLight, &l, sizeof(l));
            residentLightValid = true;
        };
        // Fragment program per draw, loaded when it changes: hp2_mod{0,1,2}_f.fcg where the
        // batch's mode allows (G: never, an A/B switch), else hp2_f.fcg; hp2_fog_f.fcg for fog.
        // GPU cost experiments: q draws with hp2_lean_f.fcg; k cuts every draw's scissor to 8x8
        // pixels, which leaves the vertex, set-up and state work and almost no pixels.
        const bool leanOnly = Debug('q') && leanFragment.ucode;
        const bool fastPrograms = hp2::GraphicsPerformance();
        const bool generalOnly = Debug('G');
        const bool tinyScissor = Debug('k');
        // The alpha test a batch needs (on by default; rsx_debug 6 keeps every test): test 1 discards a pixel whose alpha is 0,
        // test 2 one below 49/128 (every alpha-tested draw of a race uses 2, run 125), where the
        // modulate programs' alpha is texture alpha * 255/128 * vertex alpha. A resident solid
        // strip's vertex alpha is alphaScale, times the lit alpha when its lighting replaces
        // alpha: floor(clamp(alphaBase + a non-negative specular term))/128. Bilinear and mip
        // filtering never go below the texture's smallest alpha, so when that times the vertex
        // alpha clears the limit, the test never discards: the draw is the same without it,
        // and without it the RSX tests depth before shading (with a discard and a depth write
        // it must shade every covered pixel first; run 122). Runs 125-126: about 60 % of a race's
        // alpha-tested screen draws qualify; the RSX's opaque draws 7-8 % faster paused, the
        // same picture (screenshots with and without it differ by at most one level outside the
        // pause menu's animated text).
        const bool skipNoopTests = !Debug('6');
        // keep: where to count the reason a test stays (alphaKeeps), or null.
        const auto neededAlphaTest = [&](const DrawBatch& b, const Texture* texture, std::array<u64, 6>* keep) -> unsigned {
            if (!b.alphaTest || !skipNoopTests) return b.alphaTest;
            const auto kept = [&](unsigned reason) {
                if (keep) ++(*keep)[reason];
                return static_cast<unsigned>(b.alphaTest);
            };
            if (b.alphaTest > 2) return kept(0);
            if (b.resident < 0) return kept(1);
            if (!texture || b.untextured || b.textureFunction != 0 || b.showcaseEnvironmentBlend) return kept(2);
            if (!texture->minAlpha) return kept(3);
            const auto& strip = residents[static_cast<std::size_t>(b.resident)];
            if (strip.reflection || !(strip.alphaScale > 0.0f)) return kept(4);
            float vertexAlpha = strip.alphaScale;
            if (strip.lighting) {
                const auto& l = residentLightings[strip.lighting];
                if (l.alphaLit) {
                    if (l.alphaSpecular && !(l.alphaAmplitude >= 0.0f && l.alphaSpecularScale >= 0.0f)) return kept(5);
                    vertexAlpha *= std::floor(std::min(std::max(l.alphaBase, 0.0f), 255.0f)) / 128.0f;
                }
            }
            // The smallest product, with a margin over the program's limit (test 1: 1/65536; test
            // 2: 49/128). Bilinear and mip filtering never go below the smallest texel.
            const float limit = b.alphaTest == 1 ? 4.0f / 65536.0f : 49.0f / 128.0f + 1.0f / 1024.0f;
            return texture->minAlpha / 128.0f * vertexAlpha > limit ? 0u : kept(5);
        };
        // Z-cull (z: off, A/B) on the screen pass only (pass 0, drawn last), from a depth
        // clear at its start, so the region matches that buffer whatever the offscreen passes
        // did to Z-cull. It keeps only depth that LEQUAL draws move towards the viewer, so the
        // first draw that writes depth without the test switches it off for the rest of the
        // pass. Run 63: pixel-identical frames, 1.9 ms less RSX time a frame on scenario 64.
        const bool zcullWanted = zcullBound && !Debug('z');
        bool zcullActive = false;
        const void* boundFragment = nullptr;
        const auto useFragment = [&](const rsxFragmentProgram* program, u32 offset) {
            if (boundFragment == program) return;
            ++loopPrograms;
            EmitFragmentProgram(program, offset);
            boundFragment = program;
        };
        // Particle quads (w = 1, q = 1) with a modulate mode use hp2_part{0,1,2}_f.fcg (p: the
        // modulate programs, an A/B switch).
        const bool particlePrograms = !Debug('p');
        const bool tallyModes = (frameNumber & 15u) == 0;
        if (tallyModes) ++modeFrames;
        // alphaTest: mode[1] as an integer.
        const auto useMainFragment = [&](const std::array<float, 4>& mode, unsigned alphaTest, bool particle) {
            const ExtraFragment* chosen = nullptr;
            std::size_t counter = 3; // hp2_f.fcg
            if (leanOnly) {
                chosen = &leanFragment;
            } else if (!generalOnly && mode[0] == 0.0f && mode[2] == 0.0f && mode[3] == 0.0f && alphaTest <= 2u) {
                const std::size_t test = alphaTest;
                if (particle && particlePrograms && particleFragments[test].ucode) {
                    chosen = &particleFragments[test];
                    counter = 4;
                } else if (fastPrograms && fastFragments[test].ucode) {
                    chosen = &fastFragments[test];
                    counter = test;
                } else if (modulateFragments[test].ucode) {
                    chosen = &modulateFragments[test];
                    counter = test;
                }
            }
            if (chosen) useFragment(chosen->program, chosen->offset);
            else useFragment(fragmentProgram, fragmentOffset);
            if (chosen != &leanFragment) ++fragmentDraws[counter];
            if (!chosen && tallyModes)
                ++generalModes[static_cast<int>(mode[0]) * 1000 + static_cast<int>(mode[1]) * 100 +
                    static_cast<int>(mode[2]) * 10 + static_cast<int>(mode[3])];
        };

        // The stall report's record of every drawn batch, kept only with L (a label after every
        // batch, for finding a stall): 168 bytes a batch, 420-920 KB for a race frame's
        // 2,500-5,500 batches (run 69), cleared and rewritten every frame: about the size of
        // the 512 KB L2 both PPU threads share, or more. n (A/B, run 72): kept without L, as
        // before run 72.
        const bool recordBatches = Debug('L') || Debug('n');
        if (recordBatches) lastBatches.assign(batches.size(), BatchRecord{});
        else lastBatches.clear();
        frameBatches = static_cast<unsigned>(batches.size());
        BatchRecord unrecordedBatch; // logColours without L
        bool afterSkippedSample = false;
        *gcmGetLabelAddress(kBatchLabel) = 0;
        // Targets are drawn so that every image is complete before it is sampled: the six
        // environment faces, the environment image built from them, the mirror, the screen.
        // Batch order inside each target is the frame's order.
        std::array<bool, 15> targetUsed{};
        // E (A/B): the previous encoder: every pass scans all the batches, no prefetch, and
        // the GPU gets the frame's commands only at the flip.
        const bool legacyEncode = Debug('E');
        for (auto& list : passBatches) list.clear();
        for (std::size_t i = 0; i < batches.size(); ++i) {
            const auto target = static_cast<std::size_t>(batches[i].target);
            targetUsed[target] = true;
            if (!legacyEncode) passBatches[target].push_back(static_cast<u32>(i));
        }
        // The GPU starts on the frame while the rest is encoded: the geometry, residents and
        // textures are all in place before the first command, and nothing below writes them.
        constexpr unsigned kDrawsPerFlush = 64;
        unsigned drawsSinceFlush = 0;
        const auto afterDraw = [&] {
            if (!legacyEncode && ++drawsSinceFlush == kDrawsPerFlush) {
                TraceSupply();
                rsxFlushBuffer(context);
                drawsSinceFlush = 0;
            }
        };
        bool offscreenDrawn = false;
        bool fxaaPending = fxaaFrame;
        // rsx.loop: the whole loop every frame; with h, the phases of each drawn batch.
        const bool timePhases = Debug('h');
        const std::uint64_t loopBegin = __builtin_ppc_get_timebase();
        std::uint64_t phaseMark = loopBegin, batchBegin = loopBegin;
        std::array<std::uint64_t, kLoopPhases> batchPhases{};
        const auto phase = [&](unsigned k) {
            if (!timePhases) return;
            const std::uint64_t now = __builtin_ppc_get_timebase();
            batchPhases[k] = now - phaseMark;
            phaseMark = now;
        };
        // The Q scale of the last batch whose texture LOD needed its logarithm: the batches of
        // one view share it.
        float logQScale = 0.0f, log2QScale = 0.0f;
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
            bindScreen();
          }
          if (pass || offscreenDrawn) {
            for (u8 v = 0; v < 8; ++v) rsxSetViewportClip(context, v, static_cast<u16>(passWidth), static_cast<u16>(passHeight));
            rsxSetScissor(context, 0, 0, static_cast<u16>(passWidth), static_cast<u16>(passHeight));
          }
          if (zcullBound) {
            zcullActive = zcullWanted && pass == 0;
            if (zcullActive) {
              rsxSetZCullControl(context, GCM_ZCULL_LESS, GCM_ZCULL_LONES);
              rsxSetDepthWriteEnable(context, GCM_TRUE);
              rsxSetClearDepthStencil(context, 0xffffff00u);
              rsxClearSurface(context, GCM_CLEAR_S | GCM_CLEAR_Z);
              ++zcullFrames;
            }
            rsxSetZCullEnable(context, zcullActive ? GCM_TRUE : GCM_FALSE, GCM_FALSE);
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
            CloseRun();
            Stamp(static_cast<u16>(pass * 128 + kCostPassSetup));
          }
          const u32 surfaceWidth = passWidth, surfaceHeight = passHeight;
          // State already in the command stream for this pass: each piece is emitted only
          // when it changes (about 2,800 batches a frame in a race, mostly sharing state).
          struct BlendKey {
              bool enabled;
              u16 source, destination, equation;
              u32 colour;
              bool layer; // drawn into the particle layer: alpha keeps the scene's share
              bool operator==(const BlendKey& o) const noexcept
              {
                  return enabled == o.enabled && source == o.source && destination == o.destination &&
                      equation == o.equation && colour == o.colour && layer == o.layer;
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
          // FXAA: the 3D image is complete at the screen pass's first overlay batch (or at
          // its end). Filter it into the display buffer, which the rest of the pass draws on.
          const auto resolveFxaa = [&] {
              fxaaPending = false;
              TimeDraw(static_cast<u16>(pass * 128 + kCostFxaa));
              rsxSetWaitForIdle(context); // the scene image must be in memory before it is sampled
              rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
              SetRenderTarget(currentBuffer);
              useResident(false);
              useFragment(fxaaFragment.program, fxaaFragment.offset);
              rsxSetBlendEnable(context, GCM_FALSE);
              rsxSetDepthFunc(context, GCM_ALWAYS);
              rsxSetDepthWriteEnable(context, GCM_FALSE);
              const float scale[4] = {width * 0.5f, height * 0.5f, 1.0f, 0.0f};
              const float offset[4] = {width * 0.5f, height * 0.5f, 0.0f, 0.0f};
              rsxSetViewport(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height), 0.0f, 1.0f, scale,
                  offset);
              rsxSetScissor(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height));
              BindTexture(sceneTexture, false);
              rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, geometryOffset + static_cast<u32>(fxaaIndexByte), 3,
                  GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
              afterDraw();
              stateValid = false; // blend, depth, viewport and scissor again for the next draw
              boundTexture = nullptr;
              ++fxaaFrames;
          };
          const auto& passOrder = passBatches[static_cast<std::size_t>(pass)];
          const std::size_t passCount = legacyEncode ? batches.size() : passOrder.size();
          // The particle layer (ParticleLayer): a run is opened at its first drawn batch with
          // the screen rectangle of the whole run, and closed before the first batch that is
          // not drawn into it, or at the pass's end.
          bool layerOpen = false;
          // 0: no run of eligible batches; 1: this run is drawn into the layer; 2: this run is
          // drawn at full size, as it covers too few pixels for the layer's fixed cost (about
          // 0.3-0.6 ms a run: depth copy, clear, composite and three waits for idle; run 114).
          int layerRunState = 0;
          std::array<int, 4> layerBox{}; // screen pixels x0, y0, x1, y1 of the open run
          double layerRunPixels = 0.0;   // the run's particle triangles' screen area, overdraw counted
          // -1: drawn into the layer; else the reason it is not (layerRejects).
          const auto layerReason = [&](const DrawBatch& b) -> int {
              if (b.resident >= 0 || b.lines || b.depthPalette || b.showcaseEnvironmentBlend) return 5;
              if (b.sampledTarget >= 0) return 4;
              if (b.depthWrite) return 3;
              BlendState state;
              if (!ReduceGsBlend(b.blend, state)) return 0;
              if (!state.enabled) return -1;
              if (state.operation != BlendOperation::Add) return 1;
              const bool readsDestination = state.factor == BlendAlphaSource::Destination &&
                  (state.source >= BlendFactor::Factor || state.destination >= BlendFactor::Factor);
              return readsDestination ? 2 : -1;
          };
          const auto layerEligible = [&](const DrawBatch& b) {
              return layerFrame && pass == 0 && b.particle && !b.overlay && layerReason(b) < 0;
          };
          const auto planRun = [&](std::size_t from) {
              // The run's rectangle: every vertex of the eligible batches from here on (particle
              // quads have w = 1), inside each batch's scissor; and the area its triangles cover.
              layerRunPixels = 0.0;
              int bx0 = static_cast<int>(width), by0 = static_cast<int>(height), bx1 = 0, by1 = 0;
              for (std::size_t m = from; m < passCount; ++m) {
                  const auto& b = batches[passOrder[m]];
                  if (!layerEligible(b)) break;
                  const float vw = b.viewport[2] * 0.5f, vh = b.viewport[3] * 0.5f;
                  float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                  float tx[3]{}, ty[3]{};
                  double area = 0.0;
                  for (std::uint32_t k = 0; k < b.indexCount; ++k) {
                      const auto& p = vertexAt(b.firstIndex + k).position;
                      const float w = p[3] != 0.0f ? p[3] : 1.0f;
                      const float x = b.viewport[0] + vw + vw * p[0] / w, y = b.viewport[1] + vh + vh * p[1] / w;
                      minX = std::min(minX, x);
                      maxX = std::max(maxX, x);
                      minY = std::min(minY, y);
                      maxY = std::max(maxY, y);
                      tx[k % 3] = x;
                      ty[k % 3] = y;
                      if (k % 3 == 2)
                          area += 0.5 * std::fabs(static_cast<double>((tx[1] - tx[0]) * (ty[2] - ty[0]) -
                              (tx[2] - tx[0]) * (ty[1] - ty[0])));
                  }
                  if (!(minX <= maxX && minY <= maxY)) continue;
                  const int sx0 = std::max(0, b.scissor[0]), sy0 = std::max(0, b.scissor[1]);
                  const int sx1 = std::min<int>(static_cast<int>(width), b.scissor[0] + b.scissor[2]);
                  const int sy1 = std::min<int>(static_cast<int>(height), b.scissor[1] + b.scissor[3]);
                  const int qx0 = std::max(sx0, static_cast<int>(std::floor(std::max(minX, -1.0f))));
                  const int qy0 = std::max(sy0, static_cast<int>(std::floor(std::max(minY, -1.0f))));
                  const int qx1 = std::min(sx1, static_cast<int>(std::ceil(std::min(maxX, 65536.0f))));
                  const int qy1 = std::min(sy1, static_cast<int>(std::ceil(std::min(maxY, 65536.0f))));
                  if (qx1 <= qx0 || qy1 <= qy0) continue;
                  // Off-screen parts are not drawn: at most the kept part of the bounding box.
                  const double boxArea = static_cast<double>(maxX - minX) * (maxY - minY);
                  const double kept = static_cast<double>(qx1 - qx0) * (qy1 - qy0);
                  layerRunPixels += boxArea > kept ? area * kept / boxArea : area;
                  bx0 = std::min(bx0, qx0);
                  by0 = std::min(by0, qy0);
                  bx1 = std::max(bx1, qx1);
                  by1 = std::max(by1, qy1);
              }
              layerBox = {{bx0, by0, bx1, by1}};
          };
          const auto openLayer = [&] {
              const int bx0 = layerBox[0], by0 = layerBox[1], bx1 = layerBox[2], by1 = layerBox[3];
              layerOpen = true;
              ++layerRuns;
              if (bx1 <= bx0 || by1 <= by0) return; // nothing on screen: the draws are clipped
              CloseRun();
              TimeDraw(static_cast<u16>(pass * 128 + kCostLayerDepth));
              if (zcullActive) { // Z-cull belongs to the screen's depth buffer
                  rsxSetZCullEnable(context, GCM_FALSE, GCM_FALSE);
                  rsxSetZCullInvalidate(context);
                  zcullActive = false;
              }
              auto& layer = particleLayer;
              // The run's half-size rectangle and a pixel around it (bilinear reads of the
              // composite), in which the depth is copied and the colour cleared.
              const u32 hx0 = static_cast<u32>(std::max(0, bx0 / 2 - 1)), hy0 = static_cast<u32>(std::max(0, by0 / 2 - 1));
              const u32 hx1 = std::min(layer.width, static_cast<u32>(bx1 + 1) / 2 + 1);
              const u32 hy1 = std::min(layer.height, static_cast<u32>(by1 + 1) / 2 + 1);
              // Every other depth texel (nearest), 32-bit words copied as A8R8G8B8: the depth
              // drawn so far must be in memory first, and the copy done before it is tested.
              rsxSetWaitForIdle(context);
              rsxSetTransferScaleMode(context, GCM_TRANSFER_LOCAL_TO_LOCAL, GCM_TRANSFER_SURFACE);
              gcmTransferScale scale{};
              scale.conversion = GCM_TRANSFER_CONVERSION_TRUNCATE;
              scale.format = GCM_TRANSFER_SCALE_FORMAT_A8R8G8B8;
              scale.operation = GCM_TRANSFER_OPERATION_SRCCOPY;
              scale.clipX = static_cast<s16>(hx0);
              scale.clipY = static_cast<s16>(hy0);
              scale.clipW = static_cast<u16>(hx1 - hx0);
              scale.clipH = static_cast<u16>(hy1 - hy0);
              scale.outX = 0;
              scale.outY = 0;
              scale.outW = static_cast<u16>(layer.width);
              scale.outH = static_cast<u16>(layer.height);
              scale.ratioX = rsxGetFixedSint32(static_cast<float>(width) / static_cast<float>(layer.width));
              scale.ratioY = rsxGetFixedSint32(static_cast<float>(height) / static_cast<float>(layer.height));
              scale.inW = static_cast<u16>(width);
              scale.inH = static_cast<u16>(height);
              scale.pitch = static_cast<u16>(depthPitch);
              scale.origin = GCM_TRANSFER_ORIGIN_CORNER;
              scale.interp = GCM_TRANSFER_INTERPOLATOR_NEAREST;
              scale.offset = depthOffset;
              scale.inX = 0;
              scale.inY = 0;
              gcmTransferSurface target{};
              target.format = GCM_TRANSFER_SURFACE_FORMAT_A8R8G8B8;
              target.pitch = static_cast<u16>(layer.pitch);
              target.offset = layer.depthOffset;
              rsxSetTransferScaleSurface(context, &scale, &target);
              rsxSetWaitForIdle(context);
              BindSurface(layer.colorOffset, layer.pitch, layer.depthOffset, layer.pitch, layer.width, layer.height);
              for (u8 v = 0; v < 8; ++v) rsxSetViewportClip(context, v, static_cast<u16>(layer.width), static_cast<u16>(layer.height));
              rsxSetScissor(context, static_cast<u16>(hx0), static_cast<u16>(hy0), static_cast<u16>(hx1 - hx0),
                  static_cast<u16>(hy1 - hy0));
              rsxSetClearColor(context, 0xff000000u);
              rsxClearSurface(context, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
              stateValid = false;
              CloseRun();
          };
          const auto closeLayer = [&] {
              layerOpen = false;
              stateValid = false;
              const auto& box = layerBox;
              if (box[2] <= box[0] || box[3] <= box[1]) return;
              CloseRun();
              TimeDraw(static_cast<u16>(pass * 128 + kCostLayerComposite));
              rsxSetWaitForIdle(context); // the layer must be in memory before it is sampled
              rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
              bindScreen();
              for (u8 v = 0; v < 8; ++v) rsxSetViewportClip(context, v, static_cast<u16>(width), static_cast<u16>(height));
              useResident(false);
              useFragment(copyFragment.program, copyFragment.offset);
              rsxSetBlendEnable(context, GCM_TRUE);
              rsxSetBlendFunc(context, GCM_ONE, GCM_SRC_ALPHA, GCM_ZERO, GCM_ONE); // the scene's alpha stays
              rsxSetBlendEquation(context, GCM_FUNC_ADD, GCM_FUNC_ADD);
              rsxSetDepthFunc(context, GCM_ALWAYS);
              rsxSetDepthWriteEnable(context, GCM_FALSE);
              const float scale[4] = {width * 0.5f, height * 0.5f, 1.0f, 0.0f};
              const float offset[4] = {width * 0.5f, height * 0.5f, 0.0f, 0.0f};
              rsxSetViewport(context, 0, 0, static_cast<u16>(width), static_cast<u16>(height), 0.0f, 1.0f, scale,
                  offset);
              rsxSetScissor(context, static_cast<u16>(box[0]), static_cast<u16>(box[1]), static_cast<u16>(box[2] - box[0]),
                  static_cast<u16>(box[3] - box[1]));
              BindTexture(particleLayer.texture, false);
              rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, geometryOffset + static_cast<u32>(fxaaIndexByte), 3,
                  GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
              afterDraw();
              CloseRun();
              boundTexture = nullptr;
              rsxSetWaitForIdle(context); // the composite has read the layer before it is cleared again
          };
          // Depth pre-pass (rsx_debug 4): the screen pass's opaque draws (no blending, no alpha
          // test, depth tested and written) are drawn first writing depth only, with the same
          // vertex program, vertices and viewport, so the depth they leave is the depth the
          // draws themselves write. The pass then runs unchanged with its LEQUAL test: a pixel
          // that a later opaque draw covers fails the test and is not shaded. Same final
          // picture: opaque draws replace what is under them, and equal depths still pass, so
          // the last of them wins as before. It stops at the first draw that could depend on
          // the depth so far in another way: fog (reads depth), the HUD (overlay), a draw that
          // writes depth without testing it.
          if (pass == 0 && Debug('4') && !legacyEncode && depthFragment.ucode && !Debug('d') && !Debug('a') &&
              !Debug('1') && !Debug('x') && !tinyScissor) {
              bool started = false, viewportSet = false, scissorSet = false;
              std::array<float, 6> preViewport{};
              std::array<int, 4> preScissor{};
              // 5: alpha-tested draws too, with their own texture and fragment program (the same
              // discard, so the same depth), colour writes still off.
              const bool withAlphaTest = Debug('5');
              unsigned stop = 0;
              for (std::size_t n = 0; n < passCount; ++n) {
                  const std::size_t i = passOrder[n];
                  const auto& b = batches[i];
                  if (b.target != 0) continue;
                  if (b.depthPalette || b.overlay || (!b.depthTest && b.depthWrite)) {
                      stop = b.depthPalette ? 1u : b.overlay ? 2u : 3u;
                      break;
                  }
                  if (!b.depthTest || !b.depthWrite) {
                      ++prepassSkips[2];
                      continue;
                  }
                  if (b.particle || b.lines || b.sampledTarget >= 0 || b.showcaseEnvironmentBlend) {
                      ++prepassSkips[3];
                      continue;
                  }
                  if (!b.indexCount || (b.resident >= 0 && !residents[static_cast<std::size_t>(b.resident)].indexCount) ||
                      (b.texture && !b.untextured && !batchTextures[i])) { // skipped by the pass
                      ++prepassSkips[4];
                      continue;
                  }
                  BlendState state;
                  if (!ReduceGsBlend(b.blend, state) || (state.enabled && !Debug('b'))) {
                      ++prepassSkips[1];
                      continue;
                  }
                  const unsigned preTest = neededAlphaTest(b, batchTextures[i], nullptr);
                  if (preTest && !withAlphaTest) {
                      ++prepassSkips[0];
                      continue;
                  }
                  const int x0 = std::max(0, b.scissor[0]), y0 = std::max(0, b.scissor[1]);
                  const int x1 = std::min<int>(static_cast<int>(surfaceWidth), b.scissor[0] + b.scissor[2]);
                  const int y1 = std::min<int>(static_cast<int>(surfaceHeight), b.scissor[1] + b.scissor[3]);
                  if (x1 <= x0 || y1 <= y0) continue;
                  if (!started) {
                      started = true;
                      ++prepassFrames;
                      rsxSetColorMask(context, 0);
                      rsxSetBlendEnable(context, GCM_FALSE);
                      rsxSetDepthFunc(context, GCM_LEQUAL);
                      rsxSetDepthWriteEnable(context, GCM_TRUE);
                      if (overlayOffset) {
                          overlayOffset = false;
                          rsxSetPolygonOffsetFillEnable(context, GCM_FALSE);
                      }
                  }
                  if (preTest) {
                      // As the pass binds them (texture, program, mode and LOD constants).
                      Texture* texture = batchTextures[i];
                      const Texture* bind = texture && !Debug('w') ? texture : &white;
                      const bool interfaceFilter = b.minification < 0;
                      if (bind != boundTexture || interfaceFilter != boundInterface) {
                          BindTexture(*bind, interfaceFilter);
                          boundTexture = bind;
                          boundInterface = interfaceFilter;
                      }
                      const bool untextured = b.untextured || !texture;
                      const std::array<float, 4> mode{{Debug('T') ? 1.0f : kByteFloats.value[b.textureFunction],
                          kByteFloats.value[preTest], untextured || Debug('u') ? 1.0f : 0.0f,
                          Debug('W') ? 3.0f : Debug('C') ? 2.0f : 0.0f}};
                      useMainFragment(mode, preTest, false);
                      if (mode != boundMode) {
                          SetConstant(modeConstant, mode[0], mode[1], mode[2], mode[3]);
                          boundMode = mode;
                      }
                      std::array<float, 4> lod{};
                      if (b.lodScale > 0.0f && b.textureQScale != 0.0f) {
                          if (b.textureQScale != logQScale) {
                              logQScale = b.textureQScale;
                              log2QScale = static_cast<float>(std::log(std::fabs(logQScale)) * 1.4426950408889634);
                          }
                          lod = {{b.lodScale, 0.0f, b.lodK - b.lodScale * log2QScale, 0.0f}};
                      } else if (b.lodScale > 0.0f) {
                          lod = {{0.0f, -b.lodScale, b.lodK, 0.0f}};
                      }
                      if (lod != boundLod) {
                          SetConstant(lodConstant, lod[0], lod[1], lod[2], lod[3]);
                          boundLod = lod;
                      }
                  } else {
                      useFragment(depthFragment.program, depthFragment.offset);
                  }
                  TimeDraw(static_cast<u16>(pass * 128 + kCostPrepass));
                  const float vw = b.viewport[2] * 0.5f, vh = b.viewport[3] * 0.5f;
                  const float scale[4] = {vw, vh, b.depthRange[1] - b.depthRange[0], 0.0f};
                  const float offset[4] = {b.viewport[0] + vw, b.viewport[1] + vh, b.depthRange[0], 0.0f};
                  const std::array<float, 6> viewportKey{{scale[0], scale[1], scale[2], offset[0], offset[1], offset[2]}};
                  if (!viewportSet || viewportKey != preViewport) {
                      viewportSet = true;
                      rsxSetViewport(context, 0, 0, static_cast<u16>(surfaceWidth), static_cast<u16>(surfaceHeight), 0.0f,
                          1.0f, scale, offset);
                      preViewport = viewportKey;
                  }
                  const std::array<int, 4> scissorKey{{x0, y0, x1 - x0, y1 - y0}};
                  if (!scissorSet || scissorKey != preScissor) {
                      scissorSet = true;
                      rsxSetScissor(context, static_cast<u16>(x0), static_cast<u16>(y0), static_cast<u16>(x1 - x0),
                          static_cast<u16>(y1 - y0));
                      preScissor = scissorKey;
                  }
                  useResident(b.resident >= 0);
                  if (b.resident >= 0) {
                      const auto& resident = residents[static_cast<std::size_t>(b.resident)];
                      setResidentConstants(resident);
                      rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES, residentOffset + resident.indexOffset,
                          resident.indexCount, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
                  } else {
                      rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES,
                          geometryOffset + static_cast<u32>(indexStart) + b.firstIndex * 4u, b.indexCount,
                          GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
                  }
                  ++prepassDraws;
                  afterDraw();
              }
              ++prepassStops[stop];
              if (started) {
                  CloseRun();
                  rsxSetColorMask(context, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
                  // The pass's own state cache starts empty (stateValid): it binds everything again.
              }
          }
        for (std::size_t n = 0; n < passCount; ++n) {
            if (timePhases) { // since the last drawn batch: skipped batches, a pass's set-up
                const std::uint64_t now = __builtin_ppc_get_timebase();
                loopOtherTicks += now - phaseMark;
                phaseMark = batchBegin = now;
            }
            const std::size_t i = legacyEncode ? n : passOrder[n];
            if (!legacyEncode) {
                // The batch after next, and what the next one points at (its own lines were
                // prefetched an iteration ago).
                if (n + 2 < passCount) {
                    const auto* ahead = reinterpret_cast<const char*>(&batches[passOrder[n + 2]]);
                    __builtin_prefetch(ahead);
                    __builtin_prefetch(ahead + 128);
                    __builtin_prefetch(ahead + sizeof(DrawBatch) - 1);
                }
                if (n + 1 < passCount) {
                    const auto next = passOrder[n + 1];
                    if (batches[next].resident >= 0) __builtin_prefetch(&residents[static_cast<std::size_t>(batches[next].resident)]);
                    if (batchTextures[next]) __builtin_prefetch(batchTextures[next]);
                }
            }
            const auto& batch = batches[i];
            if (batch.target != pass) continue;
            const bool candidate = layerFrame && pass == 0 && layerEligible(batch);
            if (!candidate) {
                if (layerOpen) closeLayer();
                layerRunState = 0;
            } else if (layerRunState == 0) {
                planRun(n);
                // A screen's worth of pixels: below, the full-size draws cost about as much as the
                // layer's fixed work saves (run 114: 0.4-0.5 against 0.15 ms a million pixels,
                // plus 0.2-0.6 ms a run).
                layerRunState = layerRunPixels >= static_cast<double>(width) * height ? 1 : 2;
                if (layerRunState == 2) ++layerSmallRuns;
            }
            const bool toLayer = candidate && layerRunState == 1;
            if (layerFrame && pass == 0 && batch.particle && !candidate && !batch.overlay) {
                ++layerFallbacks;
                ++layerRejects[static_cast<std::size_t>(std::max(0, layerReason(batch)))];
            }
            if (pass == 0 && fxaaPending && batch.overlay) resolveFxaa();
            if (batch.resident >= 0 && !residents[static_cast<std::size_t>(batch.resident)].indexCount) continue;
            HP2_RENDER_DETAIL(300000 + static_cast<int>(i));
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
            int x1 = std::min<int>(static_cast<int>(surfaceWidth), batch.scissor[0] + batch.scissor[2]);
            int y1 = std::min<int>(static_cast<int>(surfaceHeight), batch.scissor[1] + batch.scissor[3]);
            if (x1 <= x0 || y1 <= y0 || !batch.indexCount) continue;
            if (tinyScissor) {
                x1 = std::min(x1, x0 + 8);
                y1 = std::min(y1, y0 + 8);
            }
            phase(0); // checks: skips, blend reduction, scissor

            if (toLayer && !layerOpen) openLayer();
            if (toLayer && (layerBox[2] <= layerBox[0] || layerBox[3] <= layerBox[1])) continue; // off screen
            if (toLayer) ++layerBatches;
            if (Debug('b')) blend.enabled = false;
            // Every batch that gets here is drawn (fog included): its state commands and draw
            // belong to its category's run.
            TimeDraw(static_cast<u16>(pass * 128 +
                (batch.depthPalette ? kCostFog : toLayer ? kCostLayerDraw : (batch.sourceKind & 31) + (blend.enabled ? 32 : 0))));
            BlendKey blendKey{blend.enabled, 0, 0, 0, 0, toLayer};
            if (toLayer && !blend.enabled) { // replaces: the layer's colour is the draw's, nothing shows through
                blendKey.enabled = true;
                blendKey.source = GCM_ONE;
                blendKey.destination = GCM_ZERO;
                blendKey.equation = GCM_FUNC_ADD;
            }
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
                rsxSetBlendEnable(context, blendKey.enabled ? GCM_TRUE : GCM_FALSE);
                if (blendKey.enabled) {
                    // In the layer, alpha is the share of the scene still showing: scaled by
                    // the draw's destination factor (its colour's own blend is unchanged).
                    rsxSetBlendFunc(context, blendKey.source, blendKey.destination, toLayer ? GCM_ZERO : GCM_ONE,
                        toLayer ? blendKey.destination : GCM_ZERO);
                    rsxSetBlendEquation(context, blendKey.equation, GCM_FUNC_ADD);
                    if (blendKey.colour) rsxSetBlendColor(context, blendKey.colour & 0xff000000u, 0);
                }
                boundBlend = blendKey;
            }
            const u32 depthFunc = batch.depthTest && !Debug('d') ? GCM_LEQUAL : GCM_ALWAYS;
            if (zcullActive && depthFunc == GCM_ALWAYS && batch.depthWrite) {
                rsxSetZCullEnable(context, GCM_FALSE, GCM_FALSE);
                rsxSetZCullInvalidate(context);
                zcullActive = false;
                ++zcullBreaks;
            }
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
            // In the particle layer: the same view at half size.
            const float half = toLayer ? 0.5f : 1.0f;
            const float drawScale[4] = {scale[0] * half, scale[1] * half, scale[2], 0.0f};
            const float drawOffset[4] = {offset[0] * half, offset[1] * half, offset[2], 0.0f};
            const std::array<float, 6> viewportKey{
                {drawScale[0], drawScale[1], drawScale[2], drawOffset[0], drawOffset[1], drawOffset[2]}};
            if (!stateValid || viewportKey != boundViewport) {
                const u32 viewWidth = toLayer ? particleLayer.width : surfaceWidth;
                const u32 viewHeight = toLayer ? particleLayer.height : surfaceHeight;
                rsxSetViewport(context, 0, 0, static_cast<u16>(viewWidth), static_cast<u16>(viewHeight), 0.0f, 1.0f,
                    drawScale, drawOffset);
                boundViewport = viewportKey;
            }
            const int sx0 = toLayer ? x0 / 2 : x0, sy0 = toLayer ? y0 / 2 : y0;
            const int sx1 = toLayer ? (x1 + 1) / 2 : x1, sy1 = toLayer ? (y1 + 1) / 2 : y1;
            const std::array<int, 4> scissorKey{{sx0, sy0, sx1 - sx0, sy1 - sy0}};
            if (!stateValid || scissorKey != boundScissor) {
                rsxSetScissor(context, static_cast<u16>(sx0), static_cast<u16>(sy0), static_cast<u16>(sx1 - sx0),
                    static_cast<u16>(sy1 - sy0));
                boundScissor = scissorKey;
            }
            stateValid = true;
            phase(1); // state: blend, depth, viewport, scissor

            if (batch.depthPalette) {
                // The depth written so far must be in memory before it is sampled.
                rsxSetWaitForIdle(context);
                rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
                useFragment(fogProgram, fogOffset);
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
                SetConstant(modeConstant, batch.depthScale, 0.0f, 0.0f, 0.0f);
                rsxDrawIndexArray(context, GCM_TYPE_TRIANGLES,
                    geometryOffset + static_cast<u32>(indexStart) + batch.firstIndex * 4u, batch.indexCount,
                    GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
                if (Debug('L') || i % kBatchLabelStride == 0) rsxSetWriteBackendLabel(context, kBatchLabel, static_cast<u32>(i));
                afterDraw();
                if (logColours) ++kindTally[batch.sourceKind & 31].drawn;
                boundTexture = nullptr; // the fog units may share the main texture unit
                boundMode = {{-1.0f, -1.0f, -1.0f, -1.0f}};
                continue;
            }
            const Texture* bind = texture && !Debug('w') ? texture : &white;
            const bool interfaceFilter = batch.minification < 0;
            if (bind != boundTexture || interfaceFilter != boundInterface) {
                BindTexture(*bind, interfaceFilter);
                boundTexture = bind;
                boundInterface = interfaceFilter;
            }
            const bool untextured = batch.untextured || !texture;
            const unsigned neededTest = neededAlphaTest(batch, texture, pass == 0 ? &alphaKeeps : nullptr);
            if (neededTest != batch.alphaTest) ++alphaNoops;
            const unsigned alphaTest = Debug('a') ? 0u : neededTest;
            const std::array<float, 4> mode{{Debug('T') ? 1.0f : kByteFloats.value[batch.textureFunction], // T: decal
                kByteFloats.value[alphaTest],
                untextured || Debug('u') ? 1.0f : 0.0f,
                Debug('W') ? 3.0f : Debug('C') ? 2.0f : batch.showcaseEnvironmentBlend ? 1.0f : 0.0f}};
            useMainFragment(mode, alphaTest, batch.particle);
            if (mode != boundMode) {
                SetConstant(modeConstant, mode[0], mode[1], mode[2], mode[3]);
                boundMode = mode;
            }
            // The GS level of detail, (log2(1/|Q|) << L) + K: Q = T / w with a Q scale T (3D
            // views), so L*log2|w| - L*log2|T| + K; else the texture q. 0 for UI: level 0, magnified.
            std::array<float, 4> lod{};
            if (batch.lodScale > 0.0f && batch.textureQScale != 0.0f) {
                if (batch.textureQScale != logQScale) {
                    logQScale = batch.textureQScale;
                    log2QScale = static_cast<float>(std::log(std::fabs(logQScale)) * 1.4426950408889634);
                }
                lod = {{batch.lodScale, 0.0f, batch.lodK - batch.lodScale * log2QScale, 0.0f}};
            } else if (batch.lodScale > 0.0f) {
                lod = {{0.0f, -batch.lodScale, batch.lodK, 0.0f}};
            }
            if (lod != boundLod) {
                SetConstant(lodConstant, lod[0], lod[1], lod[2], lod[3]);
                boundLod = lod;
            }
            phase(2); // texture: binding, fragment program, mode and LOD constants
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
            phase(3); // resident: vertex arrays, transform and lighting constants, polygon offset
            if (recordBatches || logColours) {
                const auto& bound = texture ? *texture : white;
                auto& record = recordBatches ? lastBatches[i] : unrecordedBatch;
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
                residentTriangles += resident.indexCount / 3u;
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
            if (timingFrame && batch.particle && batch.resident < 0 && !batch.lines) {
                // The screen pixels of the particle quads (two triangles of six indices each),
                // inside the scissor: the quad's own area times the part of its bounding box
                // the scissor keeps.
                for (std::uint32_t k = 0; k + 6 <= batch.indexCount; k += 6) {
                    float px[6], py[6];
                    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                    for (int c = 0; c < 6; ++c) {
                        const auto& p = vertexAt(batch.firstIndex + k + static_cast<std::uint32_t>(c)).position;
                        const float w = p[3] != 0.0f ? p[3] : 1.0f;
                        px[c] = offset[0] + scale[0] * p[0] / w;
                        py[c] = offset[1] + scale[1] * p[1] / w;
                        minX = std::min(minX, px[c]);
                        maxX = std::max(maxX, px[c]);
                        minY = std::min(minY, py[c]);
                        maxY = std::max(maxY, py[c]);
                    }
                    float area = 0.0f;
                    for (int t = 0; t < 6; t += 3)
                        area += 0.5f * std::fabs((px[t + 1] - px[t]) * (py[t + 2] - py[t]) -
                            (px[t + 2] - px[t]) * (py[t + 1] - py[t]));
                    const float boxW = maxX - minX, boxH = maxY - minY;
                    const float keptW = std::min(maxX, static_cast<float>(x1)) - std::max(minX, static_cast<float>(x0));
                    const float keptH = std::min(maxY, static_cast<float>(y1)) - std::max(minY, static_cast<float>(y0));
                    ++timingParticleQuads;
                    const float centreX = (minX + maxX) * 0.5f, centreY = (minY + maxY) * 0.5f;
                    const bool offCentre = centreX < batch.viewport[0] || centreX > batch.viewport[0] + batch.viewport[2] ||
                        centreY < batch.viewport[1] || centreY > batch.viewport[1] + batch.viewport[3];
                    timingParticleOffCentre += offCentre ? 1u : 0u;
                    if (boxW > 0.0f && boxH > 0.0f && keptW > 0.0f && keptH > 0.0f) {
                        const double pixels = static_cast<double>(area) * (keptW * keptH) / (boxW * boxH);
                        timingParticlePixels += pixels;
                        if (offCentre) timingParticleOffCentrePixels += pixels;
                    }
                }
            }
            if (Debug('L') || i % kBatchLabelStride == 0) rsxSetWriteBackendLabel(context, kBatchLabel, static_cast<u32>(i));
            afterDraw();
            phase(4); // draw: the record (L, n), the draw, label and flush
            ++loopDrawn;
            if (timePhases) {
                const std::uint64_t ticks = phaseMark - batchBegin;
                if (ticks > kLoopGapTicks) {
                    ++loopGaps;
                    loopGapTicks += ticks;
                } else {
                    ++loopTimed;
                    for (unsigned k = 0; k < kLoopPhases; ++k) loopPhaseTicks[k] += batchPhases[k];
                }
            }
        }
          if (layerOpen) closeLayer();
          if (pass == 0 && fxaaPending) resolveFxaa();
          CloseRun();
          if (pass) { // later passes sample this image
            rsxSetWaitForIdle(context);
            rsxInvalidateTextureCache(context, GCM_INVALIDATE_TEXTURE);
          }
          Stamp(static_cast<u16>(pass * 128 + kCostPassEnd));
        }
        const std::uint64_t loopEnd = __builtin_ppc_get_timebase();
        loopTicks += loopEnd - loopBegin;
        if (timePhases) loopOtherTicks += loopEnd - phaseMark;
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

    HP2_RENDER_DETAIL(1006);
    HP2_PROFILE_SWITCH(hp2::kProfileSubmit);
    StampFrameEnd();
    if (timingFrame && timingCount > 1) timingPending = true;
    rsxSetWriteBackendLabel(context, kFrameLabel, ++labelValue);
    Flip();
    HP2_RENDER_DETAIL(1007);
    const auto end = Clock::now();
    if (traceOn) {
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderEncodeEnd, traceFrame,
            static_cast<u32>(loopDrawn - traceDrawnBefore), traceFlushes, commandWraps - traceWrapsBefore);
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderSupply, traceFrame,
            static_cast<u32>(std::min<std::uint64_t>(traceMaxFlushGap, 0xffffffffu)), traceFlushes, traceEmptySupply);
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGeometry, traceFrame,
            builder.Statistics().triangles, static_cast<u32>(residentTriangles - traceTrianglesBefore));
        gcmControlRegister volatile* control = gcmGetControlRegister();
        hp2::perf::Record(hp2::perf::Lane::Render, hp2::perf::Event::RenderGpuPointers,
            traceFrame, control->get, control->put, 1);
    }

    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    buildMs += ms(built - start);
    uploadMs += ms(uploaded - built);
    submitMs += ms(end - uploaded);
    if (lastFrame.time_since_epoch().count()) frameMs += ms(start - lastFrame);
    lastFrame = start;
    ++periodFrames;
    if (!periodStart.time_since_epoch().count()) {
        periodStart = end;
        periodFlips = g_flipsDone.load(std::memory_order_relaxed);
        periodBlanks = gcmGetVBlankCount();
    }
    if (end - periodStart >= std::chrono::seconds(5)) {
        const double n = periodFrames;
        const auto& s = builder.Statistics();
        unsigned mipmapped = 0;
        std::array<unsigned, 5> zeroShares{}; // textures whose level 0 has alpha-0 texels: none, <0.1%, <1%, <10%, more
        for (const auto& entry : textures) {
            mipmapped += entry.second.gcm.mipmap > 1 ? 1u : 0u;
            const float share = entry.second.zeroAlphaShare;
            ++zeroShares[share <= 0.0f ? 0 : share < 0.001f ? 1 : share < 0.01f ? 2 : share < 0.1f ? 3 : 4];
        }
        char zeroDetail[96];
        std::snprintf(zeroDetail, sizeof(zeroDetail), "zero_alpha_textures=%u/%u/%u/%u/%u", zeroShares[0], zeroShares[1],
            zeroShares[2], zeroShares[3], zeroShares[4]);
        log("rsx.texture_alpha", zeroDetail);
        // The four most frequent hp2_f.fcg modes, draws per frame: "mode:draws,...".
        std::vector<std::pair<std::uint64_t, int>> top;
        for (const auto& entry : generalModes) top.emplace_back(entry.second, entry.first);
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string generalText;
        for (std::size_t k = 0; k < top.size() && k < 4; ++k) {
            char item[32];
            std::snprintf(item, sizeof(item), "%s%04d:%.1f", k ? "," : "", top[k].second,
                static_cast<double>(top[k].first) / std::max(modeFrames, 1u));
            generalText += item;
        }
        if (generalText.empty()) generalText = "-";
        const u32 flips = g_flipsDone.load(std::memory_order_relaxed);
        const u64 blanks = gcmGetVBlankCount();
        char detail[1100];
        std::snprintf(detail, sizeof(detail),
            "frames=%llu avg_frame_ms=%.2f build_ms=%.2f upload_ms=%.2f submit_ms=%.2f commands=%u batches=%u "
            "triangles=%u skipped_passes=%u skipped_targets=%u skipped_samples=%u skipped_blends=%u missing_textures=%u overflow=%u "
            "textures=%u mipmapped=%u texture_kb=%u uploads=%u evictions=%u command_kb=%u command_wraps=%u gpu_wait_ms=%.2f "
            "resident_drawn=%u resident_uploads=%u resident_resets=%u resident_kb=%u lit_vertices=%u reflection_vertices=%u "
            "resident_transforms=%u resident_lightings=%u resident_mergeable=%u bounds_checks=%u bounds_mismatches=%u "
            "resident_triangles=%u fragment_draws=%u/%u/%u/%u particle_draws=%u general_modes=%s shown=%u vblanks=%u "
            "zcull=%u/%u fxaa=%u half_particles=%llu/%llu/%llu half_reject=%llu/%llu/%llu/%llu/%llu/%llu half_small=%llu alpha_noop=%llu alpha_keep=%llu/%llu/%llu/%llu/%llu/%llu prepass=%llu/%llu prepass_skip=%llu/%llu/%llu/%llu/%llu prepass_stop=%llu/%llu/%llu/%llu alternate_uploads=%u",
            static_cast<unsigned long long>(frameNumber), frameMs / n, buildMs / n, uploadMs / n,
            submitMs / n, s.commands, s.batches, s.triangles, s.skippedPasses, s.skippedTargets, skippedSamples,
            skippedBlends, missingTextures, overflow, static_cast<unsigned>(textures.size()), mipmapped, textureBytes / 1024, uploadsThisPeriod,
            evictionsThisPeriod, static_cast<unsigned>((context->current - context->begin) * 4 / 1024), commandWraps, waitMs / n,
            static_cast<unsigned>(residentDrawn / n), residentUploads, residentResets,
            static_cast<unsigned>((residentVertices * kResidentStride + residentIndices * 4u) / 1024u), s.litVertices,
            s.reflectionVertices, s.residentTransforms, s.residentLightings, static_cast<unsigned>(residentMergeable / n),
            ecstasyBoundsChecks.exchange(0, std::memory_order_relaxed),
            ecstasyBoundsMismatches.exchange(0, std::memory_order_relaxed),
            static_cast<unsigned>(residentTriangles / n), static_cast<unsigned>(fragmentDraws[0] / n),
            static_cast<unsigned>(fragmentDraws[1] / n), static_cast<unsigned>(fragmentDraws[2] / n),
            static_cast<unsigned>(fragmentDraws[3] / n), static_cast<unsigned>(fragmentDraws[4] / n),
            generalText.c_str(), flips - periodFlips,
            static_cast<unsigned>(blanks - periodBlanks), static_cast<unsigned>(zcullFrames),
            static_cast<unsigned>(zcullBreaks), static_cast<unsigned>(fxaaFrames),
            static_cast<unsigned long long>(layerRuns), static_cast<unsigned long long>(layerBatches),
            static_cast<unsigned long long>(layerFallbacks), static_cast<unsigned long long>(layerRejects[0]),
            static_cast<unsigned long long>(layerRejects[1]), static_cast<unsigned long long>(layerRejects[2]),
            static_cast<unsigned long long>(layerRejects[3]), static_cast<unsigned long long>(layerRejects[4]),
            static_cast<unsigned long long>(layerRejects[5]), static_cast<unsigned long long>(layerSmallRuns), static_cast<unsigned long long>(alphaNoops),
            static_cast<unsigned long long>(alphaKeeps[0]), static_cast<unsigned long long>(alphaKeeps[1]),
            static_cast<unsigned long long>(alphaKeeps[2]), static_cast<unsigned long long>(alphaKeeps[3]),
            static_cast<unsigned long long>(alphaKeeps[4]), static_cast<unsigned long long>(alphaKeeps[5]),
            static_cast<unsigned long long>(prepassFrames), static_cast<unsigned long long>(prepassDraws),
            static_cast<unsigned long long>(prepassSkips[0]), static_cast<unsigned long long>(prepassSkips[1]),
            static_cast<unsigned long long>(prepassSkips[2]), static_cast<unsigned long long>(prepassSkips[3]),
            static_cast<unsigned long long>(prepassSkips[4]), static_cast<unsigned long long>(prepassStops[0]),
            static_cast<unsigned long long>(prepassStops[1]), static_cast<unsigned long long>(prepassStops[2]),
            static_cast<unsigned long long>(prepassStops[3]), alternateUploads);
        periodFlips = flips;
        periodBlanks = blanks;
        log("rsx.stats", detail);
        // The batch loop: ms a frame, drawn batches a frame and ns a drawn batch; with h, ns a
        // timed batch for each phase, the rest (skipped batches, pass set-up) in ms a frame,
        // and the gaps (batches longer than 20 us) a frame with their ms.
        static const double nsPerTick = 1e9 / static_cast<double>(sysGetTimebaseFrequency());
        const double drawn = static_cast<double>(loopDrawn);
        const double perDrawn = drawn ? 1.0 / drawn : 0.0;
        int used = std::snprintf(detail, sizeof(detail),
            "frames=%u loop_ms=%.2f drawn=%.0f loop_ns_per_drawn=%.0f binds=%.2f programs=%.2f constants=%.2f "
            "arrays=%.2f",
            periodFrames, static_cast<double>(loopTicks) * nsPerTick / 1e6 / n, drawn / n,
            drawn ? static_cast<double>(loopTicks) * nsPerTick / drawn : 0.0, static_cast<double>(loopBinds) * perDrawn,
            static_cast<double>(loopPrograms) * perDrawn, static_cast<double>(loopConstants) * perDrawn,
            static_cast<double>(loopArrays) * perDrawn);
        if (loopTimed && used > 0 && static_cast<std::size_t>(used) < sizeof(detail)) {
            const double timed = static_cast<double>(loopTimed);
            std::snprintf(detail + used, sizeof(detail) - static_cast<std::size_t>(used),
                " timed=%.0f checks_ns=%.0f state_ns=%.0f texture_ns=%.0f resident_ns=%.0f draw_ns=%.0f other_ms=%.2f "
                "gaps=%.1f gap_ms=%.2f",
                timed / n, static_cast<double>(loopPhaseTicks[0]) * nsPerTick / timed,
                static_cast<double>(loopPhaseTicks[1]) * nsPerTick / timed,
                static_cast<double>(loopPhaseTicks[2]) * nsPerTick / timed,
                static_cast<double>(loopPhaseTicks[3]) * nsPerTick / timed,
                static_cast<double>(loopPhaseTicks[4]) * nsPerTick / timed,
                static_cast<double>(loopOtherTicks) * nsPerTick / 1e6 / n, static_cast<double>(loopGaps) / n,
                static_cast<double>(loopGapTicks) * nsPerTick / 1e6 / n);
        }
        log("rsx.loop", detail);
        loopTicks = loopDrawn = loopTimed = loopOtherTicks = loopGaps = loopGapTicks = 0;
        loopBinds = loopPrograms = loopConstants = loopArrays = 0;
        loopPhaseTicks = {};
        buildMs = uploadMs = submitMs = frameMs = waitMs = 0;
        periodFrames = 0;
        periodStart = end;
        alternateUploads = 0;
        uploadsThisPeriod = evictionsThisPeriod = skippedSamples = skippedBlends = missingTextures = overflow = 0;
        reuploadLogs = 8;
        residentDrawn = residentUploads = residentResets = residentMergeable = 0;
        residentTriangles = 0;
        fragmentDraws = {};
        generalModes.clear();
        modeFrames = 0;
        zcullFrames = zcullBreaks = fxaaFrames = 0;
        layerRuns = layerBatches = layerFallbacks = 0;
        layerRejects = {};
        layerSmallRuns = 0;
        prepassFrames = prepassDraws = alphaNoops = 0;
        alphaKeeps = {};
        prepassSkips = {};
        prepassStops = {};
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
        const auto traceTicket = pendingTraceTicket;
        pendingFrame = nullptr;
        lock.unlock();
        std::exception_ptr failure;
        try {
            hp2::HoldAbVariant(); // the game thread waits in the hand-off: this frame's A/B variant
            HP2_PROFILE(hp2::kProfileSubmit);
            Render(*frame, traceTicket);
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
    const auto traceTicket = hp2::perf::GameFrame();
    if (!threaded) {
        Render(frame, traceTicket);
        return;
    }
    if (hp2::perf::Enabled())
        hp2::perf::Record(hp2::perf::Lane::Game, hp2::perf::Event::WaitPriorRenderBegin, traceTicket);
    WaitIdle(); // the builder, command buffer and RSX memory belong to one frame at a time
    if (hp2::perf::Enabled())
        hp2::perf::Record(hp2::perf::Lane::Game, hp2::perf::Event::WaitPriorRenderEnd, traceTicket);
    if (!renderThreadStarted) {
        char name[] = "hp2_render";
        if (sysThreadCreate(&renderThread, RenderThreadEntry, this, 1001, 4 * 1024 * 1024, THREAD_JOINABLE, name) != 0) {
            log("rsx.render_thread", "cannot create the render thread; rendering on the game thread");
            threaded = false;
            Render(frame, traceTicket);
            return;
        }
        renderThreadStarted = true;
    }
    std::unique_lock<std::mutex> lock(renderMutex);
    pendingFrame = &frame;
    pendingTraceTicket = traceTicket;
    renderBusy = true;
    frameRetired = false;
    renderWake.notify_one();
    if (hp2::perf::Enabled())
        hp2::perf::Record(hp2::perf::Lane::Game, hp2::perf::Event::WaitRetirementBegin, traceTicket);
    renderDone.wait(lock, [&] { return frameRetired; });
    if (hp2::perf::Enabled())
        hp2::perf::Record(hp2::perf::Lane::Game, hp2::perf::Event::WaitRetirementEnd, traceTicket);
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
void RsxDevice::PresentBlank()
{
    auto& impl = *impl_;
    impl.SetRenderTarget(impl.currentBuffer);
    rsxSetClearColor(impl.context, 0xff000000u);
    rsxClearSurface(impl.context, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
    impl.Flip();
}

unsigned RsxDevice::Width() const noexcept
{
    return impl_->Picture(impl_->fourThree.load(std::memory_order_relaxed)).logicalWidth;
}
void RsxDevice::SetFourThree(bool on) noexcept { impl_->fourThree.store(on, std::memory_order_relaxed); }
unsigned RsxDevice::Height() const noexcept { return impl_->height; }
bool RsxDevice::MaterializesDrawOrder() const noexcept
{
    return impl_->materializeOrder.load(std::memory_order_relaxed);
}

} // namespace rsx
} // namespace render
} // namespace hp2
