// Headless POSIX host for regression runs, mainly on big-endian PowerPC Linux under QEMU
// (tools/ppc64/run_headless.sh), where it reproduces PS3 byte-order and CPU behaviour with a
// debugger attached. No picture or sound: frames are retired and paced to 60 Hz, sound takes
// the game's own no-device path, and one idle pad is connected.
//   NFSHP2Headless <disc image> [seconds=60] [log file=nfshp2_headless.log] [save dir=headless_save]
#include "indep/inc/Flags.hpp"
#include "indep/inc/NetPlay.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "bsound/include/bSound.h"
#include "bware/inc/bFile.hpp"
#include "bware/inc/bWare.hpp"
#include "indep/inc/Texture.hpp"
#include "indep/inc/NativeRenderSettings.hpp"
#include "src/render/common/draw_list.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <optional>
#include <exception>
#include <array>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

std::FILE* g_log{};
std::mutex g_logMutex;
const auto g_started = std::chrono::steady_clock::now();

void LogEvent(const char* event, const char* detail) noexcept
{
    if (!g_log) return;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_started).count();
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::fprintf(g_log, "%8lld %s %s\n", static_cast<long long>(ms), event ? event : "?", detail ? detail : "");
    std::fflush(g_log);
}

// Opt-in draw-list audit (environment HP2_DRAWLIST_AUDIT=1): every 120th frame runs the
// console draw-list builder and logs mean vertex colour per draw kind, and logs a content
// hash of each texture's decoded RGBA the first time it is drawn. Runs on little- and
// big-endian hosts give logs that can be compared line by line for byte-order bugs.
class DrawAudit {
public:
    bool enabled{std::getenv("HP2_DRAWLIST_AUDIT") != nullptr};
    void Frame(const hp2::EcstasyFrame& frame, std::uint64_t number)
    {
        if (!enabled || number % 120) return;
        hp2::render::DrawListOptions options;
        options.width = 640;
        options.height = 480;
        try {
            builder_.Build(frame, options);
        } catch (const std::exception& error) {
            LogEvent("audit.build_failed", error.what());
            return;
        }
        struct Sum { double c[4]{}; std::uint64_t n{}; };
        std::map<int, Sum> kinds;
        const auto& vertices = builder_.Vertices();
        const auto& indices = builder_.Indices();
        for (const auto& batch : builder_.Batches()) {
            auto& sum = kinds[batch.sourceKind];
            for (std::uint32_t i = 0; i < batch.indexCount; ++i) {
                const auto& v = vertices[indices[batch.firstIndex + i]];
                for (int c = 0; c < 4; ++c) sum.c[c] += v.color[c];
                ++sum.n;
            }
            if (batch.texture && !batch.untextured) Texture(*batch.texture);
        }
        std::string line = "frame=" + std::to_string(number);
        for (const auto& [kind, sum] : kinds) {
            char part[128];
            std::snprintf(part, sizeof(part), " k%d:n=%llu,rgba=%.3f/%.3f/%.3f/%.3f", kind,
                static_cast<unsigned long long>(sum.n), sum.c[0] / sum.n, sum.c[1] / sum.n, sum.c[2] / sum.n, sum.c[3] / sum.n);
            line += part;
        }
        LogEvent("audit.colors", line.c_str());
        if (residentCheck_) CheckResidents(frame, number);
        if (lodCheck_) CheckLod(frame, number);
        if (buildCheck_) CheckBuildPaths(frame, number);
        // HP2_ORIGINAL_LOD=0/1: force NativeRenderSettings::originalLod from the next frame.
        if (const char* lod = std::getenv("HP2_ORIGINAL_LOD")) {
            auto settings = hp2::nativeRenderSettings();
            const bool wanted = lod[0] == '1';
            if (settings.originalLod != wanted) {
                settings.originalLod = wanted;
                hp2::configureNativeRenderSettings(settings);
            }
        }
    }

private:
    // HP2_LOD_CHECK=1: the PS2 mip level of detail the RSX fragment program computes
    // (DrawListOptions::textureLod, hp2_f.fcg), evaluated at each vertex of the frame as the
    // RSX device builds it, by draw kind: how often the authored mip levels are reached.
    bool lodCheck_{std::getenv("HP2_LOD_CHECK") != nullptr};
    hp2::render::DrawListBuilder lodBuilder_;
    void CheckLod(const hp2::EcstasyFrame& frame, std::uint64_t number)
    {
        hp2::render::DrawListOptions options;
        options.width = 1280;
        options.height = 720;
        options.residentSolidStrips = true;
        options.textureLod = true;
        try {
            lodBuilder_.Build(frame, options);
        } catch (const std::exception& error) {
            LogEvent("audit.lod_failed", error.what());
            return;
        }
        // Buckets: magnified (<= 0), then (0,1], (1,2], (2,3], (3,4], above 4.
        struct Tally { std::uint64_t n{}, bucket[6]{}, mipmapped{}, nonFinite{}, ui{}; double sum{}; };
        std::map<int, Tally> kinds;
        float minScale = 1e30f, maxScale = 0.0f;
        std::set<std::tuple<float, float, float>> parameters;
        const auto& vertices = lodBuilder_.Vertices();
        const auto& indices = lodBuilder_.Indices();
        const auto& residents = lodBuilder_.Residents();
        const auto& transforms = lodBuilder_.ResidentTransforms();
        for (const auto& batch : lodBuilder_.Batches()) {
            if (!batch.texture && batch.sampledTarget < 0) continue;
            auto& tally = kinds[batch.sourceKind];
            if (batch.lodScale <= 0.0f) {
                ++tally.ui;
                continue;
            }
            parameters.insert({batch.lodScale, batch.lodK, batch.textureQScale});
            if (batch.textureQScale != 0.0f) {
                minScale = std::min(minScale, std::fabs(batch.textureQScale));
                maxScale = std::max(maxScale, std::fabs(batch.textureQScale));
            }
            const std::uint8_t* wire = batch.texture && batch.texture->descriptor ? batch.texture->descriptor->authoredRecord : nullptr;
            const bool mipmapped = wire && wire[0x6e] > 0 && wire[0x70] >= 2;
            const auto lod = [&](float w, float q) {
                return batch.textureQScale != 0.0f
                    ? batch.lodScale * std::log2(std::fabs(w) / std::fabs(batch.textureQScale)) + batch.lodK
                    : -batch.lodScale * std::log2(std::fabs(q)) + batch.lodK;
            };
            const auto add = [&](float value) {
                ++tally.n;
                if (!std::isfinite(value)) {
                    ++tally.nonFinite;
                    return;
                }
                tally.sum += value;
                tally.mipmapped += mipmapped ? 1u : 0u;
                ++tally.bucket[value <= 0.0f ? 0 : value <= 1.0f ? 1 : value <= 2.0f ? 2 : value <= 3.0f ? 3 : value <= 4.0f ? 4 : 5];
            };
            if (batch.resident >= 0) {
                const auto& r = residents[static_cast<std::size_t>(batch.resident)];
                const auto& t = transforms[r.transform];
                for (const auto& p : r.strip->positions) {
                    const float local[4] = {p[0] + t.unit[0], p[1] + t.unit[1], p[2] + t.unit[2], t.unit[3]};
                    const float w = t.modelToClip[3] * local[0] + t.modelToClip[7] * local[1] +
                        t.modelToClip[11] * local[2] + t.modelToClip[15] * local[3];
                    if (w > 0.0f) add(lod(w, 1.0f));
                }
            } else {
                for (std::uint32_t i = 0; i < batch.indexCount; ++i) {
                    const auto& v = vertices[indices[batch.firstIndex + i]];
                    if (v.position[3] > 0.0f) add(lod(v.position[3], v.uvq[2]));
                }
            }
        }
        std::string line = "frame=" + std::to_string(number) + " parameter_sets=" + std::to_string(parameters.size());
        char part[256];
        std::snprintf(part, sizeof(part), " q_scale=%.3g..%.3g", minScale, maxScale);
        line += part;
        for (const auto& [kind, t] : kinds) {
            const double n = t.n ? static_cast<double>(t.n - t.nonFinite) : 1.0;
            std::snprintf(part, sizeof(part), " k%d:n=%llu,ui=%llu,mean=%.2f,mag=%.0f%%,1=%.0f%%,2=%.0f%%,3=%.0f%%,4=%.0f%%,5+=%.0f%%,mip=%.0f%%,nan=%llu",
                kind, static_cast<unsigned long long>(t.n), static_cast<unsigned long long>(t.ui), t.sum / n,
                100.0 * t.bucket[0] / n, 100.0 * t.bucket[1] / n, 100.0 * t.bucket[2] / n, 100.0 * t.bucket[3] / n,
                100.0 * t.bucket[4] / n, 100.0 * t.bucket[5] / n, 100.0 * t.mipmapped / n,
                static_cast<unsigned long long>(t.nonFinite));
            line += part;
        }
        LogEvent("audit.lod", line.c_str());
    }

