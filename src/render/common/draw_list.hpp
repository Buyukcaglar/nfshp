// API-neutral draw list for console renderers (GXM on PS Vita, RSX on PS3).
//
// DrawListBuilder turns one sealed EcstasyFrame into plain vertices, 32-bit indices
// and state batches, following the same rules as the Vulkan device's Gather step
// (src/ecstasy/ecstasye.cpp): PS2 GS ALPHA selectors, TFX, alpha test, depth state,
// UI placement, display translation, the mirror scissor and the per-view depth range.
// Docs: docs/RENDERER_CONTRACT.md.
//
// Differences from the Vulkan path, all deliberate for console GPUs:
//  - Solid (model) strips are transformed and lit on the CPU with the engine's own
//    reference functions (EcstasyLitVertexColor / EcstasyReflectVertex), so the
//    shaders stay a simple pass-through vertex program and one fragment program.
//    Exception, opt-in (DrawListOptions::residentSolidStrips, PS3): solid strips and their
//    specular and environment-map passes become resident batches, transformed, lit and reflected by the
//    backend's vertex program from its own copy of the strip (ResidentStrip).
//  - Fog passes are emitted as depth-palette batches (DrawBatch::depthPalette). The other
//    full-screen post passes (focus, depth of field, black-and-white, destination filter)
//    are counted but not emitted yet.
//  - No PC enhancements (FXAA/SMAA/MSAA, anisotropy, glyph-cell clamping).
#ifndef NFSHP2_RENDER_DRAW_LIST_HPP
#define NFSHP2_RENDER_DRAW_LIST_HPP

#include "indep/inc/Ecstasy.hpp"
#include "src/render/common/draw_digest.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace hp2 {
struct TextureInfo;

namespace render {

// Clip-space position (w is real, so the GPU interpolates perspective-correct),
// projective texture coordinate and colour in the engine's 128 = 1.0 units.
struct DrawVertex {
    float position[4];
    float uvq[3];
    float color[4];
};
static_assert(sizeof(DrawVertex) == 44, "DrawVertex layout is part of the shader contract");

struct DrawBatch {
    std::int32_t target{};              // 0 display, 7 mirror, 8..13 env faces, 14 env image
    std::int32_t sampledTarget{-1};     // render target sampled instead of a texture, or -1
    bool sampledPreviousFrame{};
    const TextureInfo* texture{};       // null when untextured or sampling a target
    std::uint32_t blend{};              // GS ALPHA: A | B<<8 | C<<16 | D<<24
    float blendConstant{};              // FIX/128
    std::uint8_t textureFunction{};     // GS TFX 0 modulate, 1 decal, 2 highlight, 3 highlight2
    std::uint8_t alphaTest{};           // 0 off, 1 discard a==0, 2 discard a <= 48/128
    std::int8_t minification{};         // -1 UI (linear, level 0), otherwise descriptor 0x70
    // PS2 GS mip level of detail (TEX1), filled in only with DrawListOptions::textureLod
    // (else 0): LOD = lodScale * log2(1 / |Q|) + lodK, the rule the PC renderer applies. Q is
    // textureQScale / w for draws with a Q scale (3D views), else the interpolated q of uvq
    // (screen packets carry Q there). LOD <= 0 magnifies; 0 for UI (minification -1).
    float lodScale{};                   // 2^L (descriptor 0x71); 1 for sampled targets
    float lodK{};                       // K in levels: descriptor 0x72, a solid strip's autoK, 0 for world draws
    float textureQScale{};              // EcstasyDrawCommand::textureQScale
    bool depthTest{};
    bool depthWrite{};
    bool untextured{};
    bool showcaseEnvironmentBlend{};    // Select Car body env map: premultiplied ONE+ONE
    bool clampTopLeft{};
    bool lines{};
    // Particle quads only (state: never merged with other kinds). Every vertex has w = 1 and
    // q = 1, which lets a backend draw them with a simpler fragment program (RSX).
    bool particle{};
    // From an overlay command (EcstasyDrawCommand::overlay: the HUD after the 3D image).
    // State: never merged across that boundary, where the RSX backend filters the image (FXAA).
    bool overlay{};
    std::uint8_t sourceKind{};          // EcstasyDrawKind of the first command (diagnostics only, not state)
    // Depth-palette pass (fog, textureFunction 5): every pixel of the viewport takes the
    // palette colour indexed by its depth; uvq of the pass triangle addresses the target's
    // own pixels (0..1 over the display target). depthScale is S in index =
    // min(round((1 - depth) * S) >> 8, 255): 16777215 for Z24 targets, 65535 for Z16.
    const std::array<std::uint32_t, 256>* depthPalette{};
    float depthScale{};
    float viewport[4]{};                // x, y, width, height in target pixels
    float depthRange[2]{0.0f, 1.0f};
    std::int32_t scissor[4]{};          // x, y, width, height in target pixels
    std::uint32_t firstIndex{};
    std::uint32_t indexCount{};
    // >= 0: a resident solid strip (DrawListOptions::residentSolidStrips). The vertices are
    // not in the frame's arrays; the backend draws the strip from its own copy with the
    // transform and lighting of Residents()[resident]. firstIndex is 0 and indexCount the
    // strip's triangle index count. Never merged with another batch.
    std::int32_t resident{-1};

