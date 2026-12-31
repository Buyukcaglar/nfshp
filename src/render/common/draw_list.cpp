// API-neutral draw list for console renderers. See draw_list.hpp.
// The rules mirror EcstasyVulkanDevice::Storage::Gather in src/ecstasy/ecstasye.cpp;
// comments there explain the PS2 sources of each rule.
#include "src/render/common/draw_list.hpp"
#include "indep/inc/NativeAppend.hpp"

#include "indep/inc/Ecstasy.hpp"
#include "indep/inc/NativeProfile.hpp"
#include "indep/inc/FlailerChunks.hpp"
#include "indep/inc/Texture.hpp"
#include "indep/inc/eMath.hpp"
#include "bware/inc/bMath.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <type_traits>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <exception>

namespace hp2 {
namespace render {

namespace {

// Brings one command's cache lines in ahead of use.
inline void PrefetchCommand(const EcstasyDrawCommand& draw) noexcept { PrefetchLines(&draw, sizeof(draw)); }

// The strip and texture a command reads, fetched once the command's own lines are in: the
// PPU executes in order, so each miss on them stalls the thread. The fields of a strip that
// the build reads span the whole object (about 256 bytes).
inline void PrefetchReferences(const EcstasyDrawCommand& draw) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    if (draw.strip) PrefetchLines(draw.strip, sizeof(EditorMarkerSolidGeometry::Strip));
    if (draw.texture) __builtin_prefetch(draw.texture);
#else
    (void)draw;
#endif
}

std::uint16_t ReadU16(const std::uint8_t* bytes) noexcept
{
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

float ReadFloat(const std::uint8_t* bytes) noexcept
{
    std::uint32_t bits = static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
        (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::array<float, 4> EngineColor(std::uint32_t color, float alphaScale) noexcept
{
    return {static_cast<float>(color & 255u) / 128.0f, static_cast<float>((color >> 8) & 255u) / 128.0f,
        static_cast<float>((color >> 16) & 255u) / 128.0f, static_cast<float>(color >> 24) * alphaScale / 128.0f};
}

bool DrawClampsTexture(const EcstasyDrawCommand& draw) noexcept
{
    return !draw.sampledTarget && draw.kind != EcstasyDrawKind::ScreenFilterPolygon &&
        draw.kind != EcstasyDrawKind::RenderTargetStrip && draw.kind != EcstasyDrawKind::DestinationFilterPass &&
        (draw.nativeRenderEggState & EcstasyRenderEggClampTopLeft) != 0;
}

struct Raster {
    const EcstasyRenderTarget* target{};
    float viewport[4]{};
    float unclipped[4]{};
    std::int32_t scissor[4]{};
    double clipScale[2]{1.0, 1.0};
    double clipOffset[2]{};
};

Raster ResolveRaster(const EcstasyRenderTarget& target, std::int32_t destination, EcstasyUiPlacement placement,
    std::uint32_t outputWidth, std::uint32_t outputHeight, const std::array<double, 2>& translation,
    const DrawListOptions& options)
{
    Raster raster;
    raster.target = &target;
    const float width = static_cast<float>(target.width), height = static_cast<float>(target.height);
    const float sx = destination ? static_cast<float>(outputWidth) / width
                                 : static_cast<float>(options.width) / static_cast<float>(options.logicalWidth);
    const float sy = destination ? static_cast<float>(outputHeight) / height
                                 : static_cast<float>(options.height) / static_cast<float>(options.logicalHeight);
    const auto fitted = ecstasyNativeUiViewport(placement,
        {static_cast<float>(target.left), static_cast<float>(target.top), width, height});
    raster.viewport[0] = fitted[0] * sx;
    raster.viewport[1] = fitted[1] * sy;
    raster.viewport[2] = fitted[2] * sx;
    raster.viewport[3] = fitted[3] * sy;
    std::copy(raster.viewport, raster.viewport + 4, raster.unclipped);
    if (translation[0] != 0.0 || translation[1] != 0.0) {
        const double x = static_cast<double>(raster.viewport[0]) + translation[0] * outputWidth;
        const double y = static_cast<double>(raster.viewport[1]) + translation[1] * outputHeight;
        const double w = raster.viewport[2], h = raster.viewport[3];
        const double left = std::clamp(x, 0.0, static_cast<double>(outputWidth));
        const double top = std::clamp(y, 0.0, static_cast<double>(outputHeight));
        const double right = std::clamp(x + w, 0.0, static_cast<double>(outputWidth));
        const double bottom = std::clamp(y + h, 0.0, static_cast<double>(outputHeight));
        if (right <= left || bottom <= top) return raster;  // empty scissor
        const double croppedWidth = right - left, croppedHeight = bottom - top;
        raster.clipScale[0] = w / croppedWidth;
        raster.clipScale[1] = h / croppedHeight;
        raster.clipOffset[0] = (2.0 * (x - left) + w - croppedWidth) / croppedWidth;
        raster.clipOffset[1] = (2.0 * (y - top) + h - croppedHeight) / croppedHeight;
        raster.viewport[0] = static_cast<float>(left);
        raster.viewport[1] = static_cast<float>(top);
        raster.viewport[2] = static_cast<float>(croppedWidth);
        raster.viewport[3] = static_cast<float>(croppedHeight);
        const auto l = static_cast<std::int32_t>(std::floor(left));
        const auto t = static_cast<std::int32_t>(std::floor(top));
        raster.scissor[0] = l;
        raster.scissor[1] = t;
        raster.scissor[2] = static_cast<std::int32_t>(std::ceil(right)) - l;
        raster.scissor[3] = static_cast<std::int32_t>(std::ceil(bottom)) - t;
    } else {
        const auto ow = static_cast<std::int32_t>(outputWidth), oh = static_cast<std::int32_t>(outputHeight);
        const auto left = std::clamp(static_cast<std::int32_t>(raster.viewport[0]), 0, ow);
        const auto top = std::clamp(static_cast<std::int32_t>(raster.viewport[1]), 0, oh);
        const auto right = std::clamp(static_cast<std::int32_t>(raster.viewport[0] + raster.viewport[2]), left, ow);
        const auto bottom = std::clamp(static_cast<std::int32_t>(raster.viewport[1] + raster.viewport[3]), top, oh);
        raster.scissor[0] = left;
        raster.scissor[1] = top;
        raster.scissor[2] = right - left;
        raster.scissor[3] = bottom - top;
    }
    if (!destination && options.originX) { // `unclipped` and the clip adjustments stay picture-relative
        raster.viewport[0] += static_cast<float>(options.originX);
        raster.scissor[0] += static_cast<std::int32_t>(options.originX);
    }
    return raster;
}

// c / 16 for a 5-bit colour channel, read from a table: on the PS3's PPU an integer to
// float conversion goes through memory and stalls (load-hit-store).
constexpr float kSixteenths[32] = {0 / 16.0f, 1 / 16.0f, 2 / 16.0f, 3 / 16.0f, 4 / 16.0f, 5 / 16.0f, 6 / 16.0f,
    7 / 16.0f, 8 / 16.0f, 9 / 16.0f, 10 / 16.0f, 11 / 16.0f, 12 / 16.0f, 13 / 16.0f, 14 / 16.0f, 15 / 16.0f,
    16 / 16.0f, 17 / 16.0f, 18 / 16.0f, 19 / 16.0f, 20 / 16.0f, 21 / 16.0f, 22 / 16.0f, 23 / 16.0f, 24 / 16.0f,
    25 / 16.0f, 26 / 16.0f, 27 / 16.0f, 28 / 16.0f, 29 / 16.0f, 30 / 16.0f, 31 / 16.0f};

// The same for a byte over 128 (GS blend constants) and over 16 (a solid strip's K).
template <int Divisor>
constexpr std::array<float, 256> ByteFractions() noexcept
{
    std::array<float, 256> table{};
    for (int i = 0; i < 256; ++i) table[static_cast<std::size_t>(i)] = static_cast<float>(i) / Divisor;
    return table;
}
constexpr auto kByteOver128 = ByteFractions<128>();
constexpr auto kByteOver16 = ByteFractions<16>();
constexpr auto kByteFloat = ByteFractions<1>();
constexpr float kPowersOfTwo[8] = {1.0f, 2.0f, 4.0f, 8.0f, 16.0f, 32.0f, 64.0f, 128.0f};

// Waiting for a digest chunk: at low SMT priority on the PPU (the other hardware thread and
// the SPUs keep working), ended by DigestSpinEnd.
inline void DigestSpin() noexcept
{
#if defined(__powerpc__) || defined(__PPC__)
    __asm__ volatile("or 1,1,1");
#else
    std::this_thread::yield();
#endif
}
inline void DigestSpinEnd() noexcept
{
#if defined(__powerpc__) || defined(__PPC__)
    __asm__ volatile("or 2,2,2");
#endif
}

// The PPU's timebase (the digest path's timing in check mode); 0 elsewhere.
inline std::uint64_t DigestTicks() noexcept
{
#if defined(__powerpc__) || defined(__PPC__)
    return __builtin_ppc_get_timebase();
#else
    return 0;
#endif
}

// Finite test in float registers (x - x is 0 only for finite x).
inline bool FiniteValue(float v) noexcept { return v - v == 0.0f; }

void RequireFinite(const DrawVertex& vertex)
{
    for (float v : vertex.position)
        if (!FiniteValue(v)) throw std::runtime_error("Nonfinite original vertex position");
    for (float v : vertex.uvq)
        if (!FiniteValue(v)) throw std::runtime_error("Nonfinite original texture coordinate");
    for (float v : vertex.color)
        if (!FiniteValue(v)) throw std::runtime_error("Nonfinite original vertex color");
}

void Require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

// Strip triangulation exactly as DecodeNativeSolidTopology: the engine's prepared
// order when it is current, otherwise alternating strip winding with ADC skips.
std::uint32_t SolidTopology(const EditorMarkerSolidGeometry::Strip& strip, bool lines,
    std::array<std::uint8_t, 48>& order, std::array<std::uint8_t, 138>& indices, std::uint32_t& indexCount)
{
    const auto count = strip.positions.size();
    Require(count <= 48 && strip.nativeUniqueOrder.size() <= 48 && strip.nativeTriangleOrder.size() <= 138,
        "Native strip topology exceeds its source packet bound");
    std::array<std::uint8_t, 48> decoded{};
    std::uint64_t mask{};
    std::uint32_t unique = 0;
    indexCount = 0;
    const auto vertex = [&](std::size_t index) {
        Require(index < count && unique < 48, "Native strip vertex ordinal is invalid");
        decoded[index] = static_cast<std::uint8_t>(unique);
        order[unique++] = static_cast<std::uint8_t>(index);
        mask |= std::uint64_t(1) << index;
    };
    if (lines) {
        for (std::size_t current = 1; current < count; ++current) {
            if (strip.drawDisableMask & (std::uint64_t(1) << current)) continue;
            for (const auto index : {current - 1, current}) {
                if (!(mask & (std::uint64_t(1) << index))) vertex(index);
                indices[indexCount++] = decoded[index];
            }
        }
    } else if (strip.nativeTopologyCount == count && strip.nativeTopologyMask == strip.drawDisableMask) {
        for (const auto index : strip.nativeUniqueOrder) vertex(index);
        for (const auto index : strip.nativeTriangleOrder) {
            Require(index < count && (mask & (std::uint64_t(1) << index)),
                "Native triangle references an absent source vertex");
            indices[indexCount++] = decoded[index];
        }
    } else {
        for (std::size_t triangle = 2; triangle < count; ++triangle) {
            if (strip.drawDisableMask & (std::uint64_t(1) << triangle)) continue;
            const std::size_t corners[] = {triangle - 2 + (triangle & 1u), triangle - 1 - (triangle & 1u), triangle};
            for (const auto index : corners) {
                if (!(mask & (std::uint64_t(1) << index))) vertex(index);
                indices[indexCount++] = decoded[index];
            }
        }
    }
    return unique;
}

} // namespace

std::uint32_t SolidStripTopology(const EditorMarkerSolidGeometry::Strip& strip, bool lines,
    std::array<std::uint8_t, 48>& order, std::array<std::uint8_t, 138>& indices, std::uint32_t& indexCount)
{
    return SolidTopology(strip, lines, order, indices, indexCount);
}

bool DrawBatch::SameState(const DrawBatch& o) const noexcept
{
    return resident < 0 && o.resident < 0 && target == o.target && sampledTarget == o.sampledTarget && sampledPreviousFrame == o.sampledPreviousFrame &&
        texture == o.texture && blend == o.blend && blendConstant == o.blendConstant &&
        textureFunction == o.textureFunction && alphaTest == o.alphaTest && minification == o.minification &&
        lodScale == o.lodScale && lodK == o.lodK && textureQScale == o.textureQScale &&
        depthTest == o.depthTest && depthWrite == o.depthWrite && untextured == o.untextured &&
        showcaseEnvironmentBlend == o.showcaseEnvironmentBlend && clampTopLeft == o.clampTopLeft &&
        lines == o.lines && particle == o.particle && overlay == o.overlay && depthPalette == o.depthPalette && depthScale == o.depthScale &&
        std::memcmp(viewport, o.viewport, sizeof(viewport)) == 0 &&
        std::memcmp(depthRange, o.depthRange, sizeof(depthRange)) == 0 &&
        std::memcmp(scissor, o.scissor, sizeof(scissor)) == 0;
}

bool ReduceGsBlend(std::uint32_t blend, BlendState& state) noexcept
{
    const int a = static_cast<int>(blend & 255u), b = static_cast<int>((blend >> 8) & 255u),
              c = static_cast<int>((blend >> 16) & 255u), d = static_cast<int>(blend >> 24);
    if (a > 2 || b > 2 || c > 2 || d > 2) return false;
    state.factor = c == 0 ? BlendAlphaSource::Source : c == 1 ? BlendAlphaSource::Destination : BlendAlphaSource::Constant;
    bool ok = true;
    const auto coefficient = [&](int lane, bool& negative) {
        const int variable = (a == lane ? 1 : 0) - (b == lane ? 1 : 0), constant = d == lane ? 1 : 0;
        negative = variable < 0 && constant == 0;
        if (!variable) return constant ? BlendFactor::One : BlendFactor::Zero;
        if (variable == 1 && !constant) return BlendFactor::Factor;
        if (variable == -1) return constant ? BlendFactor::InverseFactor : BlendFactor::Factor;
        ok = false;  // needs destination feedback
        return BlendFactor::Zero;
    };
    bool sourceNegative{}, destinationNegative{};
    state.source = coefficient(0, sourceNegative);
    state.destination = coefficient(1, destinationNegative);
    if (!ok || (sourceNegative && destinationNegative)) return false;
    state.operation = sourceNegative ? BlendOperation::ReverseSubtract
        : destinationNegative       ? BlendOperation::Subtract
                                    : BlendOperation::Add;
    state.enabled = !(state.source == BlendFactor::One && state.destination == BlendFactor::Zero &&
        state.operation == BlendOperation::Add);
    return true;
}

void DrawListBuilder::BuildRange(const EcstasyFrame& frame, const DrawListOptions& options, std::size_t begin,
    std::size_t end, Output& out)
{
    out.vertices.clear();
    out.indices.clear();
    out.batches.clear();
    out.residents.clear();
    out.transforms.clear();
    out.lightings.clear();
    out.lightings.emplace_back(); // 0: authored colour
    out.missing.clear();
    out.palettes.clear();
    out.statistics = {};

    // Resident strips share lighting (same context, material and flags) and transforms (same
    // target and matrix): the ones this range prepared, in small direct-mapped caches. The
    // context and material are immutable while the frame is built, and the frame keeps them.
    struct LightingSlot {
        const SceneLightContext* context{};
        const EditorMarkerLightMaterial* material{};
        std::uint32_t flags{};
        std::int32_t index{-1}; // ResidentLightings() index, -1: no GPU lighting (CPU path)
    };
    struct TransformSlot {
        const EcstasyRenderTarget* target{};
        std::array<float, 16> localToClip{};
        std::uint32_t index{};
    };
    std::array<LightingSlot, 64> lightingSlots{};
    std::array<TransformSlot, 32> transformSlots{};
    const auto sharedLightingOf = [&](const SceneLightContext* context, const EditorMarkerLightMaterial* material,
                                      std::uint32_t drawFlags) -> std::int32_t {
        const auto key = static_cast<std::uint32_t>((reinterpret_cast<std::uintptr_t>(context) >> 4) ^
                             (reinterpret_cast<std::uintptr_t>(material) >> 2)) ^
            (drawFlags << 7);
        auto& slot = lightingSlots[(key * 0x9e3779b1u) >> 26];
        if (!options.unsharedResidentState && slot.context == context && slot.material == material &&
            slot.flags == drawFlags)
            return slot.index;
        EcstasyGpuLighting lighting;
        std::int32_t index = -1;
        if (EcstasyPrepareGpuLighting(*context, material, drawFlags, lighting)) {
            index = static_cast<std::int32_t>(out.lightings.size());
            out.lightings.push_back(lighting);
        }
        slot = {context, material, drawFlags, index};
        return index;
    };
    const auto sharedLighting = [&](const EcstasyDrawCommand& draw) -> std::int32_t {
        return sharedLightingOf(draw.lightContext.get(), draw.lightMaterial, draw.drawFlags);
    };
    // Folds the GS clip-Z remap and the display translation (mapClip) into the matrix: both are
    // linear in the clip coordinates. For solid strips the raster depends on the target alone.
    const auto sharedTransformOf = [&](const float* m, const EcstasyRenderTarget* target, const Raster& raster,
                                       bool translated) {
        std::uint32_t bits[3];
        std::memcpy(bits, m + 12, sizeof(bits));
        const auto key = (bits[0] * 0x9e3779b1u) ^ (bits[1] * 0x85ebca6bu) ^ bits[2] ^
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(target) >> 4);
        auto& slot = transformSlots[(key * 0x27d4eb2fu) >> 27];
        if (!options.unsharedResidentState && slot.target == target &&
            std::memcmp(slot.localToClip.data(), m, sizeof(slot.localToClip)) == 0)
            return slot.index;
        ResidentTransform transform;
        for (int column = 0; column < 4; ++column) {
            const double x = m[column * 4], y = m[column * 4 + 1], z = m[column * 4 + 2], w = m[column * 4 + 3];
            auto* folded = transform.modelToClip.data() + column * 4;
            folded[0] = static_cast<float>(translated ? x * raster.clipScale[0] + w * raster.clipOffset[0] : x);
            folded[1] = static_cast<float>(translated ? y * raster.clipScale[1] + w * raster.clipOffset[1] : y);
            folded[2] = static_cast<float>((z + w) * 0.5);
            folded[3] = static_cast<float>(w);
        }
        std::copy(eUnitVector4, eUnitVector4 + 4, transform.unit.begin());
        slot.target = target;
        std::memcpy(slot.localToClip.data(), m, sizeof(slot.localToClip));
        slot.index = static_cast<std::uint32_t>(out.transforms.size());
        out.transforms.push_back(transform);
        return slot.index;
    };
    const auto sharedTransform = [&](const EcstasyDrawCommand& draw, const Raster& raster, bool translated) {
        return sharedTransformOf(draw.localToClip.data(), draw.target, raster, translated);
    };

    std::array<float, 2> lastDepthRange{};
    std::array<float, 4> lastDepthProjection{};
    std::int32_t lastDepthFormat{};
    bool depthRangeValid = false;
    struct RasterCache {
        const EcstasyRenderTarget* target{};
        std::int32_t destination{};
        EcstasyUiPlacement placement{};
        std::uint32_t outputWidth{}, outputHeight{};
        std::array<double, 2> translation{};
        float displayWidth{}, displayHeight{};
        Raster raster;
        bool valid{};
    } rasterCache;
    // Profiler phases (sampled by the PS3 watchdog); only the calling thread marks, the
    // worker building the second half would overwrite the same marker.
    const bool mark = &out == &first_;
    const auto phase = [mark](int value) {
        (void)value;
        if (mark) HP2_RENDER_DETAIL(value);
    };

    const auto append = [&](const DrawVertex& vertex) {
        RequireFinite(vertex);
        const auto index = static_cast<std::uint32_t>(out.vertices.size());
        out.vertices.push_back(vertex);
        return index;
    };

    const auto rasterFor = [&](const EcstasyRenderTarget* target, std::int32_t destination, EcstasyUiPlacement placement,
                               std::uint32_t outputWidth, std::uint32_t outputHeight,
                               const std::array<double, 2>& translation) -> const Raster& {
        if (options.legacyBuild || !rasterCache.valid || rasterCache.target != target ||
            rasterCache.destination != destination || rasterCache.placement != placement ||
            rasterCache.outputWidth != outputWidth || rasterCache.outputHeight != outputHeight ||
            rasterCache.translation[0] != translation[0] || rasterCache.translation[1] != translation[1]) {
            rasterCache.raster =
                ResolveRaster(*target, destination, placement, outputWidth, outputHeight, translation, options);
            rasterCache.target = target;
            rasterCache.destination = destination;
            rasterCache.placement = placement;
            rasterCache.outputWidth = outputWidth;
            rasterCache.outputHeight = outputHeight;
            rasterCache.translation = translation;
            rasterCache.displayWidth = static_cast<float>(target->width);
            rasterCache.displayHeight = static_cast<float>(target->height);
            rasterCache.valid = true;
        }
        return rasterCache.raster;
    };
    // projection: a clip-to-screen matrix, of which elements 10, 11, 14 and 15 (the key) are read.
    const auto depthRangeFor = [&](const std::array<float, 4>& key, const float* projection,
                                   std::int32_t format) -> const std::array<float, 2>& {
        if (!depthRangeValid || std::memcmp(key.data(), lastDepthProjection.data(), sizeof(key)) != 0 ||
            format != lastDepthFormat) {
            lastDepthRange = ecstasyNativeDepthRange(projection, format);
            lastDepthProjection = key;
            lastDepthFormat = format;
            depthRangeValid = true;
        }
        return lastDepthRange;
    };
    const auto scrollFor = [&](const std::uint8_t* textureRecord, std::int8_t scrollMode, float scroll[2]) {
        const bool override = textureAnimationScrollSpeed[0] != 0.0f || textureAnimationScrollSpeed[1] != 0.0f;
        for (std::size_t axis = 0; axis < 2; ++axis) {
            const auto rate = override ? textureAnimationScrollSpeed[axis] /
                    static_cast<float>(static_cast<std::int16_t>(ReadU16(textureRecord + 0x24 + axis * 2)))
                                       : ReadFloat(textureRecord + 0x7c + axis * 4);
            scroll[axis] = TextureInfo::GetScroll(frame.TextureTime(), rate,
                override ? textureAnimationScrollMode : scrollMode,
                override ? textureAnimationScrollInterval : ReadFloat(textureRecord + 0x84));
        }
    };

    // The host's digests of this frame's commands (draw_digest.h), chunk after chunk as they
    // complete. A resident solid strip is built from its record alone, with the values the
    // general path below reads through the command's pointers; everything else, and any
    // strip the general path would refuse or draw on the CPU, takes the general path.
    const DrawDigestView* digest = digestActive_ ? &digest_ : nullptr;
    std::size_t digestChunk = ~static_cast<std::size_t>(0);
    bool digestUsable = false;
    std::uint32_t digestMatrixBase = 0, digestMatrixCount = 0;
    std::uint32_t digestCommands = 0, digestWaits = 0;
    // Check mode: the ticks of the digest path's parts (NativeProfile.hpp, kCountDigestTicks*).
    const bool digestTiming = digest && hp2::TestActive(hp2::kTestDrawDigestCheck);
    std::uint64_t digestTicks[6]{}, digestMark = 0, digestWaitTicks = 0;
    bool generalPending = false;
    int generalGroup = 0; // of the general command being built: UI, particles, world strips, world polygons, solid, other
    std::uint64_t generalTicks[6]{};
    // The general path's parts: state, raster, vertices (the rest: the batch and the loop).
    std::uint64_t generalParts[3]{}, generalMark = 0;
    const auto generalLap = [&](int part) {
        if (!digestTiming) return;
        const auto now = DigestTicks();
        generalParts[part] += now - generalMark;
        generalMark = now;
    };
    const auto lap = [&](int part) {
        if (!digestTiming) return;
        const auto now = DigestTicks();
        digestTicks[part] += now - digestMark;
        if (part == 5) generalTicks[generalGroup] += now - digestMark;
        digestMark = now;
    };
    // The chunk's matrices already entered into this range's transforms (sharedTransformOf's
    // answer for them; it stays valid within a chunk, where the host shares by the same rule).
    std::array<std::int32_t, HP2_DRAW_DIGEST_CHUNK> chunkTransforms{};
    const auto enterChunk = [&](std::size_t chunk) {
        digestChunk = chunk;
        digestUsable = false;
        if (digestFailed_.load(std::memory_order_relaxed) || chunk >= digest->chunkCount) return;
        const volatile Hp2DrawDigestChunk& state = digest->chunks[chunk];
        if (state.done != digest->generation) {
            ++digestWaits;
            const auto waitFrom = digestTiming ? DigestTicks() : 0;
            struct Waited { // the wait's ticks apart from the parts' (every way out)
                bool timing;
                std::uint64_t from;
                std::uint64_t& total;
                std::uint64_t& mark;
                ~Waited()
                {
                    if (!timing) return;
                    const auto ticks = DigestTicks() - from;
                    total += ticks;
                    mark += ticks;
                }
            } waited{digestTiming, waitFrom, digestWaitTicks, digestMark};
            const auto started = std::chrono::steady_clock::now();
            for (std::uint32_t spins = 1; state.done != digest->generation; ++spins) {
                DigestSpin();
                if ((spins & 1023u) == 0 &&
                    std::chrono::steady_clock::now() - started > std::chrono::milliseconds(250)) {
                    DigestSpinEnd();
                    digestFailed_.store(true, std::memory_order_relaxed);
                    return;
                }
            }
            DigestSpinEnd();
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (state.error) return;
        digestMatrixBase = state.matrixBase;
        digestMatrixCount = state.matrixCount;
        chunkTransforms.fill(-1);
        digestUsable = true;
    };
    // True: the command is done (built or skipped as the general path would).
    const auto buildFromDigest = [&](const Hp2DrawDigest& record, const EcstasyDrawCommand& draw) -> bool {
        const auto pointer = [](std::uint32_t address) { return static_cast<std::uintptr_t>(address); };
        const auto kind = static_cast<EcstasyDrawKind>(record.kind);
        const bool reflection = kind == EcstasyDrawKind::SolidReflectionStrip;
        const bool specular = kind == EcstasyDrawKind::SolidSpecularStrip;
        const bool targetSample = record.sampledTarget != 0;
        const auto* target = reinterpret_cast<const EcstasyRenderTarget*>(pointer(record.target));
        const std::size_t count = record.positions;
        const bool lit = (record.drawFlags & 0xc0u) != 0;
        const bool needsLighting = lit || reflection;
        const std::uint8_t textureFunction = targetSample || reflection ? 0 : record.wire4e;
        // What the general path requires of a command, and what it asks of a resident strip.
        if (!options.residentSolidStrips || record.transform >= digestMatrixCount || target->id < 0 ||
            target->id > 14 || target->width <= 0 || target->height <= 0 || textureFunction > 3 ||
            record.textureCoordinates != count || record.colors != count ||
            (needsLighting && (!record.lightContext || !record.lightMaterial || record.normals != count)) ||
            (record.nativeRenderEggState & EcstasyRenderEggWireframe) != 0 || !record.revision || count > 48 ||
            record.topologyCount != count || !record.topologyMaskMatches)
            return false;
        lap(4);
        const auto destination = target->id >= 7 ? target->id : 0;
        const auto sampled = targetSample
            ? (reinterpret_cast<const EcstasyRenderTarget*>(pointer(record.sampledTarget))->id >= 7
                      ? reinterpret_cast<const EcstasyRenderTarget*>(pointer(record.sampledTarget))->id
                      : 0)
            : -1;
        if (destination && !options.targetSize[static_cast<std::size_t>(destination)][0]) {
            ++out.statistics.skippedTargets;
            return true;
        }
        const bool zWrite = record.zWriteEnabled != 0;
        DrawBatch batch;
        batch.texture = targetSample ? nullptr : reinterpret_cast<const TextureInfo*>(pointer(record.texture));
        batch.sourceKind = record.kind;
        batch.overlay = record.overlay != 0;
        batch.untextured = (record.nativeRenderEggState & EcstasyRenderEggTexturing) == 0;
        batch.showcaseEnvironmentBlend = reflection && record.showcaseEnvironmentBlend != 0 && !batch.untextured;
        batch.clampTopLeft = !targetSample && (record.nativeRenderEggState & EcstasyRenderEggClampTopLeft) != 0;
        batch.target = destination;
        batch.sampledTarget = sampled;
        batch.sampledPreviousFrame = record.sampledPreviousFrame != 0;
        batch.depthTest = true;
        batch.depthWrite = targetSample ? zWrite : zWrite && record.depthSorted == 0;
        if (reflection || specular) batch.depthWrite = false;
        batch.blend = record.rasterState[0];
        batch.blendConstant = kByteOver128[record.rasterState[1] & 255u];
        batch.textureFunction = textureFunction;
        batch.alphaTest = static_cast<std::uint8_t>(
            targetSample || reflection || specular ? 0 : record.requiresDepthSort ? 1 : 0);
        batch.minification = static_cast<std::int8_t>(targetSample ? 2 : record.wire70);
        if (options.textureLod && batch.minification >= 0) {
            float lodK = 0.0f;
            if (!targetSample && kind == EcstasyDrawKind::SolidStrip) {
                lodK = kByteOver16[static_cast<std::uint8_t>(record.autoK)];
            } else if (!targetSample) {
                std::int32_t k = (record.wire72 | (record.wire73 << 8)) & 0xfff;
                if (k & 0x800) k -= 0x1000;
                lodK = static_cast<float>(k) * 0.0625f;
            }
            batch.lodScale = targetSample ? 1.0f : kPowersOfTwo[record.wire71 & 7u];
            batch.lodK = lodK;
            batch.textureQScale = record.textureQScale;
        }
        if (kind == EcstasyDrawKind::SolidStrip) {
            const auto alpha = record.wire76;
            batch.blend = (alpha & 3u) | (((alpha >> 2) & 3u) << 8) | (((alpha >> 4) & 3u) << 16) |
                (((alpha >> 6) & 3u) << 24);
            batch.blendConstant = kByteOver128[record.wire77];
            const bool fullAlpha = record.wire4f != 0 || record.drawFlag4Enabled != 0;
            batch.alphaTest = fullAlpha || target->id == 14 ? 0 : 2;
            batch.depthWrite = zWrite && record.wire50 != 0;
        }
        lap(0);
        const auto outputWidth = destination ? options.targetSize[static_cast<std::size_t>(destination)][0] : options.width;
        const auto outputHeight = destination ? options.targetSize[static_cast<std::size_t>(destination)][1] : options.height;
        // Read where they are: a value stored and loaded again at once stalls the PPU.
        static const std::array<double, 2> noTranslation{};
        const std::array<double, 2>& translation = destination ? noTranslation : frame.DisplayTranslation();
        const Raster& raster =
            rasterFor(target, destination, EcstasyUiPlacement::OriginalCanvas, outputWidth, outputHeight, translation);
        std::copy(raster.viewport, raster.viewport + 4, batch.viewport);
        std::copy(raster.scissor, raster.scissor + 4, batch.scissor);
        if (!depthRangeValid || target->format != lastDepthFormat ||
            std::memcmp(record.depthProjection, lastDepthProjection.data(), sizeof(record.depthProjection)) != 0) {
            const std::array<float, 4> key{{record.depthProjection[0], record.depthProjection[1],
                record.depthProjection[2], record.depthProjection[3]}};
            float projection[16]{};
            projection[10] = key[0];
            projection[11] = key[1];
            projection[14] = key[2];
            projection[15] = key[3];
            depthRangeFor(key, projection, target->format);
        }
        batch.depthRange[0] = lastDepthRange[0];
        batch.depthRange[1] = lastDepthRange[1];
        if (batch.scissor[2] <= 0 || batch.scissor[3] <= 0) {
            ++out.statistics.emptyScissor;
            return true;
        }
        float scroll[2]{};
        const auto* textureRecord = reinterpret_cast<const std::uint8_t*>(pointer(record.scrollRecord));
        const auto scrollMode = textureRecord && !reflection ? record.scrollMode : static_cast<std::int8_t>(0);
        if (scrollMode) scrollFor(textureRecord, scrollMode, scroll);
        lap(1);
        phase(1110); // resident lighting
        const auto lighting = needsLighting
            ? sharedLightingOf(reinterpret_cast<const SceneLightContext*>(pointer(record.lightContext)),
                  reinterpret_cast<const EditorMarkerLightMaterial*>(pointer(record.lightMaterial)), record.drawFlags)
            : 0;
        if (lighting < 0) return false; // lit on the CPU: the general path
        phase(1111); // resident transform, residency
        ResidentStrip resident;
        resident.lighting = static_cast<std::uint32_t>(lighting);
        resident.reflection = reflection;
        resident.reflectionColour = (record.drawFlags & 4u) != 0;
        resident.reflectionAlphaScale = targetSample ? 128.0f / 255.0f : 1.0f;
        const std::uint32_t indexCount = record.triangleOrder;
        if (!indexCount) return true;
        resident.strip = reinterpret_cast<const EditorMarkerSolidGeometry::Strip*>(pointer(record.strip));
        resident.revision = record.revision;
        resident.command = &draw;
        resident.alphaScale = record.alphaScale;
        resident.scroll = {{scroll[0], scroll[1]}};
        auto& entered = chunkTransforms[record.transform];
        if (options.unsharedResidentState || entered < 0)
            entered = static_cast<std::int32_t>(sharedTransformOf(digest->matrices[digestMatrixBase + record.transform],
                target, raster, translation[0] != 0.0 || translation[1] != 0.0));
        resident.transform = static_cast<std::uint32_t>(entered);
        lap(2);
        if (options.residentGeneration && record.residencyGeneration == options.residentGeneration &&
            record.residencyRevision == record.revision && record.residencyIndexCount) {
            resident.indexOffset = record.residencyIndexOffset;
            resident.indexCount = record.residencyIndexCount;
        } else {
            out.missing.push_back(static_cast<std::uint32_t>(out.residents.size()));
        }
        batch.resident = static_cast<std::int32_t>(out.residents.size());
        batch.firstIndex = 0;
        batch.indexCount = indexCount;
        out.residents.push_back(resident);
        out.statistics.triangles += indexCount / 3;
        ++out.statistics.residentStrips;
        out.batches.push_back(batch);
        lap(3);
        return true;
    };

    const auto& commands = frame.Commands();
    const auto& order = frame.DrawOrder();
    if (digestTiming) digestMark = DigestTicks();
    for (std::size_t commandIndex = begin; commandIndex < end; ++commandIndex) {
        lap(generalPending ? 5 : 4); // the end of the previous command
        generalPending = false;
        const Hp2DrawDigest* record = nullptr;
        if (digest) {
            if (commandIndex / HP2_DRAW_DIGEST_CHUNK != digestChunk) enterChunk(commandIndex / HP2_DRAW_DIGEST_CHUNK);
            if (digestUsable && digest->records[commandIndex].state == 1) record = digest->records + commandIndex;
#if defined(__GNUC__) || defined(__clang__)
            // The records a few commands on (the SPUs wrote them: none is in the PPU's cache),
            // and where this range's next batches and residents go.
            const auto* ahead = reinterpret_cast<const char*>(digest->records + commandIndex) + 4 * sizeof(Hp2DrawDigest);
            __builtin_prefetch(ahead);
            __builtin_prefetch(ahead + sizeof(Hp2DrawDigest) - 1);
            __builtin_prefetch(reinterpret_cast<const char*>(out.batches.data() + out.batches.size() + 3), 1);
            __builtin_prefetch(reinterpret_cast<const char*>(out.residents.data() + out.residents.size() + 3), 1);
#endif
        }
        // A packed command (draw_digest.h, state 2): the general path below builds it from
        // the block's copies, which lie one after the other.
        const std::uint8_t* packed = nullptr;
        if (digest && digestUsable && digest->records[commandIndex].state == 2) {
            packed = digest->extras + digest->records[commandIndex].extra;
#if defined(__GNUC__) || defined(__clang__)
            for (std::size_t offset = 640; offset < 1280; offset += 128)
                __builtin_prefetch(reinterpret_cast<const char*>(packed) + offset);
#endif
        }
        const std::uint8_t* packedWire =
            packed ? packed + ((sizeof(EcstasyDrawCommand) + 15) & ~static_cast<std::size_t>(15)) : nullptr;
        // A later command of this chunk that has a record is not read at all.
        const auto gathered = [&](std::size_t position) {
            return digestUsable && position / HP2_DRAW_DIGEST_CHUNK == digestChunk &&
                digest->records[position].state != 0;
        };
        // In draw order; the commands themselves are in capture order (EcstasyFrame::DrawOrder),
        // so fetch the next ones while this one is built, and the strip and texture of the
        // next one, whose lines were requested an iteration ago.
        if (!order.empty() && commandIndex + 2 < end && !gathered(commandIndex + 2))
            PrefetchCommand(commands[order[commandIndex + 2]]);
        if (!options.legacyBuild && commandIndex + 1 < end && !gathered(commandIndex + 1))
            PrefetchReferences(commands[order.empty() ? commandIndex + 1 : order[commandIndex + 1]]);
        const auto& draw = packed ? *reinterpret_cast<const EcstasyDrawCommand*>(packed)
                                  : commands[order.empty() ? commandIndex : order[commandIndex]];
        ++out.statistics.commands;
        if (packed && digestTiming) {
            // Check (l): the block against the command it copies. 100 x the kind + what differs
            // (1 the command's bytes before its polygon pointer, 2 the payload's size, 4 the
            // payload, 8 the texture's bytes, 16 the bytes after the strip pointer).
            const auto& real = commands[order.empty() ? commandIndex : order[commandIndex]];
            int bad = 0;
            const auto* a = reinterpret_cast<const char*>(&draw);
            const auto* b = reinterpret_cast<const char*>(&real);
            const std::size_t head = offsetof(EcstasyDrawCommand, polygon);
            const std::size_t tail = offsetof(EcstasyDrawCommand, strip);
            if (std::memcmp(a, b, head) != 0) bad |= 1;
            if (std::memcmp(a + tail, b + tail, sizeof(EcstasyDrawCommand) - tail) != 0) bad |= 16;
            if (real.worldStrip) {
                if (!draw.worldStrip || draw.worldStrip->size() != real.worldStrip->size()) bad |= 2;
                else if (std::memcmp(draw.worldStrip->data(), real.worldStrip->data(),
                             real.worldStrip->size() * sizeof(frontend::FlailerPolyVertex)) != 0)
                    bad |= 4;
            } else if (real.particleGroup) {
                if (!draw.particleGroup || draw.particleGroup->size() != real.particleGroup->size()) bad |= 2;
                else if (std::memcmp(draw.particleGroup->data(), real.particleGroup->data(),
                             real.particleGroup->size() * sizeof(EcstasyParticleQuad)) != 0)
                    bad |= 4;
            } else if (real.polygon) {
                if (!draw.polygon || std::memcmp(draw.polygon, real.polygon, sizeof(frontend::FlailerPoly)) != 0) bad |= 4;
            } else {
                bad |= 2;
            }
            if (real.texture && std::memcmp(packedWire, real.texture->descriptor->authoredRecord + HP2_DRAW_DIGEST_WIRE_FIRST,
                                    HP2_DRAW_DIGEST_WIRE_BYTES) != 0)
                bad |= 8;
            if (bad) {
                HP2_COUNT(hp2::kCountDigestPackBad, 1);
                for (int bit = 0; bit < 5; ++bit)
                    if (bad & (1 << bit)) HP2_COUNT(hp2::kCountDigestPackBadHead + bit, 1);
                HP2_COUNT(real.worldStrip ? hp2::kCountDigestPackBadStrip
                        : real.particleGroup ? hp2::kCountDigestPackBadParticle : hp2::kCountDigestPackBadPolygon, 1);
            }
            HP2_COUNT(hp2::kCountDigestPacked, 1);
        }
        phase(1100); // per-command state
        if (record && buildFromDigest(*record, draw)) {
            ++digestCommands;
            continue;
        }
        generalPending = true;
        if (digestTiming) {
            generalMark = DigestTicks();
            HP2_COUNT(hp2::kCountDigestGeneral, 1);
            switch (draw.kind) {
            case EcstasyDrawKind::FlailerPolygon: generalGroup = 0; break;
            case EcstasyDrawKind::ParticleGroup: generalGroup = 1; break;
            case EcstasyDrawKind::WorldStrip:
            case EcstasyDrawKind::RenderTargetStrip: generalGroup = 2; break;
            case EcstasyDrawKind::WorldPolygon: generalGroup = 3; break;
            case EcstasyDrawKind::SolidStrip:
            case EcstasyDrawKind::SolidReflectionStrip:
            case EcstasyDrawKind::SolidSpecularStrip: generalGroup = 4; break;
            default: generalGroup = 5; break;
            }
        }
        if (draw.kind == EcstasyDrawKind::FogPass) {
            // EcstasyVulkanDevice Gather, FogPass: one triangle over the view's rectangle of
            // the display target, no depth test or write, the palette pass's own GS blend.
            Require(draw.depthPalette && draw.target && draw.target->id >= 0 && draw.target->id < 7 &&
                    draw.target->width > 0 && draw.target->height > 0,
                "Fog packet lost its source view/palette");
            const double sx = static_cast<double>(options.width) / options.logicalWidth;
            const double sy = static_cast<double>(options.height) / options.logicalHeight;
            const auto translation = frame.DisplayTranslation();
            const double x = draw.target->left * sx + translation[0] * options.width;
            const double y = draw.target->top * sy + translation[1] * options.height;
            const double left = std::clamp(x, 0.0, static_cast<double>(options.width));
            const double top = std::clamp(y, 0.0, static_cast<double>(options.height));
            const double right = std::clamp(x + draw.target->width * sx, 0.0, static_cast<double>(options.width));
            const double bottom = std::clamp(y + draw.target->height * sy, 0.0, static_cast<double>(options.height));
            if (right <= left || bottom <= top) {
                ++out.statistics.emptyScissor;
                continue;
            }
            DrawBatch fog;
            fog.target = 0;
            fog.textureFunction = 5;
            fog.sourceKind = static_cast<std::uint8_t>(draw.kind);
            fog.overlay = draw.overlay;
            fog.blend = draw.depthPalette->blend;
            fog.blendConstant = draw.depthPalette->blendConstant;
            fog.depthPalette = &draw.depthPalette->palette;
            if (std::find(out.palettes.begin(), out.palettes.end(), fog.depthPalette) == out.palettes.end())
                out.palettes.push_back(fog.depthPalette);
            fog.depthScale = draw.target->format == 0x31 ? 16777215.0f : 65535.0f;
            fog.viewport[0] = static_cast<float>(left + options.originX);
            fog.viewport[1] = static_cast<float>(top);
            fog.viewport[2] = static_cast<float>(right - left);
            fog.viewport[3] = static_cast<float>(bottom - top);
            const auto l = static_cast<std::int32_t>(std::floor(left)), t = static_cast<std::int32_t>(std::floor(top));
            fog.scissor[0] = l + static_cast<std::int32_t>(options.originX);
            fog.scissor[1] = t;
            fog.scissor[2] = static_cast<std::int32_t>(std::ceil(right)) - l;
            fog.scissor[3] = static_cast<std::int32_t>(std::ceil(bottom)) - t;
            fog.firstIndex = static_cast<std::uint32_t>(out.indices.size());
            // Clip (-1,-1), (3,-1), (-1,3) covers the viewport; uv follows to the same pixels.
            // The depth it reads is the whole surface's.
            const double surface = options.surfaceWidth ? options.surfaceWidth : options.width;
            const float u0 = static_cast<float>((left + options.originX) / surface), v0 = static_cast<float>(top / options.height);
            const float du = static_cast<float>(2.0 * (right - left) / surface);
            const float dv = static_cast<float>(2.0 * (bottom - top) / options.height);
            const float corners[3][4] = {{-1, -1, u0, v0}, {3, -1, u0 + du, v0}, {-1, 3, u0, v0 + dv}};
            for (const auto& corner : corners) {
                DrawVertex vertex{};
                vertex.position[0] = corner[0];
                vertex.position[1] = corner[1];
                vertex.position[3] = 1.0f;
                vertex.uvq[0] = corner[2];
                vertex.uvq[1] = corner[3];
                vertex.uvq[2] = 1.0f;
                for (float& c : vertex.color) c = 1.0f;
                out.indices.push_back(append(vertex));
            }
            fog.indexCount = 3;
            out.batches.push_back(fog);
            continue;
        }
        switch (draw.kind) {
        case EcstasyDrawKind::BlackAndWhitePass:
        case EcstasyDrawKind::DestinationFilterPass:
        case EcstasyDrawKind::FocusMaskPass:
        case EcstasyDrawKind::DepthOfFieldPass:
            ++out.statistics.skippedPasses;
            continue;
        default:
            break;
        }

        const bool targetSample = draw.sampledTarget != nullptr;
        const bool rearSample = draw.kind == EcstasyDrawKind::RenderTargetPolygon;
        const bool remap = draw.kind == EcstasyDrawKind::RenderTargetStrip;
        const bool reflection = draw.kind == EcstasyDrawKind::SolidReflectionStrip;
        const bool specular = draw.kind == EcstasyDrawKind::SolidSpecularStrip;
        const bool filter = draw.kind == EcstasyDrawKind::ScreenFilterPolygon;
        const bool screenPolygon = draw.kind == EcstasyDrawKind::ScreenPolygon;
        const bool particle = draw.kind == EcstasyDrawKind::ParticleGroup;
        const bool mirrorOverlay = draw.kind == EcstasyDrawKind::MirrorOverlayPolygon;
        Require(draw.target && draw.target->id >= 0 && draw.target->id <= 14 && draw.target->width > 0 &&
                draw.target->height > 0 && (targetSample ? !draw.texture : draw.texture != nullptr),
            "Draw lost its actual image or render target");
        const auto destination = draw.target->id >= 7 ? draw.target->id : 0;
        const auto sampled = targetSample ? (draw.sampledTarget->id >= 7 ? draw.sampledTarget->id : 0) : -1;
        if (destination && !options.targetSize[static_cast<std::size_t>(destination)][0]) {
            ++out.statistics.skippedTargets;
            continue;
        }

        // The texture's authored record and flags: from a packed command's block (the bytes
        // from 0x4e on, which is all these kinds read), else from the texture.
        const std::uint8_t* wire = targetSample ? nullptr
            : packedWire                        ? packedWire - HP2_DRAW_DIGEST_WIRE_FIRST
                                                : draw.texture->descriptor->authoredRecord;
        const bool textureDepthSort = targetSample ? false
            : packedWire                           ? packedWire[HP2_DRAW_DIGEST_WIRE_BYTES] != 0
                                                   : draw.texture->requiresDepthSort;
        const bool textureFlag4 = targetSample ? false
            : packedWire                       ? packedWire[HP2_DRAW_DIGEST_WIRE_BYTES + 1] != 0
                                               : draw.texture->drawFlag4Enabled;
        const bool ui = draw.kind == EcstasyDrawKind::FlailerPolygon || rearSample || mirrorOverlay || filter ||
            remap || screenPolygon;
        const bool layeredUi = ui && (draw.rasterState[2] & 255u) != 0;

        DrawBatch batch;
        batch.firstIndex = static_cast<std::uint32_t>(out.indices.size());
        batch.texture = targetSample ? nullptr : draw.texture;
        const bool solidPrimitive = draw.kind == EcstasyDrawKind::SolidStrip || reflection || specular;
        batch.lines = solidPrimitive && (draw.nativeRenderEggState & EcstasyRenderEggWireframe) != 0;
        batch.sourceKind = static_cast<std::uint8_t>(draw.kind);
        batch.particle = particle;
        batch.overlay = draw.overlay;
        batch.untextured = solidPrimitive && (draw.nativeRenderEggState & EcstasyRenderEggTexturing) == 0;
        batch.showcaseEnvironmentBlend = reflection && draw.showcaseEnvironmentBlend && !batch.untextured;
        batch.clampTopLeft = DrawClampsTexture(draw);
        batch.target = destination;
        batch.sampledTarget = sampled;
        batch.sampledPreviousFrame = draw.sampledPreviousFrame;
        batch.depthTest = (!ui || layeredUi || rearSample || mirrorOverlay || filter || screenPolygon);
        batch.depthWrite = targetSample || filter ? draw.zWriteEnabled
            : layeredUi                          ? draw.zWriteEnabled && wire[0x50] != 0
                                                 : !ui && draw.zWriteEnabled && !draw.depthSorted;
        if (reflection || specular || remap) batch.depthWrite = false;
        batch.blend = draw.rasterState[0];
        batch.blendConstant = kByteOver128[draw.rasterState[1] & 255u];
        batch.textureFunction = targetSample || reflection ? 0 : wire[0x4e];
        batch.alphaTest = static_cast<std::uint8_t>(rearSample ? ecstasyNativeMirrorCompositeAlphaTest()
                : targetSample || reflection || specular || filter ? 0
                : textureDepthSort                                 ? 1
                                                                   : 0);
        batch.minification = static_cast<std::int8_t>(targetSample ? 2 : wire[0x70]);
        if (draw.kind == EcstasyDrawKind::FlailerPolygon) batch.minification = -1;
        if (options.textureLod && batch.minification >= 0) {
            // As the PC renderer (EcstasyVulkanDevice batch setup): sampled targets use L 0 and
            // K 0; CalcAutoK's byte is a solid strip's K (SetMipMapK11C328 loads it unsigned),
            // and the immediate world polygon and strip headers replicate K 0.
            // (Tables, not int-to-float conversions: those stall the PPU.)
            float lodK = 0.0f;
            if (!targetSample && draw.kind == EcstasyDrawKind::SolidStrip) {
                if (draw.strip) lodK = kByteOver16[static_cast<std::uint8_t>(draw.strip->autoK)];
            } else if (!targetSample && draw.kind != EcstasyDrawKind::WorldPolygon &&
                draw.kind != EcstasyDrawKind::WorldStrip) {
                std::int32_t k = ReadU16(wire + 0x72) & 0xfff;
                if (k & 0x800) k -= 0x1000;
                lodK = static_cast<float>(k) * 0.0625f;
            }
            batch.lodScale = targetSample ? 1.0f : kPowersOfTwo[wire[0x71] & 7u];
            batch.lodK = lodK;
            batch.textureQScale = draw.textureQScale;
        }
        if (draw.kind == EcstasyDrawKind::SolidStrip || draw.kind == EcstasyDrawKind::WorldStrip ||
            draw.kind == EcstasyDrawKind::WorldPolygon || particle || mirrorOverlay || screenPolygon) {
            const auto alpha = wire[0x76];
            if (!screenPolygon || !(draw.rasterState[1] & 0x00ff0000u)) {
                batch.blend = (alpha & 3u) | (((alpha >> 2) & 3u) << 8) | (((alpha >> 4) & 3u) << 16) |
                    (((alpha >> 6) & 3u) << 24);
                batch.blendConstant = kByteOver128[wire[0x77]];
            }
            const bool fullAlpha = (wire[0x4f] != 0) || textureFlag4;
            batch.alphaTest = fullAlpha || draw.target->id == 14 ? 0 : 2;
            batch.depthWrite = draw.zWriteEnabled && wire[0x50] != 0;
        }
        Require(batch.textureFunction <= 3, "Invalid authored GS texture function");

        const auto outputWidth = destination ? options.targetSize[static_cast<std::size_t>(destination)][0] : options.width;
        const auto outputHeight = destination ? options.targetSize[static_cast<std::size_t>(destination)][1] : options.height;
        auto placement = EcstasyUiPlacement::OriginalCanvas;
        if (rearSample)
            placement = EcstasyUiPlacement::CenteredCanvas;
        else if (draw.kind == EcstasyDrawKind::FlailerPolygon && (draw.rasterState[1] & 0x01000000u))
            placement = draw.uiPlacement;
        if (placement == EcstasyUiPlacement::HudLeftDuringRace)
            placement = frame.ApplicationState() == 6 ? EcstasyUiPlacement::HudLeft : EcstasyUiPlacement::OriginalCanvas;
        if (placement == EcstasyUiPlacement::MenuCanvas)
            placement = ecstasyResolveMenuCanvas(draw.polygon, frame.InGamePresentation());
        if (draw.kind == EcstasyDrawKind::FlailerPolygon && placement == EcstasyUiPlacement::OriginalCanvas &&
            !frame.InGamePresentation())
            placement = EcstasyUiPlacement::CenteredCanvas;
        const auto translation = destination ? std::array<double, 2>{} : frame.DisplayTranslation();
        // Consecutive commands mostly draw into the same target with the same placement: reuse
        // the raster state (its int-to-float conversions stall the PPU).
        generalLap(0);
        const Raster& raster = rasterFor(draw.target, destination, placement, outputWidth, outputHeight, translation);
        const float displayWidth = rasterCache.displayWidth;
        const float displayHeight = rasterCache.displayHeight;
        std::copy(raster.viewport, raster.viewport + 4, batch.viewport);
        std::copy(raster.scissor, raster.scissor + 4, batch.scissor);

        float canvasWidth = 640.0f, canvasHeight = 480.0f;
        std::array<float, 2> imageScale{{1.0f, 1.0f}};
        if (placement == EcstasyUiPlacement::FitImage) {
            Require(draw.polygon != nullptr, "Movie has no authored presentation rectangle");
            const auto& corner = draw.polygon->vertices[2];
            canvasWidth = corner.position[0];
            canvasHeight = corner.position[1];
            if (canvasWidth <= 0.0f || canvasHeight <= 0.0f) continue;
            const float aspect = displayWidth * canvasHeight / (displayHeight * canvasWidth);
            imageScale = {{std::min(1.0f, 1.0f / aspect), std::min(1.0f, aspect)}};
        } else if (placement == EcstasyUiPlacement::CoverCanvas) {
            const float aspect = displayWidth * canvasHeight / (displayHeight * canvasWidth);
            imageScale = {{std::max(1.0f, 1.0f / aspect), std::max(1.0f, aspect)}};
        }
        const double maximumDepth = draw.target->format == 0x31 ? 16777215.0 : 65535.0;
        if (!ui && !particle) {
            const auto* projection = draw.clipToScreen.data();
            const std::array<float, 4> key{{projection[10], projection[11], projection[14], projection[15]}};
            const auto& range = depthRangeFor(key, projection, draw.target->format);
            batch.depthRange[0] = range[0];
            batch.depthRange[1] = range[1];
        }
        if (rearSample) {
            const auto& extent = frame.SourceDisplayExtent();
            const auto mirror = ecstasyNativeMirrorScissor(raster.unclipped[0], raster.unclipped[1],
                raster.unclipped[2], raster.unclipped[3], extent[0], extent[1], outputWidth, outputHeight,
                translation[0] * outputWidth, translation[1] * outputHeight);
            const auto origin = destination ? 0 : static_cast<std::int32_t>(options.originX);
            const auto x0 = std::max(batch.scissor[0], mirror.left + origin);
            const auto y0 = std::max(batch.scissor[1], mirror.top);
            const auto x1 = std::min(batch.scissor[0] + batch.scissor[2], mirror.right + origin);
            const auto y1 = std::min(batch.scissor[1] + batch.scissor[3], mirror.bottom);
            batch.scissor[0] = x0;
            batch.scissor[1] = y0;
            batch.scissor[2] = std::max(x0, x1) - x0;
            batch.scissor[3] = std::max(y0, y1) - y0;
        }
        if (batch.scissor[2] <= 0 || batch.scissor[3] <= 0) {
            ++out.statistics.emptyScissor;
            continue;
        }

        const auto mapClip = [&](std::array<float, 4>& result) {
            if (translation[0] != 0.0 || translation[1] != 0.0) {
                result[0] = static_cast<float>(result[0] * raster.clipScale[0] + result[3] * raster.clipOffset[0]);
                result[1] = static_cast<float>(result[1] * raster.clipScale[1] + result[3] * raster.clipOffset[1]);
            }
        };
        const auto position = [&](const float input[3]) {
            std::array<float, 4> result{};
            if (ui) {
                const bool scaled = (draw.rasterState[1] & 0x01000000u) != 0;
                const auto& sourceExtent = frame.SourceDisplayExtent();
                const float width = rearSample ? static_cast<float>(sourceExtent[0]) : scaled ? canvasWidth : displayWidth;
                const float height = rearSample ? static_cast<float>(sourceExtent[1]) : scaled ? canvasHeight : displayHeight;
                float projectedDepth = 0.0f;
                if (layeredUi || rearSample || mirrorOverlay || filter || screenPolygon) {
                    static constexpr float layerDepths[29] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
                        24, 25, 5, 6, 7, 8, 5, 4, 3, 2, 1, 1, 2, 3, 4};
                    float sourceDepth = input[2];
                    if (layeredUi) {
                        const auto layer = convertFloatToInt32(input[2]);
                        Require(layer >= 0 && layer < 29, "Flailer logical depth has no authored layer");
                        const float maximum = draw.target->format == 0x31 ? 16777215.0f : 65535.0f;
                        sourceDepth = layer >= 20 && layer <= 24 ? layerDepths[layer] : maximum - layerDepths[layer];
                    }
                    projectedDepth = static_cast<float>(1.0 - static_cast<double>(sourceDepth) / maximumDepth);
                }
                const float x = filter ? input[0] - static_cast<float>(draw.target->left) : input[0];
                const float y = filter ? input[1] - static_cast<float>(draw.target->top) : input[1];
                result = {(x * 2.0f / width - 1.0f) * imageScale[0], (y * 2.0f / height - 1.0f) * imageScale[1],
                    projectedDepth, 1.0f};
            } else {
                eMulVector3(result.data(), draw.localToClip.data(), input);
                result[2] = (result[2] + result[3]) * 0.5f;  // GS clip Z [-W,W] to [0,W]
            }
            mapClip(result);
            return result;
        };

        generalLap(1);
        if (solidPrimitive) {
            Require(draw.strip != nullptr, "Solid draw has no actual strip");
            const auto& strip = *draw.strip;
            const auto count = strip.positions.size();
            Require(strip.textureCoordinates.size() == count && strip.colors.size() == count,
                "Original strip vertex/color/UV extents differ");
            const bool lit = (draw.drawFlags & 0xc0u) != 0;
            if (lit || reflection)
                Require(draw.lightContext && draw.lightMaterial && strip.normals.size() == count,
                    "Lit strip lacks its source context, material or signed normal payload");
            float scroll[2]{};
            const auto* textureRecord = draw.orderingTexture ? draw.orderingTexture->descriptor->authoredRecord
                : draw.texture                                ? draw.texture->descriptor->authoredRecord
                                                              : nullptr;
            const auto scrollMode = textureRecord && !reflection ? static_cast<std::int8_t>(textureRecord[0x79]) : 0;
            if (scrollMode) scrollFor(textureRecord, scrollMode, scroll);
            const bool needsLighting = lit || reflection;
            // The specular pass (SolidSpecularStrip) is the base strip again with the base's colour
            // and ST (EcstasyDrawCommand capture, VU 0320), so it is resident the same way.
            if (options.residentSolidStrips && (draw.kind == EcstasyDrawKind::SolidStrip || reflection || specular) &&
                !batch.lines && strip.nativeVertexRevision && count <= 48 && strip.nativeTopologyCount == count &&
                strip.nativeTopologyMask == strip.drawDisableMask && (!needsLighting || strip.normals.size() == count)) {
                phase(1110); // resident lighting
                const auto lighting = needsLighting ? sharedLighting(draw) : 0;
                if (lighting >= 0) {
                    phase(1111); // resident transform, residency
                    ResidentStrip resident;
                    resident.lighting = static_cast<std::uint32_t>(lighting);
                    resident.reflection = reflection;
                    resident.reflectionColour = (draw.drawFlags & 4u) != 0;
                    resident.reflectionAlphaScale = targetSample ? 128.0f / 255.0f : 1.0f;
                    const auto indexCount = static_cast<std::uint32_t>(strip.nativeTriangleOrder.size());
                    if (!indexCount) continue;
                    resident.strip = &strip;
                    resident.revision = strip.nativeVertexRevision;
                    resident.command = &draw;
                    resident.alphaScale = draw.alphaScale;
                    resident.scroll = {{scroll[0], scroll[1]}};
                    resident.transform = sharedTransform(draw, raster, translation[0] != 0.0 || translation[1] != 0.0);
                    const auto& residency = strip.residency;
                    if (options.residentGeneration && residency.generation == options.residentGeneration &&
                        residency.revision == strip.nativeVertexRevision && residency.indexCount) {
                        resident.indexOffset = residency.indexOffset;
                        resident.indexCount = residency.indexCount;
                    } else {
                        out.missing.push_back(static_cast<std::uint32_t>(out.residents.size()));
                    }
                    batch.resident = static_cast<std::int32_t>(out.residents.size());
                    batch.firstIndex = 0;
                    batch.indexCount = indexCount;
                    out.residents.push_back(resident);
                    out.statistics.triangles += indexCount / 3;
                    ++out.statistics.residentStrips;
                    out.batches.push_back(batch);
                    continue;
                }
            }
            std::array<std::uint8_t, 48> order{};
            std::array<std::uint8_t, 138> local{};
            std::uint32_t localCount = 0;
            const auto unique = SolidTopology(strip, batch.lines, order, local, localCount);
            const auto firstVertex = static_cast<std::uint32_t>(out.vertices.size());
            // Lit strips: light every used vertex with the strip's prepared products.
            std::array<std::array<float, 4>, 48> litColors;
            phase(1101); // lighting
            if (lit && !reflection)
                EcstasyLitVertexColors(*draw.lightContext, *draw.lightMaterial, draw.drawFlags, unique, order.data(),
                    strip.positions.data(), strip.normals.data(), strip.colors.data(), litColors.data());
            phase(reflection ? 1103 : 1102); // reflection vertices / lit vertex write
            if (reflection) out.statistics.reflectionVertices += unique;
            else if (lit) out.statistics.litVertices += unique;
            for (std::uint32_t ordinal = 0; ordinal < unique; ++ordinal) {
                const auto index = order[ordinal];
                const auto& p = strip.positions[index];
                const float local3[3] = {p[0] + eUnitVector4[0], p[1] + eUnitVector4[1], p[2] + eUnitVector4[2]};
                std::array<float, 4> clip{};
                const float* m = draw.localToClip.data();
                for (int row = 0; row < 4; ++row)
                    clip[row] = m[row] * local3[0] + m[4 + row] * local3[1] + m[8 + row] * local3[2] +
                        m[12 + row] * eUnitVector4[3];
                clip[2] = (clip[2] + clip[3]) * 0.5f;
                mapClip(clip);
                const auto packed = strip.colors[index];
                DrawVertex vertex{};
                std::copy(clip.begin(), clip.end(), vertex.position);
                vertex.uvq[0] = strip.textureCoordinates[index][0] + scroll[0];
                vertex.uvq[1] = strip.textureCoordinates[index][1] + scroll[1];
                vertex.uvq[2] = 1.0f;
                std::array<float, 4> color{{kSixteenths[packed & 31u], kSixteenths[(packed >> 5) & 31u],
                    kSixteenths[(packed >> 10) & 31u], draw.alphaScale}};
                if (reflection) {
                    const auto shaded = EcstasyReflectVertex(*draw.lightContext, *draw.lightMaterial, p.data(),
                        strip.normals[index].data(), packed, draw.drawFlags);
                    vertex.uvq[0] = shaded.uv[0];
                    vertex.uvq[1] = shaded.uv[1];
                    color = shaded.color;
                    if (targetSample) color[3] *= 128.0f / 255.0f;
                } else if (lit) {
                    color = litColors[ordinal];
                    color[3] *= draw.alphaScale;
                }
                std::copy(color.begin(), color.end(), vertex.color);
                append(vertex);
            }
            for (std::uint32_t i = 0; i < localCount; ++i) out.indices.push_back(firstVertex + local[i]);
        } else if (particle && digest) {
            // As the loop below, with every value kept in registers and written once, in
            // place (run 102): a vertex built in memory, tested and copied stalls the PPU on
            // each load of what it has just stored. Builds with digests take this path, the
            // others the loop below; the check (l) compares the two.
            Require(draw.particleGroup != nullptr, "Particle draw lost its contiguous group");
            const auto& group = *draw.particleGroup;
            const std::size_t quads = group.size();
            const std::size_t vertexBase = out.vertices.size(), indexBase = out.indices.size();
            out.vertices.resize(vertexBase + quads * 4);
            out.indices.resize(indexBase + quads * 6);
            DrawVertex* slot = out.vertices.data() + vertexBase;
            std::uint32_t* index = out.indices.data() + indexBase;
            auto firstVertex = static_cast<std::uint32_t>(vertexBase);
            const bool moved = translation[0] != 0.0 || translation[1] != 0.0;
            const double scaleX = raster.clipScale[0], scaleY = raster.clipScale[1];
            const double offsetX = raster.clipOffset[0], offsetY = raster.clipOffset[1];
            const float alphaScale = draw.alphaScale;
            for (const auto& quad : group) {
                const std::uint32_t packedColor = quad.color;
                const float red = kByteFloat[packedColor & 255u] / 128.0f;
                const float green = kByteFloat[(packedColor >> 8) & 255u] / 128.0f;
                const float blue = kByteFloat[(packedColor >> 16) & 255u] / 128.0f;
                const float alpha = kByteFloat[packedColor >> 24] * alphaScale / 128.0f;
                const bool colorFinite = FiniteValue(red) && FiniteValue(green) && FiniteValue(blue) && FiniteValue(alpha);
                const float depth = quad.depth;
                for (std::size_t corner = 0; corner < 4; ++corner) {
                    float x = quad.clipXY[corner][0], y = quad.clipXY[corner][1];
                    if (moved) {
                        x = static_cast<float>(x * scaleX + offsetX);
                        y = static_cast<float>(y * scaleY + offsetY);
                    }
                    const float u = quad.uv[corner][0], v = quad.uv[corner][1];
                    if (!(FiniteValue(x) && FiniteValue(y) && FiniteValue(depth)))
                        throw std::runtime_error("Nonfinite original vertex position");
                    if (!(FiniteValue(u) && FiniteValue(v)))
                        throw std::runtime_error("Nonfinite original texture coordinate");
                    if (!colorFinite) throw std::runtime_error("Nonfinite original vertex color");
                    slot->position[0] = x;
                    slot->position[1] = y;
                    slot->position[2] = depth;
                    slot->position[3] = 1.0f;
                    slot->uvq[0] = u;
                    slot->uvq[1] = v;
                    slot->uvq[2] = 1.0f;
                    slot->color[0] = red;
                    slot->color[1] = green;
                    slot->color[2] = blue;
                    slot->color[3] = alpha;
                    ++slot;
                }
                index[0] = firstVertex;
                index[1] = firstVertex + 1;
                index[2] = firstVertex + 2;
                index[3] = firstVertex + 1;
                index[4] = firstVertex + 3;
                index[5] = firstVertex + 2;
                index += 6;
                firstVertex += 4;
            }
        } else if (particle) {
            Require(draw.particleGroup != nullptr, "Particle draw lost its contiguous group");
            for (const auto& quad : *draw.particleGroup) {
                const auto firstVertex = static_cast<std::uint32_t>(out.vertices.size());
                const auto color = EngineColor(quad.color, draw.alphaScale);
                for (std::size_t corner = 0; corner < 4; ++corner) {
                    std::array<float, 4> point{{quad.clipXY[corner][0], quad.clipXY[corner][1], quad.depth, 1.0f}};
                    if (translation[0] != 0.0 || translation[1] != 0.0) {
                        point[0] = static_cast<float>(point[0] * raster.clipScale[0] + raster.clipOffset[0]);
                        point[1] = static_cast<float>(point[1] * raster.clipScale[1] + raster.clipOffset[1]);
                    }
                    DrawVertex vertex{};
                    std::copy(point.begin(), point.end(), vertex.position);
                    vertex.uvq[0] = quad.uv[corner][0];
                    vertex.uvq[1] = quad.uv[corner][1];
                    vertex.uvq[2] = 1.0f;
                    std::copy(color.begin(), color.end(), vertex.color);
                    append(vertex);
                }
                for (const auto corner : {0u, 1u, 2u, 1u, 3u, 2u}) out.indices.push_back(firstVertex + corner);
            }
        } else if ((draw.kind == EcstasyDrawKind::WorldStrip || draw.kind == EcstasyDrawKind::WorldPolygon) && digest) {
            // A world strip's or polygon's vertices as the two branches below make them
            // (position: eMulVector3, the clip Z remap, mapClip), in registers and written in
            // place, as for the particle quads above.
            const frontend::FlailerPolyVertex* sources;
            std::size_t count;
            const bool polygon = draw.kind == EcstasyDrawKind::WorldPolygon;
            if (polygon) {
                Require(draw.polygon != nullptr, "Polygon draw has no actual polygon");
                sources = draw.polygon->vertices.data();
                count = 4;
            } else {
                Require(draw.worldStrip != nullptr, "World strip has no retained vertices");
                sources = draw.worldStrip->data();
                count = draw.worldStrip->size();
            }
            const std::size_t vertexBase = out.vertices.size(), indexBase = out.indices.size();
            const auto firstVertex = static_cast<std::uint32_t>(vertexBase);
            if (count >= 3) {
                out.vertices.resize(vertexBase + count);
                DrawVertex* slot = out.vertices.data() + vertexBase;
                const float* m = draw.localToClip.data();
                const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
                const float m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11], m12 = m[12], m13 = m[13], m14 = m[14],
                            m15 = m[15];
                const float unitX = eUnitVector4[0], unitY = eUnitVector4[1], unitZ = eUnitVector4[2],
                            unitW = eUnitVector4[3];
                const bool moved = translation[0] != 0.0 || translation[1] != 0.0;
                const double scaleX = raster.clipScale[0], scaleY = raster.clipScale[1];
                const double offsetX = raster.clipOffset[0], offsetY = raster.clipOffset[1];
                const float alphaScale = draw.alphaScale;
                for (std::size_t at = 0; at < count; ++at) {
                    const auto& source = sources[at];
                    const std::uint32_t packedColor = source.color;
                    const float red = kByteFloat[packedColor & 255u] / 128.0f;
                    const float green = kByteFloat[(packedColor >> 8) & 255u] / 128.0f;
                    const float blue = kByteFloat[(packedColor >> 16) & 255u] / 128.0f;
                    float alpha = kByteFloat[packedColor >> 24] * alphaScale / 128.0f;
                    if (targetSample) alpha *= 128.0f / 255.0f;
                    const float px = unitX + source.position[0], py = unitY + source.position[1],
                                pz = unitZ + source.position[2], pw = unitW;
                    float x = ((m0 * px + m4 * py) + m8 * pz) + m12 * pw;
                    float y = ((m1 * px + m5 * py) + m9 * pz) + m13 * pw;
                    float z = ((m2 * px + m6 * py) + m10 * pz) + m14 * pw;
                    const float w = ((m3 * px + m7 * py) + m11 * pz) + m15 * pw;
                    z = (z + w) * 0.5f; // GS clip Z [-W,W] to [0,W]
                    if (moved) {
                        x = static_cast<float>(x * scaleX + w * offsetX);
                        y = static_cast<float>(y * scaleY + w * offsetY);
                    }
                    const float u = source.textureCoordinate[0], v = source.textureCoordinate[1],
                                q = source.textureCoordinate[2];
                    if (!(FiniteValue(x) && FiniteValue(y) && FiniteValue(z) && FiniteValue(w)))
                        throw std::runtime_error("Nonfinite original vertex position");
                    if (!(FiniteValue(u) && FiniteValue(v) && FiniteValue(q)))
                        throw std::runtime_error("Nonfinite original texture coordinate");
                    if (!(FiniteValue(red) && FiniteValue(green) && FiniteValue(blue) && FiniteValue(alpha)))
                        throw std::runtime_error("Nonfinite original vertex color");
                    slot->position[0] = x;
                    slot->position[1] = y;
                    slot->position[2] = z;
                    slot->position[3] = w;
                    slot->uvq[0] = u;
                    slot->uvq[1] = v;
                    slot->uvq[2] = q;
                    slot->color[0] = red;
                    slot->color[1] = green;
                    slot->color[2] = blue;
                    slot->color[3] = alpha;
                    ++slot;
                }
            }
            if (polygon) {
                // Perimeter vertices 0,1,2,3 as triangles 0,1,3 and 1,2,3.
                out.indices.resize(indexBase + 6);
                std::uint32_t* index = out.indices.data() + indexBase;
                index[0] = firstVertex;
                index[1] = firstVertex + 1;
                index[2] = firstVertex + 3;
                index[3] = firstVertex + 1;
                index[4] = firstVertex + 2;
                index[5] = firstVertex + 3;
            } else if (count >= 3) {
                out.indices.resize(indexBase + (count - 2) * 3);
                std::uint32_t* index = out.indices.data() + indexBase;
                for (std::size_t triangle = 2; triangle < count; ++triangle) {
                    index[0] = firstVertex + static_cast<std::uint32_t>(triangle - 2 + (triangle & 1u));
                    index[1] = firstVertex + static_cast<std::uint32_t>(triangle - 1 - (triangle & 1u));
                    index[2] = firstVertex + static_cast<std::uint32_t>(triangle);
                    index += 3;
                }
            }
        } else if (draw.kind == EcstasyDrawKind::FlailerPolygon && digest) {
            // A UI polygon's vertices as the last branch below makes them (position: the ui
            // branch of `position`, then mapClip), in registers and written in place.
            Require(draw.polygon != nullptr, "Polygon draw has no actual polygon");
            const auto& polygon = *draw.polygon;
            const auto& glyphCell = polygon.glyphSamplingBounds;
            const float cell0 = glyphCell[0], cell1 = glyphCell[1], cell2 = glyphCell[2], cell3 = glyphCell[3];
            const bool glyphBounds = cell2 > 0.0f && cell3 > 0.0f && cell2 >= cell0 && cell3 >= cell1;
            const bool scaled = (draw.rasterState[1] & 0x01000000u) != 0;
            const float width = scaled ? canvasWidth : displayWidth;
            const float height = scaled ? canvasHeight : displayHeight;
            const float imageScaleX = imageScale[0], imageScaleY = imageScale[1];
            const float maximum = draw.target->format == 0x31 ? 16777215.0f : 65535.0f;
            const bool moved = translation[0] != 0.0 || translation[1] != 0.0;
            const double scaleX = raster.clipScale[0], scaleY = raster.clipScale[1];
            const double offsetX = raster.clipOffset[0], offsetY = raster.clipOffset[1];
            const float alphaScale = draw.alphaScale;
            static constexpr float layerDepths[29] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
                24, 25, 5, 6, 7, 8, 5, 4, 3, 2, 1, 1, 2, 3, 4};
            const std::size_t vertexBase = out.vertices.size(), indexBase = out.indices.size();
            const auto firstVertex = static_cast<std::uint32_t>(vertexBase);
            out.vertices.resize(vertexBase + 4);
            DrawVertex* slot = out.vertices.data() + vertexBase;
            for (std::size_t at = 0; at < 4; ++at) {
                const auto& source = polygon.vertices[at];
                const std::uint32_t packedColor = source.color;
                const float red = kByteFloat[packedColor & 255u] / 128.0f;
                const float green = kByteFloat[(packedColor >> 8) & 255u] / 128.0f;
                const float blue = kByteFloat[(packedColor >> 16) & 255u] / 128.0f;
                float alpha = kByteFloat[packedColor >> 24] * alphaScale / 128.0f;
                if (targetSample) alpha *= 128.0f / 255.0f;
                float projectedDepth = 0.0f;
                if (layeredUi) {
                    const auto layer = convertFloatToInt32(source.position[2]);
                    Require(layer >= 0 && layer < 29, "Flailer logical depth has no authored layer");
                    const float sourceDepth = layer >= 20 && layer <= 24 ? layerDepths[layer] : maximum - layerDepths[layer];
                    projectedDepth = static_cast<float>(1.0 - static_cast<double>(sourceDepth) / maximumDepth);
                }
                float x = (source.position[0] * 2.0f / width - 1.0f) * imageScaleX;
                float y = (source.position[1] * 2.0f / height - 1.0f) * imageScaleY;
                const float w = 1.0f;
                if (moved) {
                    x = static_cast<float>(x * scaleX + w * offsetX);
                    y = static_cast<float>(y * scaleY + w * offsetY);
                }
                float u = source.textureCoordinate[0], v = source.textureCoordinate[1];
                const float q = source.textureCoordinate[2];
                if (glyphBounds && q != 0.0f) {
                    u = std::clamp(u / q, cell0, cell2) * q;
                    v = std::clamp(v / q, cell1, cell3) * q;
                }
                if (!(FiniteValue(x) && FiniteValue(y) && FiniteValue(projectedDepth)))
                    throw std::runtime_error("Nonfinite original vertex position");
                if (!(FiniteValue(u) && FiniteValue(v) && FiniteValue(q)))
                    throw std::runtime_error("Nonfinite original texture coordinate");
                if (!(FiniteValue(red) && FiniteValue(green) && FiniteValue(blue) && FiniteValue(alpha)))
                    throw std::runtime_error("Nonfinite original vertex color");
                slot->position[0] = x;
                slot->position[1] = y;
                slot->position[2] = projectedDepth;
                slot->position[3] = w;
                slot->uvq[0] = u;
                slot->uvq[1] = v;
                slot->uvq[2] = q;
                slot->color[0] = red;
                slot->color[1] = green;
                slot->color[2] = blue;
                slot->color[3] = alpha;
                ++slot;
            }
            out.indices.resize(indexBase + 6);
            std::uint32_t* index = out.indices.data() + indexBase;
            index[0] = firstVertex;
            index[1] = firstVertex + 1;
            index[2] = firstVertex + 3;
            index[3] = firstVertex + 1;
            index[4] = firstVertex + 2;
            index[5] = firstVertex + 3;
        } else if (draw.kind == EcstasyDrawKind::WorldStrip || remap) {
            phase(1104); // world strips
            Require(draw.worldStrip != nullptr, "World strip has no retained vertices");
            const auto& strip = *draw.worldStrip;
            const auto firstVertex = static_cast<std::uint32_t>(out.vertices.size());
            if (strip.size() >= 3)
                for (const auto& source : strip) {
                    auto color = EngineColor(source.color, draw.alphaScale);
                    if (targetSample) color[3] *= 128.0f / 255.0f;
                    const auto projected = position(source.position.data());
                    DrawVertex vertex{};
                    std::copy(projected.begin(), projected.end(), vertex.position);
                    std::copy(source.textureCoordinate.begin(), source.textureCoordinate.end(), vertex.uvq);
                    std::copy(color.begin(), color.end(), vertex.color);
                    append(vertex);
                }
            for (std::size_t triangle = 2; triangle < strip.size(); ++triangle) {
                const std::size_t corners[] = {triangle - 2 + (triangle & 1u), triangle - 1 - (triangle & 1u), triangle};
                for (auto index : corners) out.indices.push_back(firstVertex + static_cast<std::uint32_t>(index));
            }
        } else {
            Require(draw.polygon != nullptr, "Polygon draw has no actual polygon");
            const auto& glyphCell = draw.polygon->glyphSamplingBounds;
            const bool glyphBounds = draw.kind == EcstasyDrawKind::FlailerPolygon && glyphCell[2] > 0.0f &&
                glyphCell[3] > 0.0f && glyphCell[2] >= glyphCell[0] && glyphCell[3] >= glyphCell[1];
            // Perimeter vertices 0,1,2,3 as triangles 0,1,3 and 1,2,3.
            const std::uint32_t firstVertex = static_cast<std::uint32_t>(out.vertices.size());
            for (std::size_t index = 0; index < 4; ++index) {
                const auto& source = draw.polygon->vertices[index];
                auto color = EngineColor(source.color, draw.alphaScale);
                if (targetSample) color[3] *= 128.0f / 255.0f;
                const auto projected = position(source.position.data());
                auto uv = source.textureCoordinate;
                if (rearSample) uv[0] = ecstasyNativeMirrorMaskedSampleU(uv[0]);
                if (glyphBounds && uv[2] != 0.0f) {
                    // Font glyphs: the authored coordinates reach the GS raster endpoint,
                    // one texel past the glyph. Filtered at a higher resolution, the edges
                    // then sample the neighbouring atlas cell and draw dark vertical lines
                    // between letters. The PC shader clamps each sample to the glyph's
                    // cell; glyphs are axis-aligned quads, so clamping the corners keeps
                    // every sample inside it too.
                    const auto& cell = draw.polygon->glyphSamplingBounds;
                    uv[0] = std::clamp(uv[0] / uv[2], cell[0], cell[2]) * uv[2];
                    uv[1] = std::clamp(uv[1] / uv[2], cell[1], cell[3]) * uv[2];
                }
                if (filter && draw.sampledPreviousFrame && destination == 0) {
                    uv[0] = (batch.viewport[0] + (projected[0] + 1.0f) * 0.5f * batch.viewport[2]) / outputWidth;
                    uv[1] = (batch.viewport[1] + (projected[1] + 1.0f) * 0.5f * batch.viewport[3]) / outputHeight;
                }
                DrawVertex vertex{};
                std::copy(projected.begin(), projected.end(), vertex.position);
                std::copy(uv.begin(), uv.end(), vertex.uvq);
                std::copy(color.begin(), color.end(), vertex.color);
                append(vertex);
            }
            for (const auto corner : {0u, 1u, 3u, 1u, 2u, 3u}) out.indices.push_back(firstVertex + corner);
        }

        generalLap(2);
        batch.indexCount = static_cast<std::uint32_t>(out.indices.size()) - batch.firstIndex;
        if (!batch.indexCount) continue;
        out.statistics.triangles += batch.lines ? 0 : batch.indexCount / 3;
        if (!out.batches.empty() && out.batches.back().SameState(batch) &&
            out.batches.back().firstIndex + out.batches.back().indexCount == batch.firstIndex) {
            out.batches.back().indexCount += batch.indexCount;
        } else {
            out.batches.push_back(batch);
        }
    }
    lap(generalPending ? 5 : 4);
    HP2_COUNT(hp2::kCountDigestCommands, digestCommands);
    HP2_COUNT(hp2::kCountDigestWaits, digestWaits);
    if (digestTiming)
        for (int part = 0; part < 6; ++part) HP2_COUNT(hp2::kCountDigestTicksState + part, digestTicks[part]);
    if (digestTiming) {
        HP2_COUNT(hp2::kCountDigestTicksWait, digestWaitTicks);
        for (int group = 0; group < 6; ++group) HP2_COUNT(hp2::kCountDigestTicksUi + group, generalTicks[group]);
        for (int part = 0; part < 3; ++part) HP2_COUNT(hp2::kCountDigestGeneralState + part, generalParts[part]);
    }
    (void)generalTicks;
    (void)generalParts;
    (void)generalMark;
    (void)digestTicks;
    (void)digestWaitTicks;
    (void)digestCommands;
    (void)digestWaits;
}

namespace {
// Rough cost of one command for splitting a frame between two threads: lit model
// strips dominate, everything else is a few vertices.
std::size_t CommandCost(const EcstasyDrawCommand& draw) noexcept
{
    if (draw.strip) return 8 + draw.strip->positions.size() * 4;
    if (draw.worldStrip) return 4 + draw.worldStrip->size();
    if (draw.particleGroup) return 4 + draw.particleGroup->size() * 4;
    return 4;
}
} // namespace

DrawListBuilder::~DrawListBuilder()
{
    if (worker_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        worker_.join();
    }
}

void DrawListBuilder::WorkerLoop()
{
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        hp2::NativeSceneWait(wake_, lock, [this] { return stop_ || job_.pending; });
        if (stop_) return;
        const auto job = job_;
        lock.unlock();
        std::exception_ptr failure;
        const auto started = std::chrono::steady_clock::now();
        try {
            BuildRange(*job.frame, *job.options, job.begin, job.end, second_);
        } catch (...) {
            failure = std::current_exception();
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        lock.lock();
        workerSeconds_ = seconds;
        job_.pending = false;
        workerFailure_ = failure;
        done_.notify_all();
    }
}

namespace {
bool SameBatch(const DrawBatch& a, const DrawBatch& b) noexcept
{
    return a.target == b.target && a.sampledTarget == b.sampledTarget && a.sampledPreviousFrame == b.sampledPreviousFrame &&
        a.texture == b.texture && a.blend == b.blend && std::memcmp(&a.blendConstant, &b.blendConstant, 4) == 0 &&
        a.textureFunction == b.textureFunction && a.alphaTest == b.alphaTest && a.minification == b.minification &&
        std::memcmp(&a.lodScale, &b.lodScale, 4) == 0 && std::memcmp(&a.lodK, &b.lodK, 4) == 0 &&
        std::memcmp(&a.textureQScale, &b.textureQScale, 4) == 0 && a.depthTest == b.depthTest &&
        a.depthWrite == b.depthWrite && a.untextured == b.untextured &&
        a.showcaseEnvironmentBlend == b.showcaseEnvironmentBlend && a.clampTopLeft == b.clampTopLeft &&
        a.lines == b.lines && a.particle == b.particle && a.overlay == b.overlay && a.sourceKind == b.sourceKind &&
        a.depthPalette == b.depthPalette && std::memcmp(&a.depthScale, &b.depthScale, 4) == 0 &&
        std::memcmp(a.viewport, b.viewport, sizeof(a.viewport)) == 0 &&
        std::memcmp(a.depthRange, b.depthRange, sizeof(a.depthRange)) == 0 &&
        std::memcmp(a.scissor, b.scissor, sizeof(a.scissor)) == 0 && a.firstIndex == b.firstIndex &&
        a.indexCount == b.indexCount && a.resident == b.resident;
}

bool SameResident(const ResidentStrip& a, const ResidentStrip& b) noexcept
{
    return a.strip == b.strip && a.revision == b.revision && a.command == b.command && a.transform == b.transform &&
        a.lighting == b.lighting && a.indexOffset == b.indexOffset && a.indexCount == b.indexCount &&
        std::memcmp(&a.alphaScale, &b.alphaScale, 4) == 0 &&
        std::memcmp(a.scroll.data(), b.scroll.data(), sizeof(a.scroll)) == 0 && a.reflection == b.reflection &&
        a.reflectionColour == b.reflectionColour &&
        std::memcmp(&a.reflectionAlphaScale, &b.reflectionAlphaScale, 4) == 0;
}
} // namespace

void DrawListBuilder::Build(const EcstasyFrame& frame, const DrawListOptions& options)
{
    HP2_PROFILE(hp2::kProfileDrawList);
    const auto& commands = frame.Commands();
    const auto& order = frame.DrawOrder();
    Require(order.empty() || order.size() == commands.size(), "Draw order does not cover the frame's commands");
    if (chunks_) {
        BuildChunks(frame, options);
        return;
    }
    const auto none = ~static_cast<std::size_t>(0);
    const bool digests = !hp2::TestActive(hp2::kTestNoDrawDigest);
    if (!digests || !hp2::TestActive(hp2::kTestDrawDigestCheck)) {
        BuildParts(frame, options, digests, none);
        return;
    }
    // Check: the list built with the host's digests, then the same split built from the
    // commands alone, which is the result; any difference between the two is counted.
    const std::size_t split = BuildParts(frame, options, true, none);
    if (!digestUsed_) return;
    const auto batches = batches_;
    const auto residents = residents_;
    const auto transforms = transforms_;
    const auto lightings = lightings_;
    const auto missing = missing_;
    const auto palettes = palettes_;
    const auto statistics = statistics_;
    std::vector<DrawVertex> vertices(VertexCount());
    std::vector<std::uint32_t> indices(IndexCount());
    CopyVertices(vertices.data());
    CopyIndices(indices.data());
    BuildParts(frame, options, false, split);
    // where: the first difference found (100 x the place + the batch's command kind where known).
    int where = 0;
    const auto differs = [&](int place) {
        if (!where) where = place;
    };
    {
        // The first batch that differs: 10000 + 100 x the digest list's kind + the other's, and
        // which of its fields do (1 texture, 2 firstIndex, 4 indexCount, 8 viewport or scissor,
        // 16 depth range, 32 blend, 64 resident, 128 anything else).
        const std::size_t common = std::min(batches.size(), batches_.size());
        for (std::size_t index = 0; index < common; ++index) {
            const auto& a = batches[index];
            const auto& b = batches_[index];
            if (SameBatch(a, b)) continue;
            differs(10000 + a.sourceKind * 100 + b.sourceKind);
            int fields = 0;
            if (a.texture != b.texture) fields |= 1;
            if (a.firstIndex != b.firstIndex) fields |= 2;
            if (a.indexCount != b.indexCount) fields |= 4;
            if (std::memcmp(a.viewport, b.viewport, sizeof(a.viewport)) != 0 ||
                std::memcmp(a.scissor, b.scissor, sizeof(a.scissor)) != 0)
                fields |= 8;
            if (std::memcmp(a.depthRange, b.depthRange, sizeof(a.depthRange)) != 0) fields |= 16;
            if (a.blend != b.blend || std::memcmp(&a.blendConstant, &b.blendConstant, 4) != 0) fields |= 32;
            if (a.resident != b.resident) fields |= 64;
            if (!fields) fields = 128;
            HP2_COUNT(hp2::kCountDigestMismatchFields, fields);
            HP2_COUNT(hp2::kCountDigestMismatchIndex, index);
            HP2_COUNT(hp2::kCountDigestMismatchA, a.indexCount);
            HP2_COUNT(hp2::kCountDigestMismatchB, b.indexCount);
            // The next batches' kinds: digest list's two, the other's two.
            HP2_COUNT(hp2::kCountDigestMismatchNext,
                (index + 1 < batches.size() ? batches[index + 1].sourceKind : 99) * 1000000 +
                (index + 2 < batches.size() ? batches[index + 2].sourceKind : 99) * 10000 +
                (index + 1 < batches_.size() ? batches_[index + 1].sourceKind : 99) * 100 +
                (index + 2 < batches_.size() ? batches_[index + 2].sourceKind : 99));
            break;
        }
    }
    if (batches.size() != batches_.size()) differs(100);
    if (residents.size() != residents_.size()) differs(200);
    if (transforms.size() != transforms_.size()) differs(300);
    if (lightings.size() != lightings_.size()) differs(400);
    if (missing != missing_ || palettes != palettes_) differs(500);
    if (std::memcmp(&statistics, &statistics_, sizeof(statistics)) != 0) differs(600);
    if (vertices.size() != VertexCount()) differs(700);
    if (indices.size() != IndexCount()) differs(800);
    for (std::size_t index = 0; !where && index < batches.size(); ++index)
        if (!SameBatch(batches[index], batches_[index])) differs(900 + batches_[index].sourceKind);
    for (std::size_t index = 0; !where && index < residents.size(); ++index)
        if (!SameResident(residents[index], residents_[index])) differs(1000);
    if (!where && !transforms.empty() &&
        std::memcmp(transforms.data(), transforms_.data(), transforms.size() * sizeof(ResidentTransform)) != 0)
        differs(1100);
    if (!where && !lightings.empty() &&
        std::memcmp(lightings.data(), lightings_.data(), lightings.size() * sizeof(EcstasyGpuLighting)) != 0)
        differs(1200);
    if (!where) {
        std::vector<DrawVertex> vertices2(VertexCount());
        std::vector<std::uint32_t> indices2(IndexCount());
        CopyVertices(vertices2.data());
        CopyIndices(indices2.data());
        if (indices != indices2) differs(1300);
        for (std::size_t index = 0; !where && index < vertices.size(); ++index)
            if (std::memcmp(&vertices[index], &vertices2[index], sizeof(DrawVertex)) != 0) {
                // The batch that draws this vertex.
                int kind = 99;
                for (const auto& batch : batches_) {
                    if (batch.resident >= 0) continue;
                    for (std::uint32_t at = batch.firstIndex; at < batch.firstIndex + batch.indexCount; ++at)
                        if (indices2[at] == index) kind = batch.sourceKind;
                    if (kind != 99) break;
                }
                differs(1400 + kind);
            }
    }
    if (where) {
        HP2_COUNT(hp2::kCountDigestMismatches, 1);
        HP2_COUNT(hp2::kCountDigestMismatchWhere, where);
        // Sizes, digest list minus the other, + 100000.
        HP2_COUNT(hp2::kCountDigestMismatchBatches, 100000 + batches.size() - batches_.size());
        HP2_COUNT(hp2::kCountDigestMismatchVertices, 100000 + vertices.size() - VertexCount());
        HP2_COUNT(hp2::kCountDigestMismatchResidents, 100000 + residents.size() - residents_.size());
        HP2_COUNT(hp2::kCountDigestMismatchEmpty, 100000 + statistics.emptyScissor - statistics_.emptyScissor);
        HP2_COUNT(hp2::kCountDigestMismatchTriangles, 100000 + statistics.triangles - statistics_.triangles);
        HP2_COUNT(hp2::kCountDigestMismatchTargets, 100000 + statistics.skippedTargets - statistics_.skippedTargets);
    }
    (void)where;
}

// The chunks are claimed one by one from the job pool: a worker without a core while the game
// thread simulates takes some as soon as that thread waits for this frame's retirement.
void DrawListBuilder::BuildChunks(const EcstasyFrame& frame, const DrawListOptions& options)
{
    digestActive_ = false;
    const auto count = frame.Commands().size();
    const std::size_t used = count < 64 ? 1 : chunks_;
    if (parts_.size() < chunks_) parts_.resize(chunks_);
    usedParts_ = used;
    RunNativeSceneJobs(used, [&](std::size_t part) {
        BuildRange(frame, options, count * part / used, count * (part + 1) / used, parts_[part]);
    }, 2, 3);
    statistics_ = {};
    palettes_.clear();
    for (std::size_t index = 0; index < used; ++index) {
        const auto& part = parts_[index];
        AddStatistics(part.statistics);
        statistics_.batches += static_cast<std::uint32_t>(part.batches.size());
        statistics_.residentTransforms += static_cast<std::uint32_t>(part.transforms.size());
        statistics_.residentLightings += static_cast<std::uint32_t>(part.lightings.size());
        for (const auto* palette : part.palettes)
            if (std::find(palettes_.begin(), palettes_.end(), palette) == palettes_.end()) palettes_.push_back(palette);
    }
}

std::size_t DrawListBuilder::BuildParts(const EcstasyFrame& frame, const DrawListOptions& options, bool digests,
    std::size_t fixedSplit)
{
    const auto& commands = frame.Commands();
    const auto& order = frame.DrawOrder();
    const auto none = ~static_cast<std::size_t>(0);
    digestActive_ = false;
    digestUsed_ = false;
    digestFailed_.store(false, std::memory_order_relaxed);
    if (!parallel_ || commands.size() < 64) {
        BuildRange(frame, options, 0, commands.size(), first_);
        Merge(false);
        return none;
    }
    // The worker builds the second part. Split by command count: estimating each command's
    // cost read every strip once more (1-2 ms a frame on the PPU, all of it waited for), and
    // the rebalancing below moves the share to where both parts take equally long anyway.
    std::size_t split = 0;
    if (fixedSplit != none) {
        split = std::min(commands.size(), fixedSplit);
    } else if (options.legacyBuild) { // where half of the estimated work is done
        std::size_t total = 0, running = 0;
        for (const auto& draw : commands) total += CommandCost(draw);
        const auto target = static_cast<std::size_t>(static_cast<double>(total) * share_);
        while (split < commands.size() && running < target) {
            running += CommandCost(commands[order.empty() ? split : order[split]]);
            ++split;
        }
    } else {
        split = std::min(commands.size(), static_cast<std::size_t>(static_cast<double>(commands.size()) * share_));
    }
    // The host gathers the commands' digests beside both threads (draw_digest.h); it reads
    // the commands until it is ended, which every way out of this function does.
    struct DigestEnd {
        bool active{};
        void End() noexcept
        {
            if (!active) return;
            active = false;
            if (const auto end = drawDigestEnd.load(std::memory_order_relaxed)) end();
        }
        ~DigestEnd() { End(); }
    } digestEnd;
    if (digests && !options.legacyBuild && options.residentSolidStrips) {
        if (const auto begin = drawDigestBegin.load(std::memory_order_relaxed)) {
            digestActive_ = begin(commands.data(), order.empty() ? nullptr : order.data(), commands.size(), split, digest_);
            digestEnd.active = digestActive_;
            digestUsed_ = digestActive_;
        }
    }
    if (!worker_.joinable()) worker_ = std::thread([this] { WorkerLoop(); });
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job_ = {&frame, &options, split, commands.size(), true};
        workerFailure_ = nullptr;
    }
    wake_.notify_all();
    std::exception_ptr failure;
    const auto started = std::chrono::steady_clock::now();
    try {
        BuildRange(frame, options, 0, split, first_);
    } catch (...) {
        failure = std::current_exception();
    }
    const double mainSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    HP2_RENDER_DETAIL(1107); // waiting for the worker's half
    {
        HP2_PROFILE(hp2::kProfileDrawListWait);
        std::unique_lock<std::mutex> lock(mutex_);
        hp2::NativeSceneWait(done_, lock, [this] { return !job_.pending; });
        if (!failure) failure = workerFailure_;
    }
    {
        HP2_PROFILE(hp2::kProfileDrawListDigest);
        digestEnd.End();
    }
    digestActive_ = false;
    if (failure) std::rethrow_exception(failure);
    // Rebalance: the share at which both halves would have taken equally long at this
    // frame's measured speeds, approached halfway and kept within 20..80%.
    if (fixedSplit == none && mainSeconds > 0.0 && workerSeconds_ > 0.0 && share_ > 0.0 && share_ < 1.0) {
        const double mainRate = share_ / mainSeconds, workerRate = (1.0 - share_) / workerSeconds_;
        const double balanced = mainRate / (mainRate + workerRate);
        share_ = std::clamp(0.5 * share_ + 0.5 * balanced, 0.2, 0.8);
    }
    HP2_RENDER_DETAIL(1108); // merge
    {
        HP2_PROFILE(hp2::kProfileDrawListMerge);
        Merge(true);
    }
    return split;
}

