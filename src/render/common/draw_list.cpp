// API-neutral draw list for console renderers. See draw_list.hpp.
// The rules mirror EcstasyVulkanDevice::Storage::Gather in src/ecstasy/ecstasye.cpp;
// comments there explain the PS2 sources of each rule.
#include "src/render/common/draw_list.hpp"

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
#include <exception>

namespace hp2 {
namespace render {

namespace {

// Brings one command's cache lines in ahead of use (128-byte steps: the PPU's line size;
// other CPUs' adjacent-line prefetch fills the rest).
inline void PrefetchCommand(const EcstasyDrawCommand& draw) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    const auto* bytes = reinterpret_cast<const char*>(&draw);
    for (std::size_t offset = 0; offset < sizeof(EcstasyDrawCommand); offset += 128) __builtin_prefetch(bytes + offset);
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
    return raster;
}

// c / 16 for a 5-bit colour channel, read from a table: on the PS3's PPU an integer to
// float conversion goes through memory and stalls (load-hit-store).
constexpr float kSixteenths[32] = {0 / 16.0f, 1 / 16.0f, 2 / 16.0f, 3 / 16.0f, 4 / 16.0f, 5 / 16.0f, 6 / 16.0f,
    7 / 16.0f, 8 / 16.0f, 9 / 16.0f, 10 / 16.0f, 11 / 16.0f, 12 / 16.0f, 13 / 16.0f, 14 / 16.0f, 15 / 16.0f,
    16 / 16.0f, 17 / 16.0f, 18 / 16.0f, 19 / 16.0f, 20 / 16.0f, 21 / 16.0f, 22 / 16.0f, 23 / 16.0f, 24 / 16.0f,
    25 / 16.0f, 26 / 16.0f, 27 / 16.0f, 28 / 16.0f, 29 / 16.0f, 30 / 16.0f, 31 / 16.0f};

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
        lines == o.lines && depthPalette == o.depthPalette && depthScale == o.depthScale &&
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
    const auto sharedLighting = [&](const EcstasyDrawCommand& draw) -> std::int32_t {
        const auto* context = draw.lightContext.get();
        const auto key = static_cast<std::uint32_t>((reinterpret_cast<std::uintptr_t>(context) >> 4) ^
                             (reinterpret_cast<std::uintptr_t>(draw.lightMaterial) >> 2)) ^
            (draw.drawFlags << 7);
        auto& slot = lightingSlots[(key * 0x9e3779b1u) >> 26];
        if (!options.unsharedResidentState && slot.context == context && slot.material == draw.lightMaterial &&
            slot.flags == draw.drawFlags)
            return slot.index;
        EcstasyGpuLighting lighting;
        std::int32_t index = -1;
        if (EcstasyPrepareGpuLighting(*context, draw.lightMaterial, draw.drawFlags, lighting)) {
            index = static_cast<std::int32_t>(out.lightings.size());
            out.lightings.push_back(lighting);
        }
        slot = {context, draw.lightMaterial, draw.drawFlags, index};
        return index;
    };
    // Folds the GS clip-Z remap and the display translation (mapClip) into the matrix: both are
    // linear in the clip coordinates. For solid strips the raster depends on the target alone.
    const auto sharedTransform = [&](const EcstasyDrawCommand& draw, const Raster& raster, bool translated) {
        const float* m = draw.localToClip.data();
        std::uint32_t bits[3];
        std::memcpy(bits, m + 12, sizeof(bits));
        const auto key = (bits[0] * 0x9e3779b1u) ^ (bits[1] * 0x85ebca6bu) ^ bits[2] ^
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(draw.target) >> 4);
        auto& slot = transformSlots[(key * 0x27d4eb2fu) >> 27];
        if (!options.unsharedResidentState && slot.target == draw.target &&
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
        slot.target = draw.target;
        std::memcpy(slot.localToClip.data(), m, sizeof(slot.localToClip));
        slot.index = static_cast<std::uint32_t>(out.transforms.size());
        out.transforms.push_back(transform);
        return slot.index;
    };

    std::array<float, 2> lastDepthRange{};
    std::array<float, 5> lastDepthProjection{};
    bool depthRangeValid = false;
    // Profiler phases (sampled by the PS3 watchdog); only the calling thread marks, the
    // worker building the second half would overwrite the same marker.
    const bool mark = &out == &first_;
    const auto phase = [mark](int value) {
        (void)value;
        if (mark) HP2_STAGE_DETAIL(value);
    };