    // HP2_BUILD_CHECK=1: build the frame with two threads as the PS3 does, once with the
    // current paths and once with DrawListOptions::legacyBuild (split by estimated cost, no
    // strip prefetch, raster state computed for every command), and compare the results:
    // batches, residents (with their transforms and lightings resolved, since the two splits
    // share them differently), vertices, indices and the fog palette list.
    bool buildCheck_{std::getenv("HP2_BUILD_CHECK") != nullptr};
    hp2::render::DrawListBuilder currentBuilder_{true}, legacyBuilder_{true};
    void CheckBuildPaths(const hp2::EcstasyFrame& frame, std::uint64_t number)
    {
        hp2::render::DrawListOptions options;
        options.width = 1280;
        options.height = 720;
        options.residentSolidStrips = true;
        options.textureLod = true;
        auto legacy = options;
        legacy.legacyBuild = true;
        double seconds[2]{};
        try {
            for (int pass = 0; pass < 2; ++pass) {
                const auto start = std::chrono::steady_clock::now();
                (pass ? legacyBuilder_ : currentBuilder_).Build(frame, pass ? legacy : options);
                seconds[pass] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            }
        } catch (const std::exception& error) {
            LogEvent("audit.build_failed", error.what());
            return;
        }
        const auto& a = currentBuilder_;
        const auto& b = legacyBuilder_;
        std::uint64_t batchMismatches = a.Batches().size() == b.Batches().size() ? 0 : 1;
        for (std::size_t i = 0; i < a.Batches().size() && i < b.Batches().size(); ++i) {
            auto x = a.Batches()[i], y = b.Batches()[i];
            const bool same = x.resident == y.resident && x.firstIndex == y.firstIndex && x.indexCount == y.indexCount &&
                x.sourceKind == y.sourceKind;
            x.resident = y.resident = -1; // SameState compares non-resident batches only
            if (!same || !x.SameState(y)) ++batchMismatches;
        }
        std::uint64_t residentMismatches = a.Residents().size() == b.Residents().size() ? 0 : 1;
        for (std::size_t i = 0; i < a.Residents().size() && i < b.Residents().size(); ++i) {
            const auto& x = a.Residents()[i];
            const auto& y = b.Residents()[i];
            const auto& tx = a.ResidentTransforms()[x.transform];
            const auto& ty = b.ResidentTransforms()[y.transform];
            const auto& lx = a.ResidentLightings()[x.lighting];
            const auto& ly = b.ResidentLightings()[y.lighting];
            if (x.strip != y.strip || x.revision != y.revision || x.command != y.command ||
                x.indexOffset != y.indexOffset || x.indexCount != y.indexCount || x.alphaScale != y.alphaScale ||
                x.scroll != y.scroll || x.reflection != y.reflection || x.reflectionColour != y.reflectionColour ||
                x.reflectionAlphaScale != y.reflectionAlphaScale || std::memcmp(&tx, &ty, sizeof(tx)) != 0 ||
                std::memcmp(&lx, &ly, sizeof(lx)) != 0)
                ++residentMismatches;
        }
        const bool verticesEqual = a.Vertices().size() == b.Vertices().size() &&
            std::memcmp(a.Vertices().data(), b.Vertices().data(), a.Vertices().size() * sizeof(hp2::render::DrawVertex)) == 0;
        const bool indicesEqual = a.Indices() == b.Indices();
        // The palette list against the scan of every batch the RSX device made before.
        std::vector<const std::array<std::uint32_t, 256>*> scanned;
        for (const auto& batch : b.Batches())
            if (batch.depthPalette && std::find(scanned.begin(), scanned.end(), batch.depthPalette) == scanned.end())
                scanned.push_back(batch.depthPalette);
        const bool palettesEqual = a.DepthPalettes() == scanned && b.DepthPalettes() == scanned;
        const bool missingEqual = a.MissingResidents() == b.MissingResidents();
        char detail[400];
        std::snprintf(detail, sizeof(detail),
            "frame=%llu commands=%zu batches=%zu residents=%zu palettes=%zu batch_mismatches=%llu "
            "resident_mismatches=%llu vertices_equal=%d indices_equal=%d palettes_equal=%d missing_equal=%d "
            "current_ms=%.3f legacy_ms=%.3f",
            static_cast<unsigned long long>(number), frame.Commands().size(), a.Batches().size(), a.Residents().size(),
            scanned.size(), static_cast<unsigned long long>(batchMismatches),
            static_cast<unsigned long long>(residentMismatches), verticesEqual ? 1 : 0, indicesEqual ? 1 : 0,
            palettesEqual ? 1 : 0, missingEqual ? 1 : 0, seconds[0] * 1e3, seconds[1] * 1e3);
        LogEvent("audit.build_paths", detail);
    }

