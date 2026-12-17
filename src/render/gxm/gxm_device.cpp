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
#include "indep/inc/NativeProfile.hpp"
#include "src/render/gxm/gxm_device.hpp"

#include "src/render/common/draw_list.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/Texture.hpp"
#include "indep/inc/FlailerChunks.hpp"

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
#include <condition_variable>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <stdexcept>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace hp2 {
namespace render {
namespace gxm {
namespace {

// Overlap check (deferred retirement): digests of the objects a frame's commands borrow, by
// kind, taken at the hand-off and again at retirement. A kind whose digest changed was
// written by the game thread while the render thread read the frame.
enum BorrowKind : unsigned {
    kBorrowPolygon, kBorrowParticles, kBorrowWorldStrip, kBorrowStrip, kBorrowTexture, kBorrowPixels,
    kBorrowPalette, kBorrowDepthPalette, kBorrowFocus, kBorrowLightMaterial, kBorrowTarget, kBorrowGlobals,
    kBorrowKinds
};
constexpr const char* kBorrowNames[kBorrowKinds] = {"polygon", "particles", "world_strip", "strip", "texture",
    "pixels", "palette", "depth_palette", "focus", "light_material", "target", "globals"};
using BorrowDigest = std::array<std::uint64_t, kBorrowKinds>;

void DigestBytes(std::uint64_t& hash, const void* data, std::size_t size)
{
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 0x100000001B3ull;
}
template <typename T>
void DigestValue(std::uint64_t& hash, const T& value) { DigestBytes(hash, &value, sizeof(value)); }
template <typename T>
void DigestVector(std::uint64_t& hash, const std::vector<T>& values)
{
    DigestValue(hash, values.size());
    if (!values.empty()) DigestBytes(hash, values.data(), values.size() * sizeof(T));
}
// Pixel bytes are sampled (4 KB from the start, middle and end): a view that moves shows in
// the texture's own digest, content written in place in the samples.
void DigestSampled(std::uint64_t& hash, const std::uint8_t* data, std::size_t size)
{
    constexpr std::size_t kPiece = 4096;
    if (size <= 3 * kPiece) {
        DigestBytes(hash, data, size);
        return;
    }
    DigestBytes(hash, data, kPiece);
    DigestBytes(hash, data + size / 2 - kPiece / 2, kPiece);
    DigestBytes(hash, data + size - kPiece, kPiece);
}
std::uint64_t DigestTexture(BorrowDigest& digest, const TextureInfo& texture)
{
    std::uint64_t own = 0xCBF29CE484222325ull;
    auto& info = digest[kBorrowTexture];
    DigestValue(info, texture.descriptor);
    DigestValue(info, texture.linkedTexture);
    DigestValue(info, texture.pixelBytes);
    DigestValue(info, texture.paletteBytes);
    DigestValue(info, texture.requiresDepthSort);
    DigestValue(info, texture.drawFlag4Enabled);
    if (texture.descriptor) DigestValue(info, *texture.descriptor);
    const auto view = [&](const TextureByteView& bytes, std::uint64_t& hash) {
        const auto* data = bytes.Data();
        DigestValue(info, data);
        DigestValue(info, bytes.size);
        DigestValue(info, bytes.nativeLinearPalette);
        DigestValue(own, data);
        DigestValue(own, bytes.size);
        if (data) {
            std::uint64_t sampled = 0xCBF29CE484222325ull;
            DigestSampled(sampled, data, bytes.size);
            DigestValue(hash, sampled);
            DigestValue(own, sampled);
        }
    };
    view(texture.pixels, digest[kBorrowPixels]);
    view(texture.palette, digest[kBorrowPalette]);
    DigestValue(own, info);
    return own;
}
using TextureDigests = std::unordered_map<const TextureInfo*, std::uint64_t>;
// Each borrowed object is digested once (the first command that names it); textures also
// one by one, so that a changed texture can be named.
BorrowDigest DigestBorrowed(const EcstasyFrame& frame, TextureDigests& textures)
{
    BorrowDigest digest;
    digest.fill(0xCBF29CE484222325ull);
    textures.clear();
    std::unordered_map<const void*, bool> seen;
    const auto first = [&](const void* object) { return seen.emplace(object, true).second; };
    for (const auto& draw : frame.Commands()) {
        if (draw.polygon && first(draw.polygon)) DigestValue(digest[kBorrowPolygon], *draw.polygon);
        if (draw.particleGroup && first(draw.particleGroup)) DigestVector(digest[kBorrowParticles], *draw.particleGroup);
        if (draw.worldStrip && first(draw.worldStrip)) DigestVector(digest[kBorrowWorldStrip], *draw.worldStrip);
        if (draw.strip && first(draw.strip)) {
            auto& hash = digest[kBorrowStrip];
            DigestVector(hash, draw.strip->positions);
            DigestVector(hash, draw.strip->normals);
            DigestVector(hash, draw.strip->textureCoordinates);
            DigestVector(hash, draw.strip->colors);
            DigestValue(hash, draw.strip->flags);
            DigestValue(hash, draw.strip->drawDisableMask);
        }
        for (const auto* texture : {draw.texture, draw.orderingTexture})
            if (texture && first(texture)) textures[texture] = DigestTexture(digest, *texture);
        if (draw.depthPalette && first(draw.depthPalette)) DigestValue(digest[kBorrowDepthPalette], *draw.depthPalette);
        if (draw.focus && first(draw.focus)) DigestValue(digest[kBorrowFocus], *draw.focus);
        if (draw.lightMaterial && first(draw.lightMaterial)) {
            auto& hash = digest[kBorrowLightMaterial];
            DigestValue(hash, draw.lightMaterial->key);
            DigestValue(hash, draw.lightMaterial->coefficients);
            DigestValue(hash, draw.lightMaterial->nativeDomain);
        }
        if (draw.target && first(draw.target)) DigestValue(digest[kBorrowTarget], *draw.target);
        if (draw.sampledTarget && first(draw.sampledTarget)) DigestValue(digest[kBorrowTarget], *draw.sampledTarget);
    }
    DigestValue(digest[kBorrowGlobals], fogSettings);
    DigestValue(digest[kBorrowGlobals], focusSettings);
    return digest;
}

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
// Resident solid strips (DrawBatch::resident, the PS3's path): 11 floats per vertex (position,
// normal, uv, authored colour), then 32-bit indices, uploaded once per strip and drawn by
// hp2_rv, which transforms and lights them as the CPU path does.
constexpr unsigned kResidentVertexBytes = 20u * 1024u * 1024u;
constexpr unsigned kResidentIndexBytes = 4u * 1024u * 1024u;
constexpr unsigned kResidentStride = 11u * sizeof(float);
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

// Resident solid strips: the PS3's resident path (src/render/rsx/shaders/hp2_v.vcg, uResident.x
// = 1) unchanged: transform, diffuse and specular lighting follow the CPU path
// (EvaluateNativeVertexColor through EcstasyGpuLighting), including its truncation; specular
// uses pow where the CPU interpolates a 1025-sample table of the same curve. Same outputs as
// hp2_v. aPosition local position, aNormal normal, aTexcoord uv, aColor the authored colour
// (5-bit channel / 16). The uniforms are hp2_v.vcg's (described there).
constexpr char kResidentVertexSource[] = R"cg(
void main(float3 aPosition, float3 aNormal, float2 aTexcoord, float3 aColor,
    uniform float4 uResident, uniform float4 uColumn0, uniform float4 uColumn1, uniform float4 uColumn2,
    uniform float4 uColumn3, uniform float4 uUnit, uniform float4 uLight, uniform float4 uAmbient,
    uniform float4 uDiffuse0, uniform float4 uDiffuse1, uniform float4 uDiffuse2,
    uniform float4 uDirection0, uniform float4 uDirection1, uniform float4 uDirection2,
    uniform float4 uSpecular0, uniform float4 uSpecular1, uniform float4 uSpecular2,
    uniform float4 uEye, uniform float4 uShine, uniform float4 uShine2,
    uniform float4 uReflect, uniform float4 uEnvironment0, uniform float4 uEnvironment1,
    uniform float4 uEnvironment2, uniform float4 uEnvironmentAlpha,
    out float4 vPosition : POSITION, out float4 vTexcoord : TEXCOORD0, out float4 vColor : TEXCOORD1)
{
    float4 local = float4(aPosition + uUnit.xyz, uUnit.w);
    float4 position = uColumn0 * local.x;
    position = position + uColumn1 * local.y;
    position = position + uColumn2 * local.z;
    position = position + uColumn3 * local.w;
    float3 texcoord = float3(aTexcoord + uResident.zw, 1.0);

    float3 relative = aPosition - uEye.xyz;
    float twice = 2.0 * dot(relative, aNormal);
    float3 reflection = relative - aNormal * twice;
    float squared = dot(reflection, reflection);
    reflection = reflection * (squared > 0.0 ? rsqrt(squared) : 0.0);
    float3 reflected = float3(dot(uDirection0.xyz, reflection), dot(uDirection1.xyz, reflection),
        dot(uDirection2.xyz, reflection));
    float3 base = max(max(reflected, uShine2.xxx), 1e-30);
    float3 specular = uShine.y * pow(base, uShine.xxx) * uShine2.y;
    float alphaSpecular = uShine.w * pow(base.x, uShine.z) * uShine2.z;

    float4 value = uAmbient;
    value = value + uDiffuse0 * max(dot(uDirection0.xyz, aNormal), 0.0);
    value = value + uDiffuse1 * max(dot(uDirection1.xyz, aNormal), 0.0);
    value = value + uDiffuse2 * max(dot(uDirection2.xyz, aNormal), 0.0);
    value = value + uSpecular0 * specular.x;
    value = value + uSpecular1 * specular.y;
    value = value + uSpecular2 * specular.z;
    value.rgb = value.rgb * (1.0 + (aColor * 128.0 - 255.0) * uLight.z);
    float4 litColour = floor(clamp(value, 0.0, 255.0)) / 128.0;
    float alpha = floor(clamp(uShine2.w + uLight.w * alphaSpecular, 0.0, 255.0)) / 128.0;

    float4 colour = float4(aColor, 1.0);
    colour = lerp(colour, litColour, uLight.x);
    colour.a = lerp(colour.a, alpha, uLight.y) * uResident.y;

    if (uReflect.x > 0.5) {
        float3 mapped = float3(dot(uEnvironment0.xyz, reflection), dot(uEnvironment1.xyz, reflection),
            dot(uEnvironment2.xyz, reflection));
        float lifted = mapped.z + 1.0;
        float sphere = mapped.x * mapped.x + mapped.y * mapped.y + lifted * lifted;
        float inverse = sphere > 0.0 ? rsqrt(sphere) : 0.0;
        texcoord = float3(0.5 + mapped.x * inverse * 0.5, 0.5 + mapped.y * inverse * 0.5, 1.0);
        float wrapped = uEnvironmentAlpha.x + uEnvironmentAlpha.y * mapped.z;
        wrapped = sign(wrapped) * floor(abs(wrapped));
        wrapped = wrapped - 256.0 * floor(wrapped * (1.0 / 256.0));
        colour.rgb = lerp(float3(1.0, 1.0, 1.0), colour.rgb, uReflect.y);
        colour.a = wrapped / 128.0 * uReflect.z;
    }
    vPosition = position;
    vTexcoord = float4(texcoord, position.w);
    vColor = colour;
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

// The same rules with one draw state fixed at compile time: the same pixels, without the
// per-pixel tests. It matters on this GPU: one program with `discard` in it turns off hidden
// surface removal for every draw that uses it, so each overlapped pixel of the opaque world
// was shaded in full, and a computed LOD makes each texture read wait for the shader.
// Variant bits: 0..1 TFX, 2..3 alpha test, 4 untextured, 5 Select Car premultiply, 6 FIX alpha,
// 7..8 LOD (0: one mip level, nothing to choose; 1: from the clip w; 2: from q; 3: constant),
// 9 q is 1 at every vertex.
enum : std::uint32_t {
    kVariantUntextured = 1u << 4, kVariantPremultiply = 1u << 5, kVariantConstantAlpha = 1u << 6,
    kVariantLodShift = 7, kVariantUnitQ = 1u << 9, kVariantCount = 1u << 10,
};
std::string FragmentVariantSource(std::uint32_t variant)
{
    const auto function = variant & 3u, test = (variant >> 2) & 3u, lod = (variant >> kVariantLodShift) & 3u;
    const bool untextured = variant & kVariantUntextured, unitQ = variant & kVariantUnitQ;
    std::string source = "float4 main(float4 vTexcoord : TEXCOORD0, float4 vColor : TEXCOORD1";
    if (!untextured) source += ", uniform sampler2D uTexture : TEXUNIT0";
    if (!untextured && lod) source += ", uniform float4 uLod";
    if (variant & kVariantConstantAlpha) source += ", uniform float4 uBlend";
    source += ") : COLOR\n{\n    float4 r;\n";
    if (untextured) {
        source += "    r = float4(vColor.rgb * (128.0 / 255.0), vColor.a);\n";
    } else {
        if (lod == 0) {
            source += unitQ ? "    float4 s = tex2D(uTexture, vTexcoord.xy);\n"
                            : "    float4 s = tex2Dproj(uTexture, vTexcoord.xyz);\n";
        } else {
            source += lod == 1 ? "    float lod = uLod.x * log2(abs(vTexcoord.w)) + uLod.z;\n"
                : lod == 2     ? "    float lod = uLod.y * log2(abs(vTexcoord.z)) + uLod.z;\n"
                               : "    float lod = uLod.z;\n";
            source += unitQ ? "    float4 s = tex2Dlod(uTexture, float4(vTexcoord.xy, 0.0, lod));\n"
                            : "    float4 s = tex2Dlod(uTexture, float4(vTexcoord.xy / vTexcoord.z, 0.0, lod));\n";
        }
        source += "    s.a = s.a * (255.0 / 128.0);\n";
        source += function == 0 ? "    r = s * vColor;\n"
            : function == 1     ? "    r = s;\n"
            : function == 2     ? "    r = float4(s.rgb * vColor.rgb + vColor.a, s.a + vColor.a);\n"
                                : "    r = float4(s.rgb * vColor.rgb + vColor.a, s.a);\n";
    }
    if (test == 1) source += "    if (r.a <= 0.0) discard;\n";
    if (test >= 2) source += "    if (floor(clamp(r.a * 128.0, 0.0, 255.0)) <= 48.0) discard;\n";
    if (variant & kVariantPremultiply)
        source += "    float3 source = floor(clamp(r.rgb * 255.0, 0.0, 255.0)) / 255.0;\n"
                  "    r.rgb = source * (floor(clamp(r.a * 128.0, 0.0, 255.0)) / 128.0);\n";
    if (variant & kVariantConstantAlpha) source += "    r.a = uBlend.y;\n";
    source += "    return r;\n}\n";
    return source;
}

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
    std::vector<std::uint8_t> vertexGxp, fragmentGxp, fogGxp, residentGxp;
    SceGxmShaderPatcherId vertexId{}, fragmentId{}, fogId{}, residentId{};
    SceGxmVertexProgram* vertexProgram{};
    // Resident solid strips (see kResidentVertexSource): the program, its default uniform
    // buffer's layout (word offsets of each uniform, as named in kResidentNames) and a staging
    // copy that each resident draw copies whole into the buffer it reserves.
    bool residentStrips{true};
    SceGxmVertexProgram* residentProgram{};
    enum ResidentConstant { kResident, kColumn0, kUnit = 5, kLight, kAmbient, kDiffuse0, kDirection0 = 11, kSpecular0 = 14,
        kEye = 17, kShine, kShine2, kReflect, kEnvironment0, kEnvironmentAlpha = 24, kResidentConstants };
    std::array<unsigned, kResidentConstants> residentWords{};
    std::vector<float> residentUniforms;
    MemoryBlock residentBlock;
    // Which strips are in residentBlock: Strip::residency, valid in this generation (a reset
    // starts a new one).
    std::uint32_t residentGeneration{1};
    unsigned residentVertices{}, residentIndices{};
    std::uint32_t residentUploadsThisPeriod{}, residentResets{}, residentDrawsThisPeriod{};
    // Textures compared by content (not trusted as immutable) and their bytes, this period.
    std::uint32_t hashedThisPeriod{};
    std::uint64_t hashedBytesThisPeriod{};
    void PrepareResidents();
    const SceGxmProgramParameter* modeParameter{};
    const SceGxmProgramParameter* blendParameter{};
    const SceGxmProgramParameter* lodParameter{};
    const SceGxmProgramParameter* fogParameter{};
    std::unordered_map<std::uint32_t, SceGxmFragmentProgram*> fragmentPrograms;
    // FragmentVariantSource's programs, made when a draw first needs one. failed: the uber
    // program (hp2_f) draws that state instead.
    struct FragmentVariant {
        std::vector<std::uint8_t> gxp;
        SceGxmShaderPatcherId id{};
        const SceGxmProgramParameter* blend{};
        const SceGxmProgramParameter* lod{};
        bool failed{};
        unsigned draws{};
    };
    std::array<std::unique_ptr<FragmentVariant>, kVariantCount> variants;
    const FragmentVariant* Variant(std::uint32_t bits);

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
    // Keyed as on the PS3: storage published read-only is also keyed by its pixels and palette,
    // so a texture animated by swapping frames (a cycle of a dozen buffers) keeps a copy of
    // each frame instead of decoding the next one every frame.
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
                return (h ^ reinterpret_cast<std::uintptr_t>(p)) * static_cast<std::size_t>(0x9e3779b9u);
            };
            return mix(mix(mix(0, k.info), k.pixels), k.palette);
        }
    };
    std::unordered_map<TextureKey, Texture, TextureKeyHash> textures;
    PoolAllocator pool;
    unsigned poolUsed{};
    // Pool blocks a queued frame may still read: released once completedFrame reaches .first.
    std::deque<std::pair<std::uint64_t, std::pair<unsigned, unsigned>>> pendingReleases;
    SceGxmTexture whiteTexture{};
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
    std::uint32_t drawCallsThisPeriod{}, sameStateDrawsThisPeriod{};
    struct PassBatch {
        const DrawBatch* batch;
        const ResidentStrip* resident;
        SceGxmTexture* texture;
        std::uint32_t firstIndex; // in the slot
        std::uint32_t part;       // of the draw list
    };
    std::array<std::vector<PassBatch>, 15> passBatches; // by DrawBatch::target
    double endMs{}, queueMs{};
    std::uint32_t scenesThisPeriod{}, fogSplitsThisPeriod{}, waitsThisPeriod{}, offscreenThisPeriod{};
    double buildMs{}, uploadMs{}, drawMs{}, frameMs{}, waitMs{};
    // The upload phase's parts: residents, geometry copy, texture resolve, frame retirement.
    double prepareMs{}, copyMs{}, resolveMs{}, retireMs{}, releaseMs{};
    // The frame's commands, posed strips and world polygons, handed over at retirement and
    // destroyed after the flip, while the game thread goes on (as the PS3 renderer does).
    EcstasyFrame::RetiredStorage retiredFrame;
    unsigned periodFrames{};
    unsigned slowUploadsLogged{}, reuploadsLogged{};
    std::uint32_t resolveCallsThisPeriod{};
    double uploadTimeMs{}, decodeTimeMs{};
    std::chrono::steady_clock::time_point periodStart{};
    std::chrono::steady_clock::time_point lastFrame{};