    bool SameState(const DrawBatch& other) const noexcept;
};

// A resident strip's transform: positions are local + unit.xyz with w = unit.w, then
// multiplied by modelToClip (column-major, with the GS clip-Z remap and the display
// translation folded in). The strips of one model share one.
struct ResidentTransform {
    std::array<float, 16> modelToClip{};
    std::array<float, 4> unit{};
};

// What a backend needs to transform and light one solid strip on the GPU: the transform
// and lighting it uses (DrawListBuilder::ResidentTransforms / ResidentLightings, shared by
// the strips with the same ones). The colour follows EcstasyGpuLighting; unlit strips use
// the authored colour (5-bit channel / 16) and alpha = alphaScale, lit ones scale the lit
// alpha by alphaScale.
struct ResidentStrip {
    const EditorMarkerSolidGeometry::Strip* strip{};
    std::uint64_t revision{};           // strip->nativeVertexRevision when built (never 0)
    const EcstasyDrawCommand* command{}; // the frame's command (diagnostics)
    std::uint32_t transform{};          // ResidentTransforms() index
    std::uint32_t lighting{};           // ResidentLightings() index; 0: authored colour (lit == alphaLit == false)
    // The backend's copy of the strip (DrawListOptions::residentGeneration): filled in by the
    // builder when the strip's residency is current, else by the backend when it uploads the
    // strip. indexCount 0: not resident (yet).
    std::uint32_t indexOffset{}, indexCount{};
    float alphaScale{};
    std::array<float, 2> scroll{};
    // Environment-map pass (SolidReflectionStrip): uv and alpha from the reflection vector;
    // rgb is the base colour (lighting) when reflectionColour, else white; alpha is scaled by
    // reflectionAlphaScale (128/255 when the pass samples a render target) instead of alphaScale.
    bool reflection{};
    bool reflectionColour{};
    float reflectionAlphaScale{1.0f};
};

// Triangle list of a solid strip exactly as the draw list emits it: `order` lists the
// source vertices used (first use order), `indices` index into `order`. Returns the
// number of vertices in `order`.
std::uint32_t SolidStripTopology(const EditorMarkerSolidGeometry::Strip& strip, bool lines,
    std::array<std::uint8_t, 48>& order, std::array<std::uint8_t, 138>& indices, std::uint32_t& indexCount);

struct DrawListOptions {
    std::uint32_t width{960};           // display target in pixels
    std::uint32_t height{544};
    std::uint32_t logicalWidth{640};    // engine design space
    std::uint32_t logicalHeight{480};
    // Where that display picture lies in the backend's surface: its left edge, and the surface's
    // width (0: the picture fills it). A 4:3 picture on a 16:9 output has a border on both sides.
    std::uint32_t originX{};
    std::uint32_t surfaceWidth{};
    // Pixel size of offscreen targets 7..14 (index by target id); 0 = not available.
    std::array<std::array<std::uint32_t, 2>, 15> targetSize{};
    // Emit solid strips and their specular and environment-map passes as resident batches
    // (DrawBatch::resident) instead of CPU-transformed vertices.
    bool residentSolidStrips{};
    // The backend's resident copy generation (Strip::residency): strips copied in this
    // generation at their current revision are reported resident (ResidentStrip::indexCount);
    // the others are listed in MissingResidents(). 0: none is.
    std::uint32_t residentGeneration{};
    // Each resident strip gets its own transform and lighting, even when the previous strips
    // already prepared the same ones (A/B of the sharing).
    bool unsharedResidentState{};
    // Fill in DrawBatch::lodScale, lodK and textureQScale (backends that sample the authored
    // mip levels with the PS2 level-of-detail rule).
    bool textureLod{};
    // A/B (PS3 rsx_debug O): the previous build paths. The two threads' shares are split by
    // an estimate that reads every command's strip, strips are not prefetched, and every
    // command computes its raster state again.
    bool legacyBuild{};
};

struct DrawListStatistics {
    std::uint32_t commands{};
    std::uint32_t batches{};
    std::uint32_t triangles{};
    std::uint32_t skippedPasses{};      // post passes not implemented by this builder yet
    std::uint32_t skippedTargets{};     // draws into or from targets the backend lacks
    std::uint32_t emptyScissor{};
    std::uint32_t residentStrips{};     // batches emitted as resident strips
    std::uint32_t residentTransforms{}; // distinct transforms / lightings they use
    std::uint32_t residentLightings{};
    std::uint32_t litVertices{};        // CPU-lit solid vertices (EcstasyLitVertexColors)
    std::uint32_t reflectionVertices{}; // CPU reflection vertices (EcstasyReflectVertex)
};

class DrawListBuilder {
public:
    // parallel: split each large frame between the calling thread and one worker thread.
    explicit DrawListBuilder(bool parallel = false) : parallel_(parallel) {}
    ~DrawListBuilder();
    DrawListBuilder(const DrawListBuilder&) = delete;
    DrawListBuilder& operator=(const DrawListBuilder&) = delete;