void DrawListBuilder::AddStatistics(const DrawListStatistics& more)
{
    statistics_.commands += more.commands;
    statistics_.triangles += more.triangles;
    statistics_.skippedPasses += more.skippedPasses;
    statistics_.skippedTargets += more.skippedTargets;
    statistics_.emptyScissor += more.emptyScissor;
    statistics_.residentStrips += more.residentStrips;
    statistics_.litVertices += more.litVertices;
    statistics_.reflectionVertices += more.reflectionVertices;
}

// Appends one part's output to the merged list, its references moved past what is there.
void DrawListBuilder::AppendPart(const Output& part)
{
    const auto vertexBase = static_cast<std::uint32_t>(Head().vertices.size());
    const auto indexBase = static_cast<std::uint32_t>(Head().indices.size());
    if (!split_) { // separate parts stay in their own arrays
        vertices_.insert(vertices_.end(), part.vertices.begin(), part.vertices.end());
        indices_.reserve(indices_.size() + part.indices.size());
        for (const auto index : part.indices) indices_.push_back(index + vertexBase);
    }
    const auto residentBase = static_cast<std::int32_t>(residents_.size());
    const auto transformBase = static_cast<std::uint32_t>(transforms_.size());
    const auto lightingBase = static_cast<std::uint32_t>(lightings_.size());
    transforms_.insert(transforms_.end(), part.transforms.begin(), part.transforms.end());
    lightings_.insert(lightings_.end(), part.lightings.begin(), part.lightings.end());
    residents_.reserve(residents_.size() + part.residents.size());
    for (const auto& source : part.residents) {
        if (&source + 4 < part.residents.data() + part.residents.size()) PrefetchLines(&source + 4, sizeof(ResidentStrip));
        auto resident = source;
        resident.transform += transformBase;
        resident.lighting += lightingBase;
        residents_.push_back(resident);
    }
    for (const auto index : part.missing) missing_.push_back(index + static_cast<std::uint32_t>(residentBase));
    for (const auto* palette : part.palettes)
        if (std::find(palettes_.begin(), palettes_.end(), palette) == palettes_.end()) palettes_.push_back(palette);
    batches_.reserve(batches_.size() + part.batches.size());
    for (const auto& source : part.batches) {
        if (&source + 4 < part.batches.data() + part.batches.size()) PrefetchLines(&source + 4, sizeof(DrawBatch));
        auto batch = source;
        if (batch.resident >= 0) {
            batch.resident += residentBase;
            batches_.push_back(batch);
            continue;
        }
        batch.firstIndex += indexBase;
        if (!batches_.empty() && batches_.back().SameState(batch) &&
            batches_.back().firstIndex + batches_.back().indexCount == batch.firstIndex)
            batches_.back().indexCount += batch.indexCount;
        else
            batches_.push_back(batch);
    }
    AddStatistics(part.statistics);
}