    void Initialize();
    void Shutdown();
    void CreateFragmentProgram(std::uint32_t key, const BlendState& blend, bool enabled);
    static bool ReduceBlend(const DrawBatch& batch, BlendState& blend, bool& constantAlpha);
    SceGxmFragmentProgram* FragmentProgram(ProgramKind kind, const DrawBatch& batch, bool& constantAlpha,
        bool resident = false, const FragmentVariant* variant = nullptr, std::uint32_t variantBits = 0);
    SceGxmTexture* ResolveTexture(const TextureInfo& texture);
    bool Upload(const TextureInfo& texture, Texture& entry);
    void ReleaseLater(unsigned offset, unsigned bytes);
    void RetireReleases();
    void Evict(unsigned needed);
    bool EnsureOffscreen(int id, int width, int height);
    void WaitForSlot(unsigned slot);
    void Render(EcstasyFrame& frame);

    // Render thread, as on the PS3: the game thread hands each frame over (Submit) and waits
    // only until Render has retired it (frame.Complete(), once the geometry is copied, the
    // residents uploaded and the textures resolved); building the GXM commands and queueing
    // the flip then overlap the game's next update and capture. Everything after retirement
    // uses only the device's and the builder's own data. threaded false keeps the serial path.
    bool threaded{true};
    std::thread renderThread;
    std::mutex renderMutex;
    std::condition_variable renderWake, renderDone;
    EcstasyFrame* pendingFrame{};
    bool renderBusy{}, frameRetired{}, renderStop{};
    // Deferred retirement (SetDeferredRetirement): Submit returns at the hand-off and
    // WaitRetired waits for the retirement; retirePending is the game thread's own.
    bool deferRetire{}, overlapCheck{}, retirePending{};
    BorrowDigest handoffDigest{};
    TextureDigests handoffTextures, retiredTextures;
    unsigned changedTexturesLogged{};
    std::array<unsigned, kBorrowKinds> overlapChanges{};
    unsigned overlapChecks{};
    void WaitRetired();
    std::exception_ptr renderFailure;
    void RenderLoop();
    void Submit(EcstasyFrame& frame);   // game thread
    void WaitIdle();                    // game thread: the previous frame fully submitted
    void SignalRetired();               // render thread, right after frame.Complete()
    void StopRenderThread() noexcept;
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
    // Rings four times the defaults: a race frame reserves a vertex uniform block (about
    // 500 bytes) for most of its ~4000 draws, which filled the default 2 MB vertex ring once a
    // frame; libgxm then waits inside the draw calls for the GPU to free space.
    constexpr unsigned kVdmRing = 4 * SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    constexpr unsigned kVertexRing = 4 * SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    constexpr unsigned kFragmentRing = 4 * SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    constexpr unsigned kFragmentUsseRing = 4 * SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    vdmRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kVdmRing,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_vdm");
    vertexRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kVertexRing,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_vertex_ring");
    fragmentRing = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kFragmentRing,
        SCE_GXM_MEMORY_ATTRIB_READ, "gxm_fragment_ring");
    fragmentUsseRing = AllocateUsse(kFragmentUsseRing, true, fragmentUsseRingOffset);

    contextHost = std::malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    SceGxmContextParams contextParams{};
    contextParams.hostMem = contextHost;
    contextParams.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    contextParams.vdmRingBufferMem = vdmRing.base;
    contextParams.vdmRingBufferMemSize = kVdmRing;
    contextParams.vertexRingBufferMem = vertexRing.base;
    contextParams.vertexRingBufferMemSize = kVertexRing;
    contextParams.fragmentRingBufferMem = fragmentRing.base;
    contextParams.fragmentRingBufferMemSize = kFragmentRing;
    contextParams.fragmentUsseRingBufferMem = fragmentUsseRing.base;
    contextParams.fragmentUsseRingBufferMemSize = kFragmentUsseRing;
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
    const unsigned patcherBufferSize = 256 * 1024, patcherUsseSize = 256 * 1024;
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
    if (residentStrips && !AcquireShader("hp2_rv", kResidentVertexSource, false, residentGxp, log)) {
        log("gxm.resident", "hp2_rv unavailable: strips are transformed on the CPU");
        residentStrips = false;
    }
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
    if (residentStrips) {
        const auto* residentProgramGxp = reinterpret_cast<const SceGxmProgram*>(residentGxp.data());
        if (sceGxmShaderPatcherRegisterProgram(patcher, residentProgramGxp, &residentId) < 0)
            throw std::runtime_error("sceGxmShaderPatcherRegisterProgram (hp2_rv) failed");
        const char* residentAttributes[] = {"aPosition", "aNormal", "aTexcoord", "aColor"};
        const unsigned residentComponents[] = {3, 3, 2, 3};
        const unsigned residentOffsets[] = {0, 12, 24, 32};
        SceGxmVertexAttribute residentAttribute[4]{};
        for (int i = 0; i < 4; ++i) {
            const auto* parameter = sceGxmProgramFindParameterByName(residentProgramGxp, residentAttributes[i]);
            if (!parameter) throw std::runtime_error(std::string("hp2_rv lacks ") + residentAttributes[i]);
            residentAttribute[i].streamIndex = 0;
            residentAttribute[i].offset = static_cast<unsigned short>(residentOffsets[i]);
            residentAttribute[i].format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            residentAttribute[i].componentCount = static_cast<unsigned char>(residentComponents[i]);
            residentAttribute[i].regIndex = static_cast<unsigned short>(sceGxmProgramParameterGetResourceIndex(parameter));
        }
        SceGxmVertexStream residentStream{};
        residentStream.stride = kResidentStride;
        residentStream.indexSource = SCE_GXM_INDEX_SOURCE_INDEX_32BIT;
        if (sceGxmShaderPatcherCreateVertexProgram(patcher, residentId, residentAttribute, 4, &residentStream, 1,
                &residentProgram) < 0)
            throw std::runtime_error("sceGxmShaderPatcherCreateVertexProgram (hp2_rv) failed");
        static const char* const kResidentNames[kResidentConstants] = {"uResident", "uColumn0", "uColumn1", "uColumn2",
            "uColumn3", "uUnit", "uLight", "uAmbient", "uDiffuse0", "uDiffuse1", "uDiffuse2", "uDirection0", "uDirection1",
            "uDirection2", "uSpecular0", "uSpecular1", "uSpecular2", "uEye", "uShine", "uShine2", "uReflect",
            "uEnvironment0", "uEnvironment1", "uEnvironment2", "uEnvironmentAlpha"};
        unsigned words = 0;
        for (int i = 0; i < kResidentConstants; ++i) {
            const auto* parameter = sceGxmProgramFindParameterByName(residentProgramGxp, kResidentNames[i]);
            if (!parameter) throw std::runtime_error(std::string("hp2_rv lacks ") + kResidentNames[i]);
            residentWords[i] = sceGxmProgramParameterGetResourceIndex(parameter);
            words = std::max(words, residentWords[i] + 4);
        }
        words = std::max(words, static_cast<unsigned>(sceGxmProgramGetDefaultUniformBufferSize(residentProgramGxp) / 4));
        residentUniforms.assign(words, 0.0f);
        residentBlock = AllocateGpu(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, kResidentVertexBytes + kResidentIndexBytes,
            SCE_GXM_MEMORY_ATTRIB_READ, "gxm_resident");
        char residentDetail[96];
        std::snprintf(residentDetail, sizeof(residentDetail), "uniform_words=%u block_kb=%u", words,
            (kResidentVertexBytes + kResidentIndexBytes) / 1024u);
        log("gxm.resident", residentDetail);
    }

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

    // compile_shaders.txt (development): every variant the engine's states can ask for, into
    // the shader cache; tools/vita/console.py shaders fetches them for src/render/gxm/shaders.
    // Any other state compiles its own at first use, or draws with hp2_f.
    SceIoStat request{};
    if (sceIoGetstat("ux0:data/nfshp2/compile_shaders.txt", &request) >= 0) {
        unsigned made = 0;
        for (std::uint32_t bits = 0; bits < kVariantCount; ++bits) {
            const bool untextured = (bits & kVariantUntextured) != 0;
            if ((bits & 3u) > 1 || ((bits >> 2) & 3u) > 2) continue; // TFX highlight, no such alpha test
            if (untextured && (bits & (3u | 3u << kVariantLodShift | kVariantUnitQ))) continue;
            char name[24];
            std::snprintf(name, sizeof(name), "hp2_fs%03x", static_cast<unsigned>(bits));
            std::vector<std::uint8_t> program;
            if (AcquireShader(name, FragmentVariantSource(bits).c_str(), true, program, log)) ++made;
        }
        std::snprintf(detail, sizeof(detail), "variants=%u", made);
        log("gxm.shaders_done", detail);
    }
}