    void Build(const EcstasyFrame& frame, const DrawListOptions& options);

    // Separate parts: the two halves built by the two threads stay in their own arrays
    // instead of being copied into one (a third copy of the frame's vertices, which the
    // PS3's memory could not afford). Read them through the accessors below; Vertices()
    // and Indices() are only valid when parts are merged (the default).
    // What one range of the commands became; its references count from the part's own arrays.
    struct Output {
        std::vector<DrawVertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<DrawBatch> batches;
        std::vector<ResidentStrip> residents;
        std::vector<ResidentTransform> transforms;
        std::vector<EcstasyGpuLighting> lightings;
        std::vector<std::uint32_t> missing;
        std::vector<const std::array<std::uint32_t, 256>*> palettes;
        DrawListStatistics statistics;
    };
    // Chunks (not 0): builds each frame in up to this many parts on the scene job pool and
    // leaves them where they are. Part() then replaces every accessor but DepthPalettes()
    // and Statistics(): copying the parts together took 4 ms of a race frame on the Vita.
    void BuildInChunks(std::size_t chunks) noexcept { chunks_ = chunks; }
    std::size_t PartCount() const noexcept { return usedParts_; }
    Output& Part(std::size_t index) noexcept { return parts_[index]; }
    void KeepPartsSeparate(bool separate) noexcept { separateParts_ = separate; }
    const std::vector<DrawVertex>& Vertices() const noexcept { return vertices_; }
    const std::vector<std::uint32_t>& Indices() const noexcept { return indices_; }
    std::size_t VertexCount() const noexcept { return Head().vertices.size() + (split_ ? second_.vertices.size() : 0); }
    std::size_t IndexCount() const noexcept { return Head().indices.size() + (split_ ? second_.indices.size() : 0); }
    const DrawVertex& Vertex(std::uint32_t index) const noexcept
    {
        const auto& head = Head().vertices;
        return index < head.size() ? head[index] : second_.vertices[index - head.size()];
    }
    std::uint32_t Index(std::uint32_t position) const noexcept
    {
        const auto& head = Head();
        return position < head.indices.size()
            ? head.indices[position]
            : second_.indices[position - head.indices.size()] + static_cast<std::uint32_t>(head.vertices.size());
    }
    void CopyVertices(void* destination) const noexcept;
    void CopyIndices(std::uint32_t* destination) const noexcept;
    const std::vector<DrawBatch>& Batches() const noexcept { return batches_; }
    const std::vector<ResidentStrip>& Residents() const noexcept { return residents_; }
    // The backend fills in indexOffset/indexCount of the strips it uploads.
    std::vector<ResidentStrip>& Residents() noexcept { return residents_; }
    const std::vector<ResidentTransform>& ResidentTransforms() const noexcept { return transforms_; }
    const std::vector<EcstasyGpuLighting>& ResidentLightings() const noexcept { return lightings_; }
    // Residents() indices of the strips whose residency was not current when built.
    const std::vector<std::uint32_t>& MissingResidents() const noexcept { return missing_; }
    // The distinct DrawBatch::depthPalette values, in batch order (fog passes).
    const std::vector<const std::array<std::uint32_t, 256>*>& DepthPalettes() const noexcept { return palettes_; }
    const DrawListStatistics& Statistics() const noexcept { return statistics_; }

private:
    struct Job {
        const EcstasyFrame* frame{};
        const DrawListOptions* options{};
        std::size_t begin{}, end{};
        bool pending{};
    };
    void BuildRange(const EcstasyFrame& frame, const DrawListOptions& options, std::size_t begin, std::size_t end,
        Output& out);
    // Builds both parts and merges them. digests: use the host's command digests when it offers
    // them; fixedSplit: the position the second part starts at (else by share_, which is then
    // rebalanced). Returns the split, or ~0 when the frame was built in one part.
    std::size_t BuildParts(const EcstasyFrame& frame, const DrawListOptions& options, bool digests,
        std::size_t fixedSplit);
    void Merge(bool withSecond);
    void BuildChunks(const EcstasyFrame& frame, const DrawListOptions& options);
    void AddStatistics(const DrawListStatistics& more);
    void AppendPart(const Output& part);
    struct HeadView {
        const std::vector<DrawVertex>& vertices;
        const std::vector<std::uint32_t>& indices;
    };
    // First half: read in place from first_ with separate parts, else the merged arrays.
    HeadView Head() const noexcept
    {
        return separateParts_ ? HeadView{first_.vertices, first_.indices} : HeadView{vertices_, indices_};
    }
    void WorkerLoop();