    // HP2_RESIDENT_CHECK=1: build the frame again with resident solid strips and evaluate
    // the RSX vertex program's arithmetic (src/render/rsx/shaders/hp2_v.vcg) on the CPU for
    // each one, against the CPU path's own transform and lighting of the same vertices.
    bool residentCheck_{std::getenv("HP2_RESIDENT_CHECK") != nullptr};
    hp2::render::DrawListBuilder residentBuilder_, unsharedBuilder_;
    std::map<const hp2::TextureInfo*, std::pair<std::array<std::uint8_t, 164>, bool>> lastDescriptor_;
    std::array<std::uint64_t, 164> changedBytes_{};
    void CheckResidents(const hp2::EcstasyFrame& frame, std::uint64_t number)
    {
        hp2::render::DrawListOptions options;
        options.width = 640;
        options.height = 480;
        options.residentSolidStrips = true;
        double seconds[2]{};
        try {
            for (int pass = 0; pass < 2; ++pass) {
                options.residentSolidStrips = pass == 1;
                const auto start = std::chrono::steady_clock::now();
                for (int repeat = 0; repeat < 5; ++repeat) residentBuilder_.Build(frame, options);
                seconds[pass] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() / 5.0;
            }
        } catch (const std::exception& error) {
            LogEvent("audit.resident_failed", error.what());
            return;
        }
        {
            // Shared transforms and lightings (DrawListBuilder::ResidentTransforms/Lightings)
            // against the ones each strip would get alone: identical bytes.
            auto unshared = options;
            unshared.unsharedResidentState = true;
            unsharedBuilder_.Build(frame, unshared);
            const auto& a = residentBuilder_.Residents();
            const auto& b = unsharedBuilder_.Residents();
            std::uint64_t mismatches = a.size() == b.size() ? 0 : 1;
            for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
                const auto& ta = residentBuilder_.ResidentTransforms()[a[i].transform];
                const auto& tb = unsharedBuilder_.ResidentTransforms()[b[i].transform];
                const auto& la = residentBuilder_.ResidentLightings()[a[i].lighting];
                const auto& lb = unsharedBuilder_.ResidentLightings()[b[i].lighting];
                if (a[i].strip != b[i].strip || std::memcmp(&ta, &tb, sizeof(ta)) != 0 ||
                    std::memcmp(&la, &lb, sizeof(la)) != 0)
                    ++mismatches;
            }
            // Why solid strips stay on the CPU path (draw_list.cpp: resident conditions).
            std::uint64_t reasons[8]{};
            for (const auto& draw : frame.Commands()) {
                if (!draw.strip || !draw.target) continue;
                const bool reflection = draw.kind == hp2::EcstasyDrawKind::SolidReflectionStrip;
                const bool specular = draw.kind == hp2::EcstasyDrawKind::SolidSpecularStrip;
                if (draw.kind != hp2::EcstasyDrawKind::SolidStrip && !reflection && !specular) continue;
                const auto& strip = *draw.strip;
                const auto count = strip.positions.size();
                const bool needsLighting = (draw.drawFlags & 0xc0u) != 0 || reflection;
                hp2::EcstasyGpuLighting lighting;
                if (specular) ++reasons[1]; // counted, resident like the base pass
                const int reason = (draw.nativeRenderEggState & hp2::EcstasyRenderEggWireframe) != 0 ? 2
                    : !strip.nativeVertexRevision ? 3
                    : count > 48 ? 4
                    : strip.nativeTopologyCount != count || strip.nativeTopologyMask != strip.drawDisableMask ? 5
                    : needsLighting && strip.normals.size() != count ? 6
                    : needsLighting && (!draw.lightContext ||
                          !hp2::EcstasyPrepareGpuLighting(*draw.lightContext, draw.lightMaterial, draw.drawFlags, lighting)) ? 7
                    : 0;
                ++reasons[reason];
            }
            char detail[400];
            std::snprintf(detail, sizeof(detail),
                "frame=%llu residents=%zu transforms=%zu lightings=%zu unshared_mismatches=%llu solid_resident=%llu "
                "specular=%llu cpu_lines=%llu cpu_no_revision=%llu cpu_over48=%llu cpu_topology=%llu cpu_normals=%llu "
                "cpu_lighting=%llu",
                static_cast<unsigned long long>(number), a.size(), residentBuilder_.ResidentTransforms().size(),
                residentBuilder_.ResidentLightings().size(), static_cast<unsigned long long>(mismatches),
                static_cast<unsigned long long>(reasons[0]), static_cast<unsigned long long>(reasons[1]),
                static_cast<unsigned long long>(reasons[2]), static_cast<unsigned long long>(reasons[3]),
                static_cast<unsigned long long>(reasons[4]), static_cast<unsigned long long>(reasons[5]),
                static_cast<unsigned long long>(reasons[6]), static_cast<unsigned long long>(reasons[7]));
            LogEvent("audit.resident_sharing", detail);
        }
        {
            // The RSX texture cache's trust rule (rsx_device.cpp ResolveTexture): textures
            // failing it are hashed in full every frame they are drawn.
            std::set<const hp2::TextureInfo*> seen;
            std::uint64_t mutableCount = 0, mutableBytes = 0, totalBytes = 0, lookups = 0;
            std::uint64_t descriptorChanges = 0;
            for (const auto& batch : residentBuilder_.Batches()) {
                if (!batch.texture || batch.sampledTarget >= 0 || batch.untextured) continue;
                ++lookups;
                if (!seen.insert(batch.texture).second) continue;
                const auto& t = *batch.texture;
                if (t.descriptor && t.descriptor->authoredRecord && t.descriptor->authoredRecordSize >= 164) {
                    auto& last = lastDescriptor_[&t];
                    std::array<std::uint8_t, 164> now{};
                    std::memcpy(now.data(), t.descriptor->authoredRecord, 164);
                    if (last.second && last.first != now) {
                        ++descriptorChanges;
                        for (std::size_t b = 0; b < 164; ++b)
                            if (last.first[b] != now[b]) ++changedBytes_[b];
                    }
                    last = {now, true};
                }
                const bool immutable = !t.pixels.borrowed && t.pixels.owner && t.pixels.owner->PublishedReadOnly() &&
                    (!t.palette.Data() || (!t.palette.borrowed && t.palette.owner && t.palette.owner->PublishedReadOnly()));
                const auto bytes = static_cast<std::uint64_t>(t.pixels.size) + t.palette.size;
                totalBytes += bytes;
                if (!immutable) {
                    ++mutableCount;
                    mutableBytes += bytes;
                }
            }
            std::string bytes;
            for (std::size_t b = 0; b < 164; ++b)
                if (changedBytes_[b]) bytes += std::to_string(b) + ":" + std::to_string(changedBytes_[b]) + ",";
            char textures[512];
            std::snprintf(textures, sizeof(textures),
                "frame=%llu lookups=%llu distinct=%zu mutable=%llu mutable_kb=%llu total_kb=%llu descriptor_changes=%llu changed_bytes=%s",
                static_cast<unsigned long long>(number), static_cast<unsigned long long>(lookups), seen.size(),
                static_cast<unsigned long long>(mutableCount), static_cast<unsigned long long>(mutableBytes / 1024),
                static_cast<unsigned long long>(totalBytes / 1024), static_cast<unsigned long long>(descriptorChanges),
                bytes.c_str());
            LogEvent("audit.textures", textures);
        }
        {
            const auto& st = residentBuilder_.Statistics();
            char timing[200];
            std::snprintf(timing, sizeof(timing), "frame=%llu cpu_ms=%.3f resident_ms=%.3f batches=%u residents=%u triangles=%u lit=%u reflection=%u",
                static_cast<unsigned long long>(number), seconds[0] * 1000.0, seconds[1] * 1000.0, st.batches,
                st.residentStrips, st.triangles, st.litVertices, st.reflectionVertices);
            LogEvent("audit.resident_time", timing);
        }
        const auto translation = frame.DisplayTranslation();
        const bool comparePositions = translation[0] == 0.0 && translation[1] == 0.0;
        std::uint64_t vertices = 0, colourMismatches = 0, lit = 0, largeMismatches = 0, specularVertices = 0,
            reflectionVertices = 0;
        double uvDiff = 0.0;
        double colourDiff = 0.0, positionDiff = 0.0;
        const auto& residentTransforms = residentBuilder_.ResidentTransforms();
        const auto& residentLightings = residentBuilder_.ResidentLightings();
        for (const auto& r : residentBuilder_.Residents()) {
            const auto& strip = *r.strip;
            const auto& draw = *r.command;
            const auto& transform = residentTransforms[r.transform];
            std::array<std::uint8_t, 48> order{};
            std::array<std::uint8_t, 138> local{};
            std::uint32_t count = 0;
            const auto unique = hp2::render::SolidStripTopology(strip, false, order, local, count);
            std::array<std::array<float, 4>, 48> reference{};
            const auto& l = residentLightings[r.lighting];
            const bool isLit = l.lit || l.alphaLit;
            if (isLit) {
                ++lit;
                hp2::EcstasyLitVertexColors(*draw.lightContext, *draw.lightMaterial, draw.drawFlags, unique, order.data(),
                    strip.positions.data(), strip.normals.data(), strip.colors.data(), reference.data());
            }
            for (std::uint32_t k = 0; k < unique; ++k) {
                const auto index = order[k];
                const auto& p = strip.positions[index];
                const auto packed = strip.colors[index];
                const float authored[3] = {static_cast<float>(packed & 31u) / 16.0f,
                    static_cast<float>((packed >> 5) & 31u) / 16.0f, static_cast<float>((packed >> 10) & 31u) / 16.0f};
                auto expected = isLit ? reference[k] : std::array<float, 4>{{authored[0], authored[1], authored[2], 1.0f}};
                expected[3] *= r.alphaScale;
                // hp2_v.vcg, resident path.
                std::array<float, 4> value = l.ambient;
                const float n[3] = {strip.normals.size() == strip.positions.size() ? strip.normals[index][0] : 0.0f,
                    strip.normals.size() == strip.positions.size() ? strip.normals[index][1] : 0.0f,
                    strip.normals.size() == strip.positions.size() ? strip.normals[index][2] : 0.0f};
                float relative[3], reflection[3], twice = 0.0f, squared = 0.0f;
                for (int a = 0; a < 3; ++a) relative[a] = p[a] - l.eye[a];
                for (int a = 0; a < 3; ++a) twice += 2.0f * relative[a] * n[a];
                for (int a = 0; a < 3; ++a) {
                    reflection[a] = relative[a] - n[a] * twice;
                    squared += reflection[a] * reflection[a];
                }
                for (auto& a : reflection) a *= squared > 0.0f ? 1.0f / std::sqrt(squared) : 0.0f;
                float specular[3], firstBase = 0.0f;
                for (int light = 0; light < 3; ++light) {
                    const float reflected = l.direction[light][0] * reflection[0] + l.direction[light][1] * reflection[1] +
                        l.direction[light][2] * reflection[2];
                    const float base = std::max(std::max(reflected, l.minimumBase), 1e-30f);
                    if (light == 0) firstBase = base;
                    specular[light] = l.litSpecular ? l.amplitude * std::pow(base, l.exponent) : 0.0f;
                }
                for (int light = 0; light < 3; ++light) {
                    const float d = std::max(l.direction[light][0] * n[0] + l.direction[light][1] * n[1] +
                        l.direction[light][2] * n[2], 0.0f);
                    for (int c = 0; c < 4; ++c) value[c] = value[c] + l.diffuse[light][c] * d;
                }
                for (int light = 0; light < 3; ++light)
                    for (int c = 0; c < 4; ++c) value[c] = value[c] + l.specular[light][c] * specular[light];
                const float alphaSpecular = l.alphaSpecular ? l.alphaAmplitude * std::pow(firstBase, l.alphaExponent) : 0.0f;
                for (int c = 0; c < 3; ++c) value[c] = value[c] * (1.0f + (authored[c] * 128.0f - 255.0f) * l.colourScale);
                std::array<float, 4> shaded{{authored[0], authored[1], authored[2], 1.0f}};
                if (l.lit)
                    for (int c = 0; c < 4; ++c) shaded[c] = std::floor(std::clamp(value[c], 0.0f, 255.0f)) / 128.0f;
                if (l.alphaLit)
                    shaded[3] = std::floor(std::clamp(l.alphaBase + l.alphaSpecularScale * alphaSpecular, 0.0f, 255.0f)) / 128.0f;
                shaded[3] *= r.alphaScale;
                if (r.reflection) {
                    const auto cpu = hp2::EcstasyReflectVertex(*draw.lightContext, *draw.lightMaterial, p.data(), n,
                        packed, draw.drawFlags);
                    expected = cpu.color;
                    expected[3] *= r.reflectionAlphaScale;
                    float mapped[3];
                    for (int a = 0; a < 3; ++a)
                        mapped[a] = l.environment[a][0] * reflection[0] + l.environment[a][1] * reflection[1] +
                            l.environment[a][2] * reflection[2];
                    const float lifted = mapped[2] + 1.0f;
                    const float sphere = mapped[0] * mapped[0] + mapped[1] * mapped[1] + lifted * lifted;
                    const float inverse = sphere > 0.0f ? 1.0f / std::sqrt(sphere) : 0.0f;
                    const float uv[2] = {0.5f + mapped[0] * inverse * 0.5f, 0.5f + mapped[1] * inverse * 0.5f};
                    for (int a = 0; a < 2; ++a) uvDiff = std::max(uvDiff, static_cast<double>(std::fabs(uv[a] - cpu.uv[a])));
                    float wrapped = l.environmentAlphaBase + l.environmentAlphaScale * mapped[2];
                    wrapped = std::trunc(wrapped);
                    wrapped = wrapped - 256.0f * std::floor(wrapped / 256.0f);
                    if (!r.reflectionColour) shaded = {{1.0f, 1.0f, 1.0f, 1.0f}};
                    shaded[3] = wrapped / 128.0f * r.reflectionAlphaScale;
                    ++reflectionVertices;
                }
                double worst = 0.0;
                for (int c = 0; c < 4; ++c) worst = std::max(worst, static_cast<double>(std::fabs(shaded[c] - expected[c])));
                colourDiff = std::max(colourDiff, worst);
                if (worst > 1e-4) ++colourMismatches;
                if (worst > 1.5f / 128.0f) ++largeMismatches;
                if (l.litSpecular || l.alphaSpecular) ++specularVertices;
                if (comparePositions) {
                    const float input[4] = {p[0] + transform.unit[0], p[1] + transform.unit[1], p[2] + transform.unit[2],
                        transform.unit[3]};
                    const float* m = draw.localToClip.data();
                    float cpu[4], gpu[4];
                    for (int row = 0; row < 4; ++row) {
                        cpu[row] = m[row] * input[0] + m[4 + row] * input[1] + m[8 + row] * input[2] + m[12 + row] * input[3];
                        gpu[row] = transform.modelToClip[row] * input[0] + transform.modelToClip[4 + row] * input[1] +
                            transform.modelToClip[8 + row] * input[2] + transform.modelToClip[12 + row] * input[3];
                    }
                    cpu[2] = (cpu[2] + cpu[3]) * 0.5f;
                    for (int c = 0; c < 4; ++c)
                        positionDiff = std::max(positionDiff,
                            static_cast<double>(std::fabs(cpu[c] - gpu[c]) / std::max(1.0f, std::fabs(cpu[3]))));
                }
                ++vertices;
            }
        }
        char detail[420];
        std::snprintf(detail, sizeof(detail),
            "frame=%llu strips=%zu lit=%llu vertices=%llu specular_vertices=%llu colour_mismatches=%llu "
            "large_mismatches=%llu max_colour_diff=%.6f max_position_diff=%.3g positions_compared=%d "
            "reflection_vertices=%llu max_uv_diff=%.3g",
            static_cast<unsigned long long>(number), residentBuilder_.Residents().size(),
            static_cast<unsigned long long>(lit), static_cast<unsigned long long>(vertices),
            static_cast<unsigned long long>(specularVertices), static_cast<unsigned long long>(colourMismatches),
            static_cast<unsigned long long>(largeMismatches), colourDiff, positionDiff, comparePositions ? 1 : 0,
            static_cast<unsigned long long>(reflectionVertices), uvDiff);
        LogEvent("audit.resident", detail);
    }
    static std::uint64_t Hash(const std::uint8_t* data, std::size_t bytes, std::uint64_t hash = 1469598103934665603ull)
    {
        for (std::size_t i = 0; i < bytes; ++i) hash = (hash ^ data[i]) * 1099511628211ull;
        return hash;
    }
    void Texture(const hp2::TextureInfo& texture)
    {
        const auto* descriptor = texture.descriptor;
        if (!descriptor || !descriptor->authoredRecord || descriptor->authoredRecordSize < 164 || !texture.pixels.Data()) return;
        const auto id = Hash(descriptor->authoredRecord, 164);
        if (!seen_.insert(id).second) return;
        std::uint32_t width{}, height{};
        std::vector<std::uint8_t> rgba;
        try {
            rgba = hp2::DecodeTextureMipRgba(texture, 0, 0, hp2::ReadU32(descriptor->authoredRecord + 0x44), width, height, true);
        } catch (const std::exception& error) {
            LogEvent("audit.texture_failed", error.what());
            return;
        }
        double mean[4]{};
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
            for (int c = 0; c < 4; ++c) mean[c] += rgba[i + c];
        const double texels = rgba.size() / 4 ? static_cast<double>(rgba.size() / 4) : 1.0;
        char detail[200];
        std::snprintf(detail, sizeof(detail), "id=%016llx size=%ux%u hash=%016llx mean=%.1f/%.1f/%.1f/%.1f",
            static_cast<unsigned long long>(id), width, height, static_cast<unsigned long long>(Hash(rgba.data(), rgba.size())),
            mean[0] / texels, mean[1] / texels, mean[2] / texels, mean[3] / texels);
        LogEvent("audit.texture", detail);
    }
    hp2::render::DrawListBuilder builder_;
    std::set<std::uint64_t> seen_;
};