void GxmDevice::Impl::Shutdown()
{
    if (context) sceGxmFinish(context);
    if (gxmInitialized) sceGxmDisplayQueueFinish();
    if (patcher) {
        for (auto& entry : fragmentPrograms) sceGxmShaderPatcherReleaseFragmentProgram(patcher, entry.second);
        fragmentPrograms.clear();
        if (vertexProgram) sceGxmShaderPatcherReleaseVertexProgram(patcher, vertexProgram);
        if (residentProgram) sceGxmShaderPatcherReleaseVertexProgram(patcher, residentProgram);
        if (residentId) sceGxmShaderPatcherUnregisterProgram(patcher, residentId);
        if (vertexId) sceGxmShaderPatcherUnregisterProgram(patcher, vertexId);
        if (fragmentId) sceGxmShaderPatcherUnregisterProgram(patcher, fragmentId);
        for (auto& variant : variants) {
            if (variant && variant->id) sceGxmShaderPatcherUnregisterProgram(patcher, variant->id);
            variant.reset();
        }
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
    FreeGpu(residentBlock);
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

bool GxmDevice::Impl::ReduceBlend(const DrawBatch& batch, BlendState& blend, bool& constantAlpha)
{
    constantAlpha = false;
    if (batch.showcaseEnvironmentBlend) {
        blend.enabled = true;
        blend.source = blend.destination = BlendFactor::One;
        blend.operation = BlendOperation::Add;
    } else if (!ReduceGsBlend(batch.blend, blend)) {
        return false;
    }
    constantAlpha = blend.enabled && blend.factor == BlendAlphaSource::Constant &&
        (blend.source == BlendFactor::Factor || blend.source == BlendFactor::InverseFactor ||
            blend.destination == BlendFactor::Factor || blend.destination == BlendFactor::InverseFactor);
    return true;
}

// The program for one draw state (bits), compiled or read at its first draw; null: use hp2_f.
const GxmDevice::Impl::FragmentVariant* GxmDevice::Impl::Variant(std::uint32_t bits)
{
    auto& slot = variants[bits];
    if (!slot) {
        slot = std::make_unique<FragmentVariant>();
        auto& variant = *slot;
        char name[24];
        std::snprintf(name, sizeof(name), "hp2_fs%03x", static_cast<unsigned>(bits));
        const auto source = FragmentVariantSource(bits);
        const auto* gxp = AcquireShader(name, source.c_str(), true, variant.gxp, log)
            ? reinterpret_cast<const SceGxmProgram*>(variant.gxp.data()) : nullptr;
        if (!gxp || sceGxmShaderPatcherRegisterProgram(patcher, gxp, &variant.id) < 0) {
            variant.failed = true;
            variant.id = {};
        } else {
            variant.blend = sceGxmProgramFindParameterByName(gxp, "uBlend");
            variant.lod = sceGxmProgramFindParameterByName(gxp, "uLod");
        }
    }
    return slot->failed ? nullptr : slot.get();
}

// One fragment program per (program, blend state): GXM bakes blending into the program.
SceGxmFragmentProgram* GxmDevice::Impl::FragmentProgram(ProgramKind kind, const DrawBatch& batch, bool& constantAlpha,
    bool resident, const FragmentVariant* variant, std::uint32_t variantBits)
{
    BlendState blend;
    if (!ReduceBlend(batch, blend, constantAlpha)) return nullptr;
    // Linked to the vertex program whose outputs it reads: hp2_rv's resident draws get their own.
    const std::uint32_t key = (static_cast<std::uint32_t>(kind) << 16) | (resident ? 1u << 17 : 0u) |
        (variant ? (variantBits << 19) | (1u << 18) : 0u) |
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
    if (sceGxmShaderPatcherCreateFragmentProgram(patcher, kind == kFogProgram ? fogId : variant ? variant->id : fragmentId,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, blend.enabled ? &info : nullptr,
            reinterpret_cast<const SceGxmProgram*>(resident ? residentGxp.data() : vertexGxp.data()), &program) < 0)
        throw std::runtime_error("sceGxmShaderPatcherCreateFragmentProgram failed");
    fragmentPrograms.emplace(key, program);
    return program;
}

// The builder filled in the strips already resident in this generation; upload the others
// (the RSX's PrepareResidents). New strips go to memory no strip uses yet, which the frames
// still on the GPU do not read; only a reset rewrites strips they may draw, after waiting for it.
void GxmDevice::Impl::PrepareResidents()
{
    std::uint64_t vertices = 0, indices = 0; // an upper bound: a strip drawn twice is counted twice
    for (std::size_t index = 0; index < builder.PartCount(); ++index) {
        const auto& part = builder.Part(index);
        for (const auto missing : part.missing) {
            const auto& strip = *part.residents[missing].strip;
            vertices += strip.positions.size();
            indices += strip.nativeTriangleOrder.size();
        }
    }
    if (!indices) return;
    constexpr unsigned vertexCapacity = kResidentVertexBytes / kResidentStride, indexCapacity = kResidentIndexBytes / 4u;
    bool reset = false;
    if (residentVertices + vertices > vertexCapacity || residentIndices + indices > indexCapacity) {
        sceGxmFinish(context);
        ++residentGeneration; // the strips the builder found resident are not any more
        residentVertices = residentIndices = 0;
        ++residentResets;
        reset = true;
    }
    auto* memory = static_cast<std::uint8_t*>(residentBlock.base);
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
            const auto& position = strip.positions[index];
            const auto packed = strip.colors[index];
            const float vertex[11] = {position[0], position[1], position[2], normals ? strip.normals[index][0] : 0.0f,
                normals ? strip.normals[index][1] : 0.0f, normals ? strip.normals[index][2] : 0.0f,
                strip.textureCoordinates[index][0], strip.textureCoordinates[index][1],
                static_cast<float>(packed & 31u) / 16.0f, static_cast<float>((packed >> 5) & 31u) / 16.0f,
                static_cast<float>((packed >> 10) & 31u) / 16.0f};
            std::memcpy(out, vertex, sizeof(vertex));
            out += 11;
        }
        for (std::uint32_t k = 0; k < count; ++k) stagedIndices[k] = residentVertices + local[k];
        std::memcpy(memory + residentVertices * kResidentStride, stagedVertices.data(), unique * kResidentStride);
        std::memcpy(memory + kResidentVertexBytes + residentIndices * 4u, stagedIndices.data(), count * 4u);
        residency.revision = r.revision;
        residency.generation = residentGeneration;
        residency.indexOffset = kResidentVertexBytes + residentIndices * 4u;
        residency.indexCount = count;
        r.indexOffset = residency.indexOffset;
        r.indexCount = count;
        residentVertices += unique;
        residentIndices += count;
        ++residentUploadsThisPeriod;
    };
    for (std::size_t index = 0; index < builder.PartCount(); ++index) {
        auto& part = builder.Part(index);
        if (reset)
            for (auto& r : part.residents) prepare(r);
        else
            for (const auto missing : part.missing) prepare(part.residents[missing]);
    }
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
    std::vector<std::pair<std::uint64_t, TextureKey>> order;
    for (const auto& entry : textures)
        if (entry.second.bytes && entry.second.usedFrame <= completedFrame) order.emplace_back(entry.second.usedFrame, entry.first);
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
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
    const auto uploadStart = std::chrono::steady_clock::now();
    const bool reupload = entry.bytes != 0;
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
    const auto decoded = std::chrono::steady_clock::now();
    decodeTimeMs += std::chrono::duration<double, std::milli>(decoded - uploadStart).count();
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
    const double uploadMilliseconds =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - uploadStart).count();
    uploadTimeMs += uploadMilliseconds;
    if (!plain && ((uploadMilliseconds >= 1.0 && slowUploadsLogged < 20) || (reupload && reuploadsLogged < 40))) {
        ++(reupload ? reuploadsLogged : slowUploadsLogged);
        char detail[300];
        std::snprintf(detail, sizeof(detail), "pixels=%p palette=%p hash=%016llx texture=%p reupload=%d frame=%llu psm=%u size=%ux%u levels=%u plain=%d bytes=%zu palette=%zu ms=%.2f",
            static_cast<const void*>(texture.pixels.Data()), static_cast<const void*>(texture.palette.Data()),
            static_cast<unsigned long long>(Fnv1a64(texture.palette.Data() ? texture.palette.Data() : texture.pixels.Data(),
                texture.palette.Data() ? texture.palette.size : 0,
                Fnv1a64(texture.pixels.Data(), texture.pixels.size, 1469598103934665603ull))),
            static_cast<const void*>(&texture), reupload ? 1 : 0, static_cast<unsigned long long>(frameNumber), psm, width, height, levels,
            plain ? 1 : 0, texture.pixels.size, texture.palette.size, uploadMilliseconds);
        log("gxm.slow_upload", detail);
    }
    return true;
}