void DrawListBuilder::Merge(bool withSecond)
{
    // The first range's output becomes the result; the second is appended with its
    // vertex and index references moved past the first, and joined at the seam when the
    // two neighbouring batches share state, exactly as a single pass would have done.
    if (!separateParts_) { // separate parts are read in place from first_
        vertices_.swap(first_.vertices);
        indices_.swap(first_.indices);
    }
    batches_.swap(first_.batches);
    residents_.swap(first_.residents);
    transforms_.swap(first_.transforms);
    lightings_.swap(first_.lightings);
    missing_.swap(first_.missing);
    palettes_.swap(first_.palettes);
    statistics_ = first_.statistics;
    split_ = withSecond && separateParts_;
    if (!withSecond) {
        // Nothing of an earlier frame may be read through the accessors.
        second_.vertices.clear();
        second_.indices.clear();
    }
    if (withSecond) AppendPart(second_);
    statistics_.batches = static_cast<std::uint32_t>(batches_.size());
    statistics_.residentTransforms = static_cast<std::uint32_t>(transforms_.size());
    statistics_.residentLightings = static_cast<std::uint32_t>(lightings_.size());
    // Give back storage a busy scene grew (a race needs several times the menus' vertices),
    // so it does not stay allocated for the rest of the session. The margin keeps ordinary
    // frame-to-frame changes from reallocating.
    const auto trim = [](auto& values) {
        using Value = typename std::decay_t<decltype(values)>::value_type;
        if (values.capacity() * sizeof(Value) >= (1u << 20) && values.capacity() > values.size() * 4) values.shrink_to_fit();
    };
    const auto trimPart = [&](Output& part) {
        trim(part.vertices);
        trim(part.indices);
        trim(part.batches);
        trim(part.residents);
        trim(part.transforms);
        trim(part.lightings);
    };
    trimPart(first_);
    trimPart(second_);
    trim(vertices_);
    trim(indices_);
    trim(batches_);
    trim(residents_);
    trim(transforms_);
    trim(lightings_);
}

void DrawListBuilder::CopyVertices(void* destination) const noexcept
{
    auto* out = static_cast<std::uint8_t*>(destination);
    const auto& head = Head();
    std::memcpy(out, head.vertices.data(), head.vertices.size() * sizeof(DrawVertex));
    if (split_)
        std::memcpy(out + head.vertices.size() * sizeof(DrawVertex), second_.vertices.data(),
            second_.vertices.size() * sizeof(DrawVertex));
}

void DrawListBuilder::CopyIndices(std::uint32_t* destination) const noexcept
{
    std::memcpy(destination, Head().indices.data(), Head().indices.size() * sizeof(std::uint32_t));
    if (!split_) return;
    const auto base = static_cast<std::uint32_t>(Head().vertices.size());
    auto* out = destination + Head().indices.size();
    for (const auto index : second_.indices) *out++ = index + base;
}

} // namespace render
} // namespace hp2