class HeadlessHost final : public hp2::NativeApplicationHost {
public:
    explicit HeadlessHost(double seconds) : seconds_(seconds)
    {
        nextFrame_ = hp2::NativeFrameTiming::Clock::now();
        // HP2_VIRTUAL_CLOCK=1: game time advances 1/60 s per presented frame and jumps to
        // each deadline instead of sleeping, so a slow emulated run (big-endian under QEMU)
        // still presents every frame, as a fast enough machine would.
        virtualClock_ = std::getenv("HP2_VIRTUAL_CLOCK") != nullptr;
        virtualNow_ = nextFrame_;
        // HP2_FRAME_MS="20,45,33" (with HP2_VIRTUAL_CLOCK): each presented frame takes the next
        // of these times, over and over, and steps are paced as on the Vita (one a picture,
        // 1/60 to 3/60 s long).
        if (const char* times = std::getenv("HP2_FRAME_MS"))
            for (char* end{}; *times; times = *end ? end + 1 : end) {
                const auto ms = std::strtoul(times, &end, 10);
                if (end == times) break;
                frameMs_.push_back(static_cast<std::uint32_t>(ms));
            }
        // HP2_INPUT_SCRIPT="600=Cross,900=Down,960=Cross": hold a pad button on port 0 for
        // 6 presented frames starting at the given frame, to walk the menus unattended.
        if (const char* script = std::getenv("HP2_INPUT_SCRIPT")) ParseScript(script);
        // HP2_HOLD_DIR=DIR: while DIR/test_hold.txt exists, port 0 holds the buttons it names
        // ("cross", "r2 left"...); test_hold2.txt is the same for port 1 and connects a second
        // pad. The PS3's test files of the same names, for a driver that follows the log.
        if (const char* directory = std::getenv("HP2_HOLD_DIR")) holdDirectory_ = directory;
        // HP2_MENU_STEPS="Start,Start,Cross,Cross,Cross*": as tools/vita/race.py, once the menus
        // are reached (three application states) press each button for 24 frames and wait for
        // the next application state, pressing again after 300 frames without one; a final
        // "*" repeats its button until the race runs (race_state=3).
        if (const char* steps = std::getenv("HP2_MENU_STEPS")) ParseMenuSteps(steps);
    }