    std::vector<DrawVertex> vertices_;
    std::vector<std::uint32_t> indices_;
    std::vector<DrawBatch> batches_;
    std::vector<ResidentStrip> residents_;
    std::vector<ResidentTransform> transforms_;
    std::vector<EcstasyGpuLighting> lightings_;
    std::vector<std::uint32_t> missing_;
    std::vector<const std::array<std::uint32_t, 256>*> palettes_;
    DrawListStatistics statistics_;
    Output first_, second_;
    std::vector<Output> parts_; // BuildInChunks
    std::size_t chunks_{}, usedParts_{};
    bool parallel_{};
    bool separateParts_{};
    bool split_{}; // this frame's second half lives in second_
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    Job job_;
    std::exception_ptr workerFailure_;
    bool stop_{};
    // Share of the commands (legacyBuild: of the estimated work) the calling thread builds.
    // It follows the measured times of both halves, since neither measure matches each
    // thread's speed (the PPU's two hardware threads share one core).
    double share_{0.5};
    // The host's digests of the frame being built (draw_digest.h): valid for both threads'
    // BuildRange while digestActive_; digestFailed_: a chunk did not arrive, the rest is
    // built from the commands.
    DrawDigestView digest_;
    bool digestActive_{};
    bool digestUsed_{};
    std::atomic<bool> digestFailed_{false};
    double workerSeconds_{};
};

// Reduction of the GS ALPHA equation (A-B)*C+D to fixed-function blending, as the
// Vulkan device does it. Returns false when the equation needs destination feedback.
enum class BlendFactor : std::uint8_t { Zero, One, Factor, InverseFactor };
enum class BlendOperation : std::uint8_t { Add, Subtract, ReverseSubtract };
enum class BlendAlphaSource : std::uint8_t { Source, Destination, Constant };
struct BlendState {
    bool enabled{};
    BlendFactor source{BlendFactor::One};
    BlendFactor destination{BlendFactor::Zero};
    BlendOperation operation{BlendOperation::Add};
    BlendAlphaSource factor{BlendAlphaSource::Source};  // what "Factor" means
};
bool ReduceGsBlend(std::uint32_t blend, BlendState& state) noexcept;

} // namespace render
} // namespace hp2

#endif