SceGxmTexture* GxmDevice::Impl::ResolveTexture(const TextureInfo& texture)
{
    const auto* descriptor = texture.descriptor;
    if (!descriptor || !descriptor->authoredRecord || descriptor->authoredRecordSize < 164 || !texture.pixels.Data())
        return nullptr;
    ++resolveCallsThisPeriod;
    // Same rule as the Vulkan cache: an unchanged descriptor and storage published
    // read-only by its pack is trusted; anything else (movies, CLUT animation,
    // reloaded packs) is compared by content.
    const auto* pixels = texture.pixels.Data();
    const auto* palette = texture.palette.Data();
    const bool immutable = !texture.pixels.borrowed && texture.pixels.owner && texture.pixels.owner->PublishedReadOnly() &&
        (!palette || (!texture.palette.borrowed && texture.palette.owner && texture.palette.owner->PublishedReadOnly()));
    const TextureKey key{&texture, immutable ? pixels : nullptr, immutable ? palette : nullptr};
    auto& entry = textures[key];
    entry.usedFrame = frameNumber;
    if (entry.bytes && entry.validatedFrame == frameNumber) return &entry.gxm;
    const bool sameShape = entry.bytes && std::memcmp(entry.descriptor.data(), descriptor->authoredRecord, 164) == 0 &&
        entry.pixels == pixels && entry.palette == palette && entry.pixelBytes == texture.pixels.size &&
        entry.paletteBytes == texture.palette.size;
    std::uint64_t hash = 0;
    bool valid = sameShape && immutable && entry.immutable;
    if (!valid) {
        ++hashedThisPeriod;
        hashedBytesThisPeriod += texture.pixels.size + (palette ? texture.palette.size : 0);
        hash = Fnv1a64(pixels, texture.pixels.size, 1469598103934665603ull);
        if (palette) hash = Fnv1a64(palette, texture.palette.size, hash);
        valid = sameShape && hash == entry.contentHash;
    }
    if (!valid) {
        if (!Upload(texture, entry)) {
            if (entry.bytes) ReleaseLater(entry.offset, entry.bytes);
            textures.erase(key);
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
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const auto start = Clock::now();
    ++frameNumber;
    const unsigned slot = static_cast<unsigned>(frameNumber % kFramesInFlight);
    HP2_RENDER_DETAIL(1200); // waiting for the slot's previous frame, retiring its releases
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
    options.residentSolidStrips = residentStrips && residentProgram;
    options.residentGeneration = residentGeneration;
    // The offscreen targets this frame draws into or samples.
    for (const auto& draw : frame.Commands())
        for (const auto* target : {draw.target, draw.sampledTarget})
            if (target && target->id >= 7 && target->id <= 14 && !options.targetSize[target->id][0] &&
                EnsureOffscreen(target->id, target->width, target->height))
                options.targetSize[target->id] = {offscreen[target->id].width, offscreen[target->id].height};
    builder.BuildInChunks(threaded ? 6 : 1);
    HP2_RENDER_DETAIL(1201); // the draw list (its own marks 11xx)
    builder.Build(frame, options);
    const auto built = Clock::now();
    HP2_RENDER_DETAIL(1202); // resident strips prepared
    if (options.residentSolidStrips) PrepareResidents();
    const auto prepared = Clock::now();

    HP2_RENDER_DETAIL(1203); // geometry copied
    const std::size_t partCount = builder.PartCount();
    std::size_t vertexCount = 0, indexCount = 0;
    for (std::size_t p = 0; p < partCount; ++p) {
        vertexCount += builder.Part(p).vertices.size();
        indexCount += builder.Part(p).indices.size();
    }
    const auto& palettes = builder.DepthPalettes();

    // Slot layout: vertices, indices, then the fog palettes (256 RGBA texels each).
    auto* slotBase = static_cast<std::uint8_t*>(geometry[slot].base);
    const unsigned vertexBytes = static_cast<unsigned>(vertexCount * sizeof(DrawVertex));
    const unsigned indexStart = AlignUp(vertexBytes, 16);
    const unsigned indexBytes = static_cast<unsigned>(indexCount * sizeof(std::uint32_t));
    const unsigned paletteStart = AlignUp(indexStart + indexBytes, 256);
    const unsigned paletteCount = static_cast<unsigned>(std::min<std::size_t>(palettes.size(), kMaxPalettes));
    const bool fits = paletteStart + paletteCount * 1024u <= geometry[slot].size;
    std::array<SceGxmTexture, kMaxPalettes> paletteTextures{};
    if (fits) {
        auto* vertexOut = slotBase;
        auto* indexOut = reinterpret_cast<std::uint32_t*>(slotBase + indexStart);
        std::uint32_t vertexBase = 0;
        for (std::size_t p = 0; p < partCount; ++p) {
            const auto& part = builder.Part(p);
            const auto bytes = part.vertices.size() * sizeof(DrawVertex);
            std::memcpy(vertexOut, part.vertices.data(), bytes);
            vertexOut += bytes;
            for (const auto index : part.indices) *indexOut++ = index + vertexBase;
            vertexBase += static_cast<std::uint32_t>(part.vertices.size());
        }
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
    const auto copied = Clock::now();

    HP2_RENDER_DETAIL(1204); // textures resolved (decode and upload included)
    // Resolve every texture while the frame still lends its bytes, and note the passes used.
    // The batches of each pass, in order: scanning all of them for every offscreen pass read a
    // few thousand batches from memory seven times a frame.
    for (auto& list : passBatches) list.clear();
    // Batches are 112 bytes and the list does not fit the L2 beside the engine's data, so each
    // loop over them asks for the lines of one a few places ahead (a miss costs 0.14 us).
    const auto prefetchBatch = [](const DrawBatch* batch) {
        const auto* bytes = reinterpret_cast<const char*>(batch);
        for (unsigned line = 0; line < sizeof(DrawBatch); line += 32) __builtin_prefetch(bytes + line);
    };
    if (fits) {
        // Neighbouring batches mostly share their texture: each is resolved once in a row.
        std::array<std::pair<const TextureInfo*, SceGxmTexture*>, 256> resolvedThisFrame{};
        const TextureInfo* lastTexture = nullptr;
        SceGxmTexture* lastResolved = nullptr;
        std::uint32_t partIndices = 0; // where this part's indices start
        for (std::size_t p = 0; p < partCount; partIndices += static_cast<std::uint32_t>(builder.Part(p).indices.size()), ++p)
        for (const auto& batch : builder.Part(p).batches) {
            __builtin_prefetch(&batch + 6);
            __builtin_prefetch(reinterpret_cast<const char*>(&batch + 7) - 1); // resident, firstIndex
            if (batch.target < 0 || batch.target > 14) continue;
            SceGxmTexture* texture = nullptr;
            if (batch.sampledTarget < 0 && batch.texture && !batch.untextured) {
                if (batch.texture != lastTexture) {
                    lastTexture = batch.texture;
                    auto& known = resolvedThisFrame[(reinterpret_cast<std::uintptr_t>(lastTexture) >> 4) % resolvedThisFrame.size()];
                    if (known.first != lastTexture) known = {lastTexture, ResolveTexture(*lastTexture)};
                    lastResolved = known.second;
                }
                texture = lastResolved;
            }
            passBatches[static_cast<std::size_t>(batch.target)].push_back({&batch,
                batch.resident >= 0 ? &builder.Part(p).residents[static_cast<std::size_t>(batch.resident)] : nullptr, texture,
                batch.firstIndex + partIndices, static_cast<std::uint32_t>(p)});
        }
    }
    const auto resolved = Clock::now();
    HP2_RENDER_DETAIL(1205); // retirement
    if (overlapCheck && threaded) {
        const auto now = DigestBorrowed(frame, retiredTextures);
        for (unsigned kind = 0; kind < kBorrowKinds; ++kind)
            if (now[kind] != handoffDigest[kind]) ++overlapChanges[kind];
        for (const auto& [texture, digest] : retiredTextures) {
            const auto before = handoffTextures.find(texture);
            if (before == handoffTextures.end() || before->second == digest || changedTexturesLogged >= 40) continue;
            ++changedTexturesLogged;
            char detail[160];
            std::snprintf(detail, sizeof(detail), "key=%08x pixel_bytes=%d animated_view=%d",
                texture->descriptor ? static_cast<unsigned>(texture->descriptor->key) : 0u, texture->pixelBytes,
                texture->pixels.borrowed != nullptr);
            log("gxm.overlap_texture", detail);
        }
        ++overlapChecks;
    }
    frame.MarkSubmitted();
    frame.Complete(&retiredFrame);
    SignalRetired(); // the game thread goes on with the next frame
    const auto uploaded = Clock::now();
    double endSceneMs = 0.0;
    const auto endScene = [&](const SceGxmNotification* notification) {
        const auto before = Clock::now();
        sceGxmEndScene(context, nullptr, notification);
        endSceneMs += std::chrono::duration<double, std::milli>(Clock::now() - before).count();
    };
    HP2_RENDER_DETAIL(1206); // draws submitted

    // State already set in the current scene: each piece is set only when it changes.
    // Per-draw state is compared through the raw bits of its inputs, which sit in memory: on
    // the Cortex-A9 a float compare moves its flags from the FPU to the core and waits for the
    // FPU pipeline, about 35 of them a draw. The same inputs give the same state, and a
    // different bit pattern only sets an equal value again (+0 and -0), so nothing drawn changes.
    // Inputs of the viewport: batch.viewport and batch.depthRange.
    struct ViewportKey {
        std::uint32_t bits[6];
        bool operator==(const ViewportKey& o) const noexcept
        {
            std::uint32_t different = 0;
            for (int k = 0; k < 6; ++k) different |= bits[k] ^ o.bits[k];
            return different == 0;
        }
    };
    // Inputs of the fragment uniforms (the program's constant-alpha choice included).
    struct FragmentKey {
        std::int32_t textureFunction, alphaTest;
        std::uint32_t flags; // untextured, showcase blend, constant alpha
        std::uint32_t blendConstant, lodScale, lodK, textureQScale;
        bool operator==(const FragmentKey& o) const noexcept
        {
            return ((textureFunction ^ o.textureFunction) | (alphaTest ^ o.alphaTest) | static_cast<std::int32_t>((flags ^ o.flags) |
                (blendConstant ^ o.blendConstant) | (lodScale ^ o.lodScale) | (lodK ^ o.lodK) | (textureQScale ^ o.textureQScale))) == 0;
        }
    };
    // Inputs of the resident strip flags.
    struct ResidentKey {
        std::uint32_t alphaScale, scroll0, scroll1, reflectionAlphaScale, flags;
        bool operator==(const ResidentKey& o) const noexcept
        {
            return ((alphaScale ^ o.alphaScale) | (scroll0 ^ o.scroll0) | (scroll1 ^ o.scroll1) |
                (reflectionAlphaScale ^ o.reflectionAlphaScale) | (flags ^ o.flags)) == 0;
        }
    };
    const auto bitsOf = [](const float& v) {
        std::uint32_t b;
        std::memcpy(&b, &v, sizeof(b));
        return b;
    };
    struct Bound {
        SceGxmFragmentProgram* program{};
        const SceGxmTexture* texture{};
        ViewportKey viewport{};
        bool viewportValid{};
        std::array<unsigned, 4> region{};
        int depthFunc{-1}, depthWrite{-1};
        const void* stream{};
        bool resident{};
        const ResidentTransform* transform{};
        const EcstasyGpuLighting* lighting{};
        // The default uniform buffers last reserved: a reservation serves the draws after it
        // until the next one, so an unchanged block is not reserved again.
        bool fragmentUniformsValid{}, vertexUniformsValid{};
        FragmentKey fragmentUniforms{};
        ResidentKey residentFlags{};
        // FragmentProgram's last answer (the GS blend reduction and the program cache lookup).
        std::uint32_t programBlend{}, programVariant{};
        const FragmentVariant* variant{};
        bool programShowcase{}, programResident{}, programAlpha{};
        const SceGxmTexture* mipTexture{}; // the texture `mipped` was read from
        bool mipped{};
        SceGxmFragmentProgram* programFound{};
        bool programKnown{};
    } bound;
    // Resident draws of one state whose indices lie one after another in the resident block are
    // one draw: the range grows until something is set or another draw comes (flushDraw).
    unsigned pendingOffset = 0, pendingCount = 0;
    const auto flushDraw = [&] {
        if (!pendingCount) return;
        sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32,
            static_cast<const std::uint8_t*>(residentBlock.base) + pendingOffset, pendingCount);
        ++drawCallsThisPeriod;
        pendingCount = 0;
    };
    // The stream of the draw-list vertices in use (the slot's, or the clear quad's): resident
    // draws switch to the resident block, and the next plain draw switches back.
    const void* plainStream = nullptr;
    const bool uberShader = hp2::TestActive(hp2::kTestUberShader); // test.txt uber_shader: hp2_f for every draw, as before 17 Dec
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
        plainStream = stream;
        if (bound.resident) return; // set by the next plain draw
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
        ViewportKey key;
        std::memcpy(key.bits, batch.viewport, 4 * sizeof(float));
        std::memcpy(key.bits + 4, batch.depthRange, 2 * sizeof(float));
        if (!bound.viewportValid || !(key == bound.viewport)) {
            flushDraw();
            const float vw = batch.viewport[2] * 0.5f, vh = batch.viewport[3] * 0.5f;
            sceGxmSetViewport(context, batch.viewport[0] + vw, vw, batch.viewport[1] + vh, vh, batch.depthRange[0],
                batch.depthRange[1] - batch.depthRange[0]);
            bound.viewport = key;
            bound.viewportValid = true;
        }
        const std::array<unsigned, 4> region{{static_cast<unsigned>(x0), static_cast<unsigned>(y0),
            static_cast<unsigned>(x1 - 1), static_cast<unsigned>(y1 - 1)}};
        if (region != bound.region) {
            flushDraw();
            sceGxmSetRegionClip(context, SCE_GXM_REGION_CLIP_OUTSIDE, region[0], region[1], region[2], region[3]);
            bound.region = region;
        }
        const int depthFunc = batch.depthTest ? 1 : 0, depthWrite = batch.depthWrite ? 1 : 0;
        if (depthFunc != bound.depthFunc) {
            flushDraw();
            sceGxmSetFrontDepthFunc(context, batch.depthTest ? SCE_GXM_DEPTH_FUNC_LESS_EQUAL : SCE_GXM_DEPTH_FUNC_ALWAYS);
            bound.depthFunc = depthFunc;
        }
        if (depthWrite != bound.depthWrite) {
            flushDraw();
            sceGxmSetFrontDepthWriteEnable(context, batch.depthWrite ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
            bound.depthWrite = depthWrite;
        }
        return true;
    };
    const auto setProgram = [&](SceGxmFragmentProgram* program) {
        if (program != bound.program) {
            flushDraw();
            sceGxmSetFragmentProgram(context, program);
            bound.program = program;
            bound.fragmentUniformsValid = false;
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
    const auto setUniform = [&](int constant, const float* values) {
        std::memcpy(residentUniforms.data() + residentWords[static_cast<std::size_t>(constant)], values, 4 * sizeof(float));
    };
    // A resident strip's transform and lighting into the staging uniforms (the strips of one
    // model share theirs), then the whole block into the buffer this draw reserves.
    const auto setResident = [&](const ResidentStrip& strip, std::uint32_t partIndex) {
        const auto& part = builder.Part(partIndex);
        const ResidentKey key{bitsOf(strip.alphaScale), bitsOf(strip.scroll[0]), bitsOf(strip.scroll[1]),
            bitsOf(strip.reflectionAlphaScale),
            static_cast<std::uint32_t>(strip.reflection) | static_cast<std::uint32_t>(strip.reflectionColour) << 1};
        bool changed = !bound.vertexUniformsValid || !(key == bound.residentFlags);
        if (changed) {
            const std::array<float, 8> flags{{1.0f, strip.alphaScale, strip.scroll[0], strip.scroll[1],
                strip.reflection ? 1.0f : 0.0f, strip.reflectionColour ? 1.0f : 0.0f, strip.reflectionAlphaScale, 0.0f}};
            setUniform(kResident, flags.data());
            setUniform(kReflect, flags.data() + 4);
            bound.residentFlags = key;
        }
        if (const auto* at = &part.transforms[strip.transform]; at != bound.transform) {
            changed = true;
            const auto& transform = *at;
            for (int c = 0; c < 4; ++c) setUniform(kColumn0 + c, transform.modelToClip.data() + c * 4);
            setUniform(kUnit, transform.unit.data());
            bound.transform = at;
        }
        if (const auto* at = &part.lightings[strip.lighting]; at != bound.lighting) {
            changed = true;
            const auto& l = *at;
            const float light[4] = {l.lit ? 1.0f : 0.0f, l.alphaLit ? 1.0f : 0.0f, l.colourScale, l.alphaSpecularScale};
            setUniform(kLight, light);
            setUniform(kAmbient, l.ambient.data());
            for (int k = 0; k < 3; ++k) {
                setUniform(kDiffuse0 + k, l.diffuse[k].data());
                setUniform(kDirection0 + k, l.direction[k].data());
                setUniform(kSpecular0 + k, l.specular[k].data());
            }
            setUniform(kEye, l.eye.data());
            const float shine[4] = {l.exponent, l.amplitude, l.alphaExponent, l.alphaAmplitude};
            setUniform(kShine, shine);
            const float shine2[4] = {l.minimumBase, l.litSpecular ? 1.0f : 0.0f, l.alphaSpecular ? 1.0f : 0.0f, l.alphaBase};
            setUniform(kShine2, shine2);
            for (int k = 0; k < 3; ++k) setUniform(kEnvironment0 + k, l.environment[k].data());
            const float environmentAlpha[4] = {l.environmentAlphaBase, l.environmentAlphaScale, 0.0f, 0.0f};
            setUniform(kEnvironmentAlpha, environmentAlpha);
            bound.lighting = at;
        }
        if (!changed) return;
        flushDraw();
        void* uniforms{};
        sceGxmReserveVertexDefaultUniformBuffer(context, &uniforms);
        std::memcpy(uniforms, residentUniforms.data(), residentUniforms.size() * sizeof(float));
        bound.vertexUniformsValid = true;
    };
    const auto useResident = [&](bool resident) {
        if (resident == bound.resident) return;
        flushDraw();
        bound.resident = resident;
        sceGxmSetVertexProgram(context, resident ? residentProgram : vertexProgram);
        bound.vertexUniformsValid = false;
        const void* stream = resident ? residentBlock.base : plainStream;
        if (stream && stream != bound.stream) {
            sceGxmSetVertexStream(context, 0, stream);
            bound.stream = stream;
        }
    };
    const auto drawBatch = [&](const DrawBatch& batch, const SceGxmTexture* texture, const std::uint32_t* indexAt,
                               unsigned count, const ResidentStrip* resident = nullptr, std::uint32_t part = 0) {
        if (resident && !resident->indexCount) return; // not uploaded (the block is full)
        const SceGxmTexture* bind = texture ? texture : &whiteTexture;
        const bool untextured = batch.untextured || !texture;
        // The draw's state as a program variant (kVariantConstantAlpha is added below).
        std::uint32_t state = (batch.alphaTest & 3u) << 2;
        if (batch.showcaseEnvironmentBlend) state |= kVariantPremultiply;
        if (untextured) {
            state |= kVariantUntextured;
        } else {
            if (bind != bound.mipTexture) {
                bound.mipTexture = bind;
                bound.mipped = sceGxmTextureGetMipmapCount(bind) > 1;
            }
            state |= batch.textureFunction & 3u;
            if (resident || batch.particle) state |= kVariantUnitQ;
            if (bound.mipped)
                state |= (!(batch.lodScale > 0.0f) ? 3u : batch.textureQScale != 0.0f ? 1u : 2u) << kVariantLodShift;
        }
        bool constantAlpha = false;
        SceGxmFragmentProgram* program;
        if (bound.programKnown && batch.blend == bound.programBlend && batch.showcaseEnvironmentBlend == bound.programShowcase &&
            (resident != nullptr) == bound.programResident && state == bound.programVariant) {
            program = bound.programFound;
            constantAlpha = bound.programAlpha;
        } else {
            BlendState blend;
            const FragmentVariant* variant = nullptr;
            const std::uint32_t bits = ReduceBlend(batch, blend, constantAlpha) && constantAlpha ? state | kVariantConstantAlpha : state;
            if (!uberShader) variant = Variant(bits);
            program = FragmentProgram(kMainProgram, batch, constantAlpha, resident != nullptr, variant, bits);
            bound.programKnown = true;
            bound.programBlend = batch.blend;
            bound.programShowcase = batch.showcaseEnvironmentBlend;
            bound.programResident = resident != nullptr;
            bound.programVariant = state;
            bound.variant = variant;
            bound.programFound = program;
            bound.programAlpha = constantAlpha;
        }
        if (!program) {
            ++skippedBlends;
            return;
        }
        if (!setRaster(batch)) return;
        useResident(resident != nullptr);
        setProgram(program);
        if (bind != bound.texture) {
            flushDraw();
            sceGxmSetFragmentTexture(context, 0, bind);
            bound.texture = bind;
        }
        // An untextured draw's LOD inputs are unused (zero LOD): left out of its key.
        const FragmentKey key{static_cast<std::int32_t>(batch.textureFunction), static_cast<std::int32_t>(batch.alphaTest),
            static_cast<std::uint32_t>(untextured) | static_cast<std::uint32_t>(batch.showcaseEnvironmentBlend) << 1 |
                static_cast<std::uint32_t>(constantAlpha) << 2,
            bitsOf(batch.blendConstant), untextured ? 0u : bitsOf(batch.lodScale), untextured ? 0u : bitsOf(batch.lodK),
            untextured ? 0u : bitsOf(batch.textureQScale)};
        if (bound.variant) {
            const auto& variant = *bound.variant;
            if ((variant.lod || variant.blend) && (!bound.fragmentUniformsValid || !(key == bound.fragmentUniforms))) {
                flushDraw();
                void* uniforms{};
                sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
                if (variant.lod) {
                    const auto lod = lodOf(batch);
                    sceGxmSetUniformDataF(uniforms, variant.lod, 0, 4, lod.data());
                }
                if (variant.blend) {
                    const float blend[4] = {1.0f, std::min(batch.blendConstant, 1.0f), 0.0f, 0.0f};
                    sceGxmSetUniformDataF(uniforms, variant.blend, 0, 4, blend);
                }
                bound.fragmentUniforms = key;
                bound.fragmentUniformsValid = true;
            }
        } else if (!bound.fragmentUniformsValid || !(key == bound.fragmentUniforms)) {
            const auto lod = untextured ? std::array<float, 4>{} : lodOf(batch);
            const std::array<float, 12> fragment{{static_cast<float>(batch.textureFunction), static_cast<float>(batch.alphaTest),
                untextured ? 1.0f : 0.0f, batch.showcaseEnvironmentBlend ? 1.0f : 0.0f, constantAlpha ? 1.0f : 0.0f,
                std::min(batch.blendConstant, 1.0f), 0.0f, 0.0f, lod[0], lod[1], lod[2], lod[3]}};
            flushDraw();
            void* uniforms{};
            sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
            sceGxmSetUniformDataF(uniforms, modeParameter, 0, 4, fragment.data());
            sceGxmSetUniformDataF(uniforms, blendParameter, 0, 4, fragment.data() + 4);
            sceGxmSetUniformDataF(uniforms, lodParameter, 0, 4, fragment.data() + 8);
            bound.fragmentUniforms = key;
            bound.fragmentUniformsValid = true;
        }
        if (resident) {
            setResident(*resident, part);
            ++residentDrawsThisPeriod;
            if (pendingCount && resident->indexOffset == pendingOffset + pendingCount * 4u) {
                pendingCount += resident->indexCount;
                return;
            }
            if (pendingCount) ++sameStateDrawsThisPeriod; // one state, but the indices lie apart
            flushDraw();
            pendingOffset = resident->indexOffset;
            pendingCount = resident->indexCount;
            return;
        }
        flushDraw();
        ++drawCallsThisPeriod;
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

    const auto prefetchAhead = [&](const std::vector<PassBatch>& list, std::size_t i) {
        if (i + 6 >= list.size()) return;
        prefetchBatch(list[i + 6].batch);
        if (const auto* bytes = reinterpret_cast<const char*>(list[i + 6].resident)) {
            __builtin_prefetch(bytes);
            __builtin_prefetch(bytes + 32);
        }
    };
    // Offscreen passes first, in the PS3's order, then the screen.
    if (fits)
        for (const int pass : {8, 9, 10, 11, 12, 13, 14, 7}) {
            auto& target = offscreen[static_cast<std::size_t>(pass)];
            if (passBatches[static_cast<std::size_t>(pass)].empty() || !target.renderTarget) continue;
            beginScene(target.renderTarget, nullptr, &target.surface, &target.depthSurface, target.width, target.height);
            // The environment image keeps blending face patches into its previous content.
            if (!(pass == 14 && target.initialized)) drawClear();
            target.initialized = true;
            setStream(slotBase);
            const auto& list = passBatches[static_cast<std::size_t>(pass)];
            for (std::size_t i = 0; i < list.size(); ++i) {
                prefetchAhead(list, i);
                const auto& batch = *list[i].batch;
                const SceGxmTexture* texture = list[i].texture;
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
                drawBatch(batch, texture, indexBase + list[i].firstIndex, batch.indexCount, list[i].resident, list[i].part);
            }
            flushDraw();
            endScene(nullptr);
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
        for (std::size_t i = 0; i < passBatches[0].size(); ++i) {
            prefetchAhead(passBatches[0], i);
            const auto& item = passBatches[0][i];
            const auto& batch = *item.batch;
            if (batch.depthPalette) {
                const auto at = std::find(palettes.begin(), palettes.begin() + paletteCount, batch.depthPalette);
                if (at == palettes.begin() + paletteCount) continue;
                bool constantAlpha = false;
                SceGxmFragmentProgram* program = FragmentProgram(kFogProgram, batch, constantAlpha);
                if (!program) {
                    ++skippedBlends;
                    continue;
                }
                flushDraw();
                endScene(nullptr);
                beginScene(renderTarget, displaySync[backBuffer], &colorSurface[backBuffer], &depthLoad, kWidth, kHeight);
                setStream(slotBase);
                ++fogSplitsThisPeriod;
                if (!setRaster(batch)) continue;
                useResident(false);
                setProgram(program);
                sceGxmSetFragmentTexture(context, 0, &depthTexture);
                sceGxmSetFragmentTexture(context, 1, &paletteTextures[static_cast<std::size_t>(at - palettes.begin())]);
                bound.texture = nullptr;
                void* uniforms{};
                sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms);
                const float values[4] = {batch.depthScale, constantAlpha ? 1.0f : 0.0f, std::min(batch.blendConstant, 1.0f), 0.0f};
                sceGxmSetUniformDataF(uniforms, fogParameter, 0, 4, values);
                sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U32, indexBase + item.firstIndex,
                    batch.indexCount);
                continue;
            }
            const SceGxmTexture* texture = passBatches[0][i].texture;
            if (batch.sampledTarget >= 0) {
                const auto source = static_cast<std::size_t>(batch.sampledTarget);
                if (batch.sampledTarget < 7 || batch.sampledTarget > 14 || !offscreen[source].initialized) {
                    ++skippedSamples;
                    continue;
                }
                texture = &offscreen[source].texture;
            }
            if (batch.texture && !batch.untextured && !texture) continue;
            drawBatch(batch, texture, indexBase + item.firstIndex, batch.indexCount, item.resident, item.part);
        }
    SceGxmNotification done{&notifications[slot], static_cast<unsigned int>(frameNumber)};
    flushDraw();
    endScene(&done);
    const auto scenesDone = Clock::now();
    slotFrame[slot] = frameNumber;
    sceGxmPadHeartbeat(&colorSurface[backBuffer], displaySync[backBuffer]);
    DisplayData data{display[backBuffer].base};
    sceGxmDisplayQueueAddEntry(displaySync[frontBuffer], displaySync[backBuffer], &data);
    frontBuffer = backBuffer;
    backBuffer = (backBuffer + 1) % kBufferCount;
    const auto flipped = Clock::now();
    HP2_RENDER_DETAIL(1207); // the frame's storage released
    retiredFrame.Release();
    const auto end = Clock::now();
    releaseMs += ms(end - flipped);
    queueMs += ms(flipped - scenesDone);
    endMs += endSceneMs;

    waitMs += ms(waited - start);
    buildMs += ms(built - waited);
    uploadMs += ms(uploaded - built);
    prepareMs += ms(prepared - built);
    copyMs += ms(copied - prepared);
    resolveMs += ms(resolved - copied);
    retireMs += ms(uploaded - resolved);
    drawMs += ms(end - uploaded);
    if (lastFrame.time_since_epoch().count()) frameMs += ms(start - lastFrame);
    lastFrame = start;
    // Every 300 frames or 10 s, whichever comes first (a slow race takes minutes for 300);
    // times and per-frame counts are averaged over the period's frames.
    ++periodFrames;
    if (periodStart.time_since_epoch().count() == 0) periodStart = start;
    if (periodFrames >= 300 || end - periodStart >= std::chrono::seconds(10)) {
        const double n = static_cast<double>(periodFrames);
        const auto& s = builder.Statistics();
        char detail[1024];
        std::snprintf(detail, sizeof(detail),
            "frames=%llu period=%u avg_frame_ms=%.2f wait_ms=%.2f build_ms=%.2f upload_ms=%.2f submit_ms=%.2f commands=%u batches=%u "
            "triangles=%u scenes=%u fog_splits=%u offscreen=%u gpu_waits=%u skipped_passes=%u skipped_targets=%u "
            "skipped_samples=%u skipped_blends=%u overflow=%u textures=%u pool_used_kb=%u uploads=%u evictions=%u "
            "geometry_kb=%u resident_draws=%u resident_uploads=%u resident_resets=%u resident_kb=%u hashed=%u hashed_kb=%u prepare_ms=%.2f copy_ms=%.2f resolve_ms=%.2f retire_ms=%.2f resolves=%.0f texture_upload_ms=%.2f texture_decode_ms=%.2f release_ms=%.2f bounds_checks=%u bounds_mismatches=%u draw_calls=%u same_state=%u end_scene_ms=%.2f queue_ms=%.2f",
            static_cast<unsigned long long>(frameNumber), periodFrames, frameMs / n, waitMs / n, buildMs / n, uploadMs / n,
            drawMs / n, s.commands, s.batches, s.triangles, scenesThisPeriod, fogSplitsThisPeriod, offscreenThisPeriod,
            waitsThisPeriod, s.skippedPasses, s.skippedTargets, skippedSamples, skippedBlends, overflow,
            static_cast<unsigned>(textures.size()), poolUsed / 1024, uploadsThisPeriod, evictionsThisPeriod,
            (paletteStart + paletteCount * 1024u) / 1024u, residentDrawsThisPeriod, residentUploadsThisPeriod,
            residentResets, (residentVertices * kResidentStride + residentIndices * 4u) / 1024u, static_cast<unsigned>(hashedThisPeriod / n),
            static_cast<unsigned>(hashedBytesThisPeriod / n / 1024.0), prepareMs / n, copyMs / n, resolveMs / n,
            retireMs / n, resolveCallsThisPeriod / n, uploadTimeMs / n, decodeTimeMs / n, releaseMs / n,
            static_cast<unsigned>(hp2::ecstasyBoundsChecks.exchange(0, std::memory_order_relaxed)),
            static_cast<unsigned>(hp2::ecstasyBoundsMismatches.exchange(0, std::memory_order_relaxed)),
            drawCallsThisPeriod / periodFrames, sameStateDrawsThisPeriod / periodFrames,
            endMs / n, queueMs / n);
        endMs = queueMs = 0.0;
        drawCallsThisPeriod = sameStateDrawsThisPeriod = 0;
        if (overlapCheck) {
            char changes[400];
            int used = std::snprintf(changes, sizeof(changes), "checks=%u", overlapChecks);
            for (unsigned kind = 0; kind < kBorrowKinds && used > 0 && used < static_cast<int>(sizeof(changes)); ++kind)
                used += std::snprintf(changes + used, sizeof(changes) - used, " %s=%u", kBorrowNames[kind], overlapChanges[kind]);
            log("gxm.overlap", changes);
            overlapChanges = {};
            overlapChecks = 0;
            changedTexturesLogged = 0;
        }
        decodeTimeMs = 0;
        resolveCallsThisPeriod = 0;
        uploadTimeMs = 0;
        prepareMs = copyMs = resolveMs = retireMs = releaseMs = 0;
        periodFrames = 0;
        periodStart = end;
        hashedThisPeriod = 0;
        hashedBytesThisPeriod = 0;
        log("gxm.stats", detail);
        residentDrawsThisPeriod = residentUploadsThisPeriod = 0;
        buildMs = uploadMs = drawMs = frameMs = waitMs = 0;
        uploadsThisPeriod = evictionsThisPeriod = skippedSamples = skippedBlends = overflow = 0;
        scenesThisPeriod = fogSplitsThisPeriod = offscreenThisPeriod = waitsThisPeriod = 0;
    }
}

GxmDevice::GxmDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

void GxmDevice::Impl::RenderLoop()
{
    std::unique_lock<std::mutex> lock(renderMutex);
    for (;;) {
        HP2_RENDER_DETAIL(0); // idle
        hp2::NativeSceneWait(renderWake, lock, [&] { return pendingFrame || renderStop; });
        if (!pendingFrame) return;
        auto* frame = pendingFrame;
        pendingFrame = nullptr;
        lock.unlock();
        std::exception_ptr failure;
        try {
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

void GxmDevice::Impl::SignalRetired()
{
    if (!threaded) return;
    std::lock_guard<std::mutex> lock(renderMutex);
    frameRetired = true;
    renderDone.notify_all();
}

void GxmDevice::Impl::WaitIdle()
{
    if (!threaded) return;
    std::unique_lock<std::mutex> lock(renderMutex);
    hp2::NativeSceneWait(renderDone, lock, [&] { return !renderBusy; });
    if (renderFailure) {
        auto failure = renderFailure;
        renderFailure = nullptr;
        std::rethrow_exception(failure);
    }
}

void GxmDevice::Impl::Submit(EcstasyFrame& frame)
{
    if (!threaded) {
        Render(frame);
        return;
    }
    WaitIdle(); // the builder, the geometry slots and the GXM context serve one frame at a time
    retirePending = false; // the previous frame is retired too
    if (!renderThread.joinable()) {
        try {
            renderThread = std::thread([this] { RenderLoop(); });
        } catch (const std::exception&) {
            log("gxm.render_thread", "cannot create the render thread; rendering on the game thread");
            threaded = false;
            Render(frame);
            return;
        }
        log("gxm.render_thread", "started");
    }
    if (overlapCheck && deferRetire) handoffDigest = DigestBorrowed(frame, handoffTextures);
    std::unique_lock<std::mutex> lock(renderMutex);
    pendingFrame = &frame;
    renderBusy = true;
    frameRetired = false;
    renderWake.notify_one();
    if (deferRetire) {
        retirePending = true;
        return;
    }
    hp2::NativeSceneWait(renderDone, lock, [&] { return frameRetired; });
    if (!renderBusy && renderFailure) { // failed before retiring the frame
        auto failure = renderFailure;
        renderFailure = nullptr;
        std::rethrow_exception(failure);
    }
}

void GxmDevice::Impl::WaitRetired()
{
    if (!retirePending) return;
    retirePending = false;
    std::unique_lock<std::mutex> lock(renderMutex);
    hp2::NativeSceneWait(renderDone, lock, [&] { return frameRetired; });
    if (!renderBusy && renderFailure) { // failed before retiring the frame
        auto failure = renderFailure;
        renderFailure = nullptr;
        std::rethrow_exception(failure);
    }
}

void GxmDevice::Impl::StopRenderThread() noexcept
{
    if (!renderThread.joinable()) return;
    {
        std::unique_lock<std::mutex> lock(renderMutex);
        hp2::NativeSceneWait(renderDone, lock, [&] { return !renderBusy; });
        renderStop = true;
        renderWake.notify_one();
    }
    renderThread.join();
}

GxmDevice::~GxmDevice()
{
    if (impl_) {
        impl_->StopRenderThread();
        impl_->Shutdown();
    }
}

std::unique_ptr<GxmDevice> GxmDevice::Create(LogFunction log, bool residentStrips, bool threaded)
{
    auto impl = std::make_unique<Impl>();
    impl->log = log;
    impl->residentStrips = residentStrips;
    impl->threaded = threaded;
    try {
        impl->Initialize();
    } catch (const std::exception& error) {
        log("gxm.unavailable", error.what());
        impl->Shutdown();
        return nullptr;
    }
    return std::unique_ptr<GxmDevice>(new GxmDevice(std::move(impl)));
}

void GxmDevice::Render(EcstasyFrame& frame) { impl_->Submit(frame); }

void GxmDevice::SetDeferredRetirement(bool deferred, bool check)
{
    impl_->WaitRetired();
    impl_->deferRetire = deferred && impl_->threaded;
    impl_->overlapCheck = check && impl_->deferRetire;
}

bool GxmDevice::DeferredRetirement() const noexcept { return impl_->deferRetire && impl_->threaded; }

void GxmDevice::WaitRetired() { impl_->WaitRetired(); }

} // namespace gxm
} // namespace render
} // namespace hp2