    hp2::NativeFrameTiming::Clock::time_point FrameTime() const noexcept override
    {
        return virtualClock_ ? virtualNow_ : hp2::NativeFrameTiming::Clock::now();
    }

    // HP2_VIDEO_BLANKS=1: publish the video-blank counters as the PS3 and Vita do
    // (off by default so regression runs keep their timing).
    bool RuntimePublishesVideoBlanks() const noexcept override { return std::getenv("HP2_VIDEO_BLANKS") != nullptr; }
    std::uint32_t MaximumStepIntervals() const noexcept override { return frameMs_.empty() ? 1 : 3; }
    bool PollEvents() override
    {
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_started).count();
        return elapsed < seconds_;
    }
    void RecordSessionEvent(const char* event, const char* detail) noexcept override
    {
        LogEvent(event, detail);
        if (std::strcmp(event, "application.state") == 0) {
            ++statesSeen_;
            if (detail && std::strstr(detail, "race_state=3")) raceRunning_ = true;
#if defined(__GLIBC__)
            // Live allocations at each change of screen: the same screen must not cost more each time.
            const auto heap = ::mallinfo2();
            char line[96]{};
            std::snprintf(line, sizeof(line), "used_kb=%zu heap_kb=%zu large_kb=%zu large_blocks=%zu",
                (heap.uordblks + heap.hblkhd) / 1024, heap.arena / 1024, heap.hblkhd / 1024, heap.hblks);
            LogEvent("memory", line);
#endif
        }
    }

    void WaitUntil(hp2::NativeFrameTiming::Clock::time_point deadline) override
    {
        if (virtualClock_) {
            if (deadline > virtualNow_) virtualNow_ = std::min(deadline, virtualNow_ + std::chrono::milliseconds(100));
            return;
        }
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (deadline > now) std::this_thread::sleep_for(std::min<std::chrono::nanoseconds>(deadline - now, std::chrono::milliseconds(100)));
    }

    void SetMenuInput(std::array<bool, 2> menu, bool, bool) noexcept override { menuInput_ = menu; }

    int32_t ReadInput(int32_t port, JoystickControls& destination) override
    {
        if (port != 0 && port != 1) return 0;
        if (!holdDirectory_.empty()) ReadHold(port);
        if (port != 0 && !holdPresent_[port]) return 0;
        hp2::platform::ControllerState state;
        state.connected = true;
        state.sticks = {128, 128, 128, 128};
        for (unsigned button = 0; button < 16; ++button)
            if (held_[port] & (1u << button)) hp2::platform::SetButton(state, static_cast<hp2::platform::Ps2Button>(button), true);
        if (port != 0) {
            destination = hp2::platform::NativeScannerControls(state);
            destination.nativeHostInput = 1;
            destination.nativeMenuInput = menuInput_[static_cast<std::size_t>(port)] ? 1 : 0;
            return 1;
        }
        if (const auto button = MenuStepButton()) hp2::platform::SetButton(state, *button, true);
        for (const auto& step : script_)
            if (scriptFrames_ >= step.first && scriptFrames_ < step.first + 6) {
                hp2::platform::SetButton(state, step.second, true);
                if (scriptFrames_ != loggedFrame_) {
                    loggedFrame_ = scriptFrames_;
                    char detail[64]{};
                    std::snprintf(detail, sizeof(detail), "frame=%llu button=%d",
                        static_cast<unsigned long long>(scriptFrames_), static_cast<int>(step.second));
                    LogEvent("input.script", detail);
                }
            }
        destination = hp2::platform::NativeScannerControls(state);
        destination.nativeHostInput = 1;
        destination.nativeMenuInput = menuInput_[static_cast<std::size_t>(port)] ? 1 : 0;
        return 1;
    }
    void SetRumble(int32_t, uint8_t, uint8_t) override {}

    void ReadHold(int port)
    {
        static const char* const names[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
            "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        const auto path = holdDirectory_ / (port == 0 ? "test_hold.txt" : "test_hold2.txt");
        char text[160]{};
        held_[port] = 0;
        holdPresent_[port] = false;
        if (std::FILE* file = std::fopen(path.string().c_str(), "r")) {
            holdPresent_[port] = true;
            text[std::fread(text, 1, sizeof(text) - 1, file)] = 0;
            std::fclose(file);
        }
        for (char* word = std::strtok(text, " ,\t\r\n"); word; word = std::strtok(nullptr, " ,\t\r\n"))
            for (unsigned button = 0; button < 16; ++button)
                if (std::strcmp(word, names[button]) == 0) held_[port] |= 1u << button;
    }
    void ParseMenuSteps(const char* text)
    {
        static const char* const names[] = {"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
            "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
        std::string all(text);
        std::size_t start = 0;
        while (start < all.size()) {
            auto end = all.find(',', start);
            if (end == std::string::npos) end = all.size();
            auto name = all.substr(start, end - start);
            if (!name.empty() && name.back() == '*') {
                name.pop_back();
                menuRepeatLast_ = true;
            }
            for (int i = 0; i < 16; ++i)
                if (name == names[i]) menuSteps_.push_back(static_cast<hp2::platform::Ps2Button>(i));
            start = end + 1;
        }
    }
    // The button HP2_MENU_STEPS holds in this frame, if any.
    std::optional<hp2::platform::Ps2Button> MenuStepButton()
    {
        if (menuSteps_.empty() || raceRunning_ || statesSeen_ < 3) return std::nullopt;
        if (menuIndex_ >= menuSteps_.size()) {
            if (!menuRepeatLast_) return std::nullopt;
            menuIndex_ = menuSteps_.size() - 1;
        }
        if (!menuPressing_) {
            menuPressing_ = true;
            menuPressStart_ = scriptFrames_;
            menuStatesBefore_ = statesSeen_;
            char detail[64]{};
            std::snprintf(detail, sizeof(detail), "step=%zu button=%d frame=%llu", menuIndex_,
                static_cast<int>(menuSteps_[menuIndex_]), static_cast<unsigned long long>(scriptFrames_));
            LogEvent("menu.step", detail);
        }
        const auto held = scriptFrames_ - menuPressStart_;
        if (statesSeen_ > menuStatesBefore_ && held >= 24) { // the menu reacted: next step
            menuPressing_ = false;
            ++menuIndex_;
            return std::nullopt;
        }
        if (held >= 300) menuPressing_ = false; // no reaction: press again
        if (held < 24) return menuSteps_[menuIndex_];
        return std::nullopt;
    }
    void ParseScript(const char* text)
    {
        static const char* const names[] = {"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
            "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
        std::string all(text);
        std::size_t start = 0;
        while (start < all.size()) {
            auto end = all.find(',', start);
            if (end == std::string::npos) end = all.size();
            const auto item = all.substr(start, end - start);
            const auto equals = item.find('=');
            if (equals != std::string::npos) {
                const auto frame = std::strtoull(item.substr(0, equals).c_str(), nullptr, 10);
                const auto name = item.substr(equals + 1);
                for (int i = 0; i < 16; ++i)
                    if (name == names[i]) script_.emplace_back(frame, static_cast<hp2::platform::Ps2Button>(i));
            }
            start = end + 1;
        }
    }

    // HP2_DRAW_ORDER_INDIRECT=1: leave the commands in capture order, as the PS3 and Vita do
    // (the audit's draw list then follows EcstasyFrame::DrawOrder).
    bool ConsumesDrawOrder() const noexcept override
    {
        static const bool indirect = std::getenv("HP2_DRAW_ORDER_INDIRECT") != nullptr;
        return indirect;
    }
    void SubmitFrame(hp2::EcstasyFrame& frame) override
    {
        audit_.Frame(frame, frames_ + 1);
        frame.MarkSubmitted();
        frame.Complete();
        // HP2_INPUT_SCRIPT_NET=1: the script's frames count only once a network session is ready
        // (tools/net/headless_pair.sh: the host's menus wait for the client).
        if (!scriptWaitsForNet_ || hp2::net::CurrentPhase() == hp2::net::Phase::Ready || hp2::net::InRace())
            ++scriptFrames_;
        if (virtualClock_) {
            virtualNow_ += frameMs_.empty() ? std::chrono::microseconds(16667)
                : std::chrono::microseconds(frameMs_[frames_ % frameMs_.size()] * 1000u);
            ++frames_;
            return;
        }
        nextFrame_ += std::chrono::microseconds(16667);
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (nextFrame_ < now - std::chrono::milliseconds(100)) nextFrame_ = now;
        WaitUntil(nextFrame_);
        if ((++frames_ % 600) == 0) {
            char detail[64]{};
            std::snprintf(detail, sizeof(detail), "frames=%llu", static_cast<unsigned long long>(frames_));
            LogEvent("heartbeat", detail);
        }
    }

    WorldAudioResult OpenAudio(bSound& sound) override
    {
#ifndef _WIN32
        // HP2_SOFTWARE_AUDIO=1: run the consoles' software mixer here, mixing on the owner
        // thread into a scratch buffer, so its output can be checked off-console.
        if (std::getenv("HP2_SOFTWARE_AUDIO")) {
            const auto opened = sound.OpenSoftwareDevice();
            char detail[160]{};
            std::snprintf(detail, sizeof(detail), "operation=open result=%d reason=%s", static_cast<int>(opened),
                sound.SoftwareFailure().reason.c_str());
            LogEvent("audio.device", detail);
            softwareAudio_ = opened == WORLD_AUDIO_OK;
            return opened;
        }
#endif
        const auto cancelled = sound.CancelDeviceRequestsAfterClose();
        if (cancelled != WORLD_AUDIO_OK) return cancelled;
        return WORLD_AUDIO_NO_OUTPUT_DEVICE;
    }
    WorldAudioResult PumpAudio(bSound& sound) override
    {
#ifndef _WIN32
        if (softwareAudio_) {
            const auto result = sound.PumpSoftwareDevice();
            std::vector<float> scratch(800 * 2);
            sound.MixSoftwareDevice(scratch.data(), 800);
            // HP2_AUDIO_DUMP=FILE: the first 60 s of the mix as 16-bit stereo PCM at 48 kHz, as
            // the Vita's audio_dump.txt writes it (compare the two with an audio tool).
            if (static const char* dump = std::getenv("HP2_AUDIO_DUMP"); dump && audioDumpFrames_ < 48000u * 60u) {
                // Leading silence is skipped: this host's boot takes longer, so the
                // recordings start at the same sound.
                bool silent = !audioDump_;
                for (std::size_t i = 0; silent && i < 1600; ++i) silent = scratch[i] == 0.0f;
                if (!audioDump_ && !silent) audioDump_ = std::fopen(dump, "wb");
                if (audioDump_ && !silent) {
                    std::int16_t pcm[800 * 2];
                    for (std::size_t i = 0; i < 1600; ++i) pcm[i] = static_cast<std::int16_t>(scratch[i] * 32767.0f);
                    std::fwrite(pcm, sizeof(pcm), 1, audioDump_);
                    audioDumpFrames_ += 800;
                    if (audioDumpFrames_ >= 48000u * 60u) std::fclose(audioDump_);
                }
            }
            if (++audioPumps_ % 300 == 0) {
                std::uint32_t voices = 0;
                float peak = 0.0f;
                std::uint64_t frames = 0, clipped = 0;
                if (sound.TakeSoftwareMixStatistics(voices, peak, frames, clipped)) {
                    char detail[160]{};
                    std::snprintf(detail, sizeof(detail), "max_voices=%u peak=%.3f clipped=%llu output_s=%.1f result=%d",
                        static_cast<unsigned>(voices), static_cast<double>(peak), static_cast<unsigned long long>(clipped),
                        static_cast<double>(frames) / 48000.0, static_cast<int>(result));
                    LogEvent("audio.mix", detail);
                    LogEvent("audio.voices", sound.DescribeSoftwareVoices().substr(0, 1500).c_str());
                }
            }
            return result;
        }
#endif
        return WORLD_AUDIO_OK;
    }
    WorldAudioResult CloseAudio(bSound& sound) override
    {
#ifndef _WIN32
        if (softwareAudio_) {
            softwareAudio_ = false;
            return sound.CloseSoftwareDevice();
        }
#endif
        return WORLD_AUDIO_OK;
    }

    int Width() const override { return 1280; }
    int Height() const override { return 720; }
    std::size_t AvailableMemory() const override { return 200u * 1024u * 1024u; }
    void ApplyDisplaySettings(int32_t, int32_t, bool, bool) override {}

    std::uint64_t Frames() const { return frames_; }

private:
    double seconds_;
    hp2::NativeFrameTiming::Clock::time_point nextFrame_{};
    std::array<bool, 2> menuInput_{};
    std::uint64_t frames_{};
    std::uint64_t scriptFrames_{};
    std::vector<std::uint32_t> frameMs_;
    bool scriptWaitsForNet_{std::getenv("HP2_INPUT_SCRIPT_NET") != nullptr};
    DrawAudit audit_;
    std::FILE* audioDump_{};
    std::uint32_t audioDumpFrames_{};
    bool softwareAudio_{};
    std::filesystem::path holdDirectory_;
    std::array<unsigned, 2> held_{};
    std::array<bool, 2> holdPresent_{};
    bool virtualClock_{};
    std::vector<std::pair<unsigned long long, hp2::platform::Ps2Button>> script_;
    unsigned long long loggedFrame_ = ~0ull;
    std::vector<hp2::platform::Ps2Button> menuSteps_;
    bool menuRepeatLast_ = false, menuPressing_ = false;
    // Written by RecordSessionEvent, which any thread may call.
    std::atomic<bool> raceRunning_{false};
    std::atomic<unsigned> statesSeen_{0};
    std::size_t menuIndex_ = 0;
    std::uint64_t menuPressStart_ = 0;
    unsigned menuStatesBefore_ = 0;
    hp2::NativeFrameTiming::Clock::time_point virtualNow_{};
    std::uint64_t audioPumps_{};
};

void SessionSink(const char* event, const char* detail) noexcept { LogEvent(event, detail); }

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <disc image> [seconds] [log file] [save dir]\n", argv[0]);
        return 2;
    }
    const std::filesystem::path data = argv[1];
    const double seconds = argc > 2 ? std::atof(argv[2]) : 60.0;
    const char* logPath = argc > 3 ? argv[3] : "nfshp2_headless.log";
    const std::filesystem::path saves = argc > 4 ? argv[4] : "headless_save";
    g_log = std::fopen(logPath, "w");
    std::filesystem::create_directories(saves);
    hp2::platform::BindSessionSink(SessionSink);
    LogEvent("session.start", "NFSHP2 headless host");

    int exitCode = 0;
    try {
        auto files = std::make_unique<hp2::GameResources>(data);
        HeadlessHost host(seconds);
        hp2::ApplicationRuntime application(*files, host, saves);
        LogEvent("startup.phase", "initialize_application");
        application.Initialize();
        application.SetDisplayOptions(1280, 720, true, true);
        LogEvent("startup.phase", "run_application");
        while (application.Tick()) {}
        LogEvent("startup.phase", "shutdown");
        application.Shutdown();
        char detail[64]{};
        std::snprintf(detail, sizeof(detail), "frames=%llu", static_cast<unsigned long long>(host.Frames()));
        LogEvent("session.end", detail);
    } catch (const std::exception& error) {
        LogEvent("session.fatal", error.what());
        std::fprintf(stderr, "fatal: %s\n", error.what());
        exitCode = 1;
    }
    hp2::platform::BindSessionSink(nullptr);
    if (g_log) std::fclose(g_log);
    return exitCode;
}