    const auto append = [&](const DrawVertex& vertex) {
        RequireFinite(vertex);
        const auto index = static_cast<std::uint32_t>(out.vertices.size());
        out.vertices.push_back(vertex);
        return index;
    };

    const auto& commands = frame.Commands();
    const auto& order = frame.DrawOrder();
    for (std::size_t commandIndex = begin; commandIndex < end; ++commandIndex) {
        // In draw order; the commands themselves are in capture order (EcstasyFrame::DrawOrder),
        // so fetch the next ones while this one is built.
        if (!order.empty() && commandIndex + 2 < end) PrefetchCommand(commands[order[commandIndex + 2]]);
        const auto& draw = commands[order.empty() ? commandIndex : order[commandIndex]];
        ++out.statistics.commands;
        phase(1100); // per-command state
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
            fog.blend = draw.depthPalette->blend;
            fog.blendConstant = draw.depthPalette->blendConstant;
            fog.depthPalette = &draw.depthPalette->palette;
            fog.depthScale = draw.target->format == 0x31 ? 16777215.0f : 65535.0f;
            fog.viewport[0] = static_cast<float>(left);
            fog.viewport[1] = static_cast<float>(top);
            fog.viewport[2] = static_cast<float>(right - left);
            fog.viewport[3] = static_cast<float>(bottom - top);
            const auto l = static_cast<std::int32_t>(std::floor(left)), t = static_cast<std::int32_t>(std::floor(top));
            fog.scissor[0] = l;
            fog.scissor[1] = t;
            fog.scissor[2] = static_cast<std::int32_t>(std::ceil(right)) - l;
            fog.scissor[3] = static_cast<std::int32_t>(std::ceil(bottom)) - t;
            fog.firstIndex = static_cast<std::uint32_t>(out.indices.size());
            // Clip (-1,-1), (3,-1), (-1,3) covers the viewport; uv follows to the same pixels.
            const float u0 = static_cast<float>(left / options.width), v0 = static_cast<float>(top / options.height);
            const float du = static_cast<float>(2.0 * (right - left) / options.width);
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

        const std::uint8_t* wire = targetSample ? nullptr : draw.texture->descriptor->authoredRecord;
        const bool ui = draw.kind == EcstasyDrawKind::FlailerPolygon || rearSample || mirrorOverlay || filter ||
            remap || screenPolygon;
        const bool layeredUi = ui && (draw.rasterState[2] & 255u) != 0;

        DrawBatch batch;
        batch.firstIndex = static_cast<std::uint32_t>(out.indices.size());
        batch.texture = targetSample ? nullptr : draw.texture;
        const bool solidPrimitive = draw.kind == EcstasyDrawKind::SolidStrip || reflection || specular;
        batch.lines = solidPrimitive && (draw.nativeRenderEggState & EcstasyRenderEggWireframe) != 0;
        batch.sourceKind = static_cast<std::uint8_t>(draw.kind);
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
        batch.blendConstant = static_cast<float>(draw.rasterState[1] & 255u) / 128.0f;
        batch.textureFunction = targetSample || reflection ? 0 : wire[0x4e];
        batch.alphaTest = static_cast<std::uint8_t>(rearSample ? ecstasyNativeMirrorCompositeAlphaTest()
                : targetSample || reflection || specular || filter ? 0
                : draw.texture->requiresDepthSort                  ? 1
                                                                   : 0);
        batch.minification = static_cast<std::int8_t>(targetSample ? 2 : wire[0x70]);
        if (draw.kind == EcstasyDrawKind::FlailerPolygon) batch.minification = -1;
        if (options.textureLod && batch.minification >= 0) {
            // As the PC renderer (EcstasyVulkanDevice batch setup): sampled targets use L 0 and
            // K 0; CalcAutoK's byte is a solid strip's K (SetMipMapK11C328 loads it unsigned),
            // and the immediate world polygon and strip headers replicate K 0.
            std::int32_t k = 0;
            if (!targetSample && draw.kind == EcstasyDrawKind::SolidStrip) {
                if (draw.strip) k = static_cast<std::uint8_t>(draw.strip->autoK);
            } else if (!targetSample && draw.kind != EcstasyDrawKind::WorldPolygon &&
                draw.kind != EcstasyDrawKind::WorldStrip) {
                k = ReadU16(wire + 0x72) & 0xfff;
                if (k & 0x800) k -= 0x1000;
            }
            batch.lodScale = targetSample ? 1.0f : static_cast<float>(1u << (wire[0x71] & 7u));
            batch.lodK = static_cast<float>(k) * 0.0625f;
            batch.textureQScale = draw.textureQScale;
        }
        if (draw.kind == EcstasyDrawKind::SolidStrip || draw.kind == EcstasyDrawKind::WorldStrip ||
            draw.kind == EcstasyDrawKind::WorldPolygon || particle || mirrorOverlay || screenPolygon) {
            const auto alpha = wire[0x76];
            if (!screenPolygon || !(draw.rasterState[1] & 0x00ff0000u)) {
                batch.blend = (alpha & 3u) | (((alpha >> 2) & 3u) << 8) | (((alpha >> 4) & 3u) << 16) |
                    (((alpha >> 6) & 3u) << 24);
                batch.blendConstant = static_cast<float>(wire[0x77]) / 128.0f;
            }
            const bool fullAlpha = (wire[0x4f] != 0) || draw.texture->drawFlag4Enabled;
            batch.alphaTest = fullAlpha || draw.target->id == 14 ? 0 : 2;
            batch.depthWrite = draw.zWriteEnabled && wire[0x50] != 0;
        }
        Require(batch.textureFunction <= 3, "Invalid authored GS texture function");

        const float displayWidth = static_cast<float>(draw.target->width);
        const float displayHeight = static_cast<float>(draw.target->height);
        const auto outputWidth = destination ? options.targetSize[static_cast<std::size_t>(destination)][0] : options.width;
        const auto outputHeight = destination ? options.targetSize[static_cast<std::size_t>(destination)][1] : options.height;
        auto placement = EcstasyUiPlacement::OriginalCanvas;
        if (rearSample)
            placement = EcstasyUiPlacement::CenteredCanvas;
        else if (draw.kind == EcstasyDrawKind::FlailerPolygon && (draw.rasterState[1] & 0x01000000u))
            placement = draw.uiPlacement;
        if (placement == EcstasyUiPlacement::HudLeftDuringRace)
            placement = frame.ApplicationState() == 6 ? EcstasyUiPlacement::HudLeft : EcstasyUiPlacement::OriginalCanvas;
        if (draw.kind == EcstasyDrawKind::FlailerPolygon && placement == EcstasyUiPlacement::OriginalCanvas &&
            !frame.InGamePresentation())
            placement = EcstasyUiPlacement::CenteredCanvas;
        const auto translation = destination ? std::array<double, 2>{} : frame.DisplayTranslation();
        const auto raster = ResolveRaster(*draw.target, destination, placement, outputWidth, outputHeight, translation, options);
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
            const std::array<float, 5> key{{projection[10], projection[11], projection[14], projection[15],
                static_cast<float>(draw.target->format)}};
            if (!depthRangeValid || key != lastDepthProjection) {
                lastDepthRange = ecstasyNativeDepthRange(projection, draw.target->format);
                lastDepthProjection = key;
                depthRangeValid = true;
            }
            batch.depthRange[0] = lastDepthRange[0];
            batch.depthRange[1] = lastDepthRange[1];
        }
        if (rearSample) {
            const auto& extent = frame.SourceDisplayExtent();
            const auto mirror = ecstasyNativeMirrorScissor(raster.unclipped[0], raster.unclipped[1],
                raster.unclipped[2], raster.unclipped[3], extent[0], extent[1], outputWidth, outputHeight,
                translation[0] * outputWidth, translation[1] * outputHeight);
            const auto x0 = std::max(batch.scissor[0], mirror.left);
            const auto y0 = std::max(batch.scissor[1], mirror.top);
            const auto x1 = std::min(batch.scissor[0] + batch.scissor[2], mirror.right);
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
            if (scrollMode) {
                const bool override = textureAnimationScrollSpeed[0] != 0.0f || textureAnimationScrollSpeed[1] != 0.0f;
                for (std::size_t axis = 0; axis < 2; ++axis) {
                    const auto rate = override ? textureAnimationScrollSpeed[axis] /
                            static_cast<float>(static_cast<std::int16_t>(ReadU16(textureRecord + 0x24 + axis * 2)))
                                               : ReadFloat(textureRecord + 0x7c + axis * 4);
                    scroll[axis] = TextureInfo::GetScroll(frame.TextureTime(), rate,
                        override ? textureAnimationScrollMode : scrollMode,
                        override ? textureAnimationScrollInterval : ReadFloat(textureRecord + 0x84));
                }
            }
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

        batch.indexCount = static_cast<std::uint32_t>(out.indices.size()) - batch.firstIndex;
        if (!batch.indexCount) continue;
        out.statistics.triangles += batch.lines ? 0 : batch.indexCount / 3;
        if (!out.batches.empty() && out.batches.back().SameState(batch) &&
            out.batches.back().firstIndex + out.batches.back().indexCount == batch.firstIndex)
            out.batches.back().indexCount += batch.indexCount;
        else
            out.batches.push_back(batch);
    }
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
        wake_.wait(lock, [this] { return stop_ || job_.pending; });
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

void DrawListBuilder::Build(const EcstasyFrame& frame, const DrawListOptions& options)
{
    HP2_PROFILE(hp2::kProfileDrawList);
    const auto& commands = frame.Commands();
    const auto& order = frame.DrawOrder();
    Require(order.empty() || order.size() == commands.size(), "Draw order does not cover the frame's commands");
    if (!parallel_ || commands.size() < 64) {
        BuildRange(frame, options, 0, commands.size(), first_);
        Merge(false);
        return;
    }
    // Split where half of the estimated work is done; the worker builds the second half.
    std::size_t total = 0;
    for (const auto& draw : commands) total += CommandCost(draw);
    std::size_t split = 0, running = 0;
    const auto target = static_cast<std::size_t>(static_cast<double>(total) * share_);
    while (split < commands.size() && running < target) {
        running += CommandCost(commands[order.empty() ? split : order[split]]);
        ++split;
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
    HP2_STAGE_DETAIL(1107); // waiting for the worker's half
    {
        HP2_PROFILE(hp2::kProfileDrawListWait);
        std::unique_lock<std::mutex> lock(mutex_);
        done_.wait(lock, [this] { return !job_.pending; });
        if (!failure) failure = workerFailure_;
    }
    if (failure) std::rethrow_exception(failure);
    // Rebalance: the share at which both halves would have taken equally long at this
    // frame's measured speeds, approached halfway and kept within 20..80%.
    if (mainSeconds > 0.0 && workerSeconds_ > 0.0 && share_ > 0.0 && share_ < 1.0) {
        const double mainRate = share_ / mainSeconds, workerRate = (1.0 - share_) / workerSeconds_;
        const double balanced = mainRate / (mainRate + workerRate);
        share_ = std::clamp(0.5 * share_ + 0.5 * balanced, 0.2, 0.8);
    }
    HP2_STAGE_DETAIL(1108); // merge
    Merge(true);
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
    statistics_ = first_.statistics;
    split_ = withSecond && separateParts_;
    if (!withSecond) {
        // Nothing of an earlier frame may be read through the accessors.
        second_.vertices.clear();
        second_.indices.clear();
    }
    if (withSecond) {
        const auto vertexBase = static_cast<std::uint32_t>(Head().vertices.size());
        const auto indexBase = static_cast<std::uint32_t>(Head().indices.size());
        if (!split_) {
            vertices_.insert(vertices_.end(), second_.vertices.begin(), second_.vertices.end());
            indices_.reserve(indices_.size() + second_.indices.size());
            for (const auto index : second_.indices) indices_.push_back(index + vertexBase);
        }
        const auto residentBase = static_cast<std::int32_t>(residents_.size());
        const auto transformBase = static_cast<std::uint32_t>(transforms_.size());
        const auto lightingBase = static_cast<std::uint32_t>(lightings_.size());
        transforms_.insert(transforms_.end(), second_.transforms.begin(), second_.transforms.end());
        lightings_.insert(lightings_.end(), second_.lightings.begin(), second_.lightings.end());
        residents_.reserve(residents_.size() + second_.residents.size());
        for (auto resident : second_.residents) {
            resident.transform += transformBase;
            resident.lighting += lightingBase;
            residents_.push_back(resident);
        }
        for (const auto index : second_.missing) missing_.push_back(index + static_cast<std::uint32_t>(residentBase));
        for (auto batch : second_.batches) {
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
        const auto& more = second_.statistics;
        statistics_.commands += more.commands;
        statistics_.triangles += more.triangles;
        statistics_.skippedPasses += more.skippedPasses;
        statistics_.skippedTargets += more.skippedTargets;
        statistics_.emptyScissor += more.emptyScissor;
        statistics_.residentStrips += more.residentStrips;
        statistics_.litVertices += more.litVertices;
        statistics_.reflectionVertices += more.reflectionVertices;
    }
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
    for (auto* part : {&first_, &second_}) {
        trim(part->vertices);
        trim(part->indices);
        trim(part->batches);
        trim(part->residents);
        trim(part->transforms);
        trim(part->lightings);
    }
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
