#ifndef NFSHP2_NATIVE_RENDER_SETTINGS_HPP
#define NFSHP2_NATIVE_RENDER_SETTINGS_HPP

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace hp2 {
// The PC keeps finer scenery and vehicle meshes further away than the PS2 did, and the
// finest mesh of any building near the camera (Ecstasy.hpp: nativeSceneryDetailDistanceFactor,
// nativeVehicleDetailDistanceFactor, nativeSceneryHighDetailSurfaceDistance). The PS3 uses the
// PS2's own LOD thresholds instead: those meshes cost capture, lighting and draw time it lacks.
#if defined(__PPU__)
inline constexpr bool kOriginalLodDefault = true;
#else
inline constexpr bool kOriginalLodDefault = false;
#endif
struct NativeRenderSettings {
    float drawDistanceScale{1.0f};       // World views: 1..4 times authored visibility.
    bool maximumDetail{};
    bool originalLod{kOriginalLodDefault}; // PS2 LOD thresholds, no PC detail boost (above)
    std::int32_t reflections{},brightness{},contrast{100},gamma{100};
    float mirrorDistanceScale{1.0f};     // Rear view only: 0.5..4 times authored visibility.
};
inline NativeRenderSettings validateNativeRenderSettings(NativeRenderSettings value) noexcept
{
    value.drawDistanceScale=std::isfinite(value.drawDistanceScale) ?
        std::clamp(value.drawDistanceScale,1.0f,4.0f):1.0f;
    value.mirrorDistanceScale=std::isfinite(value.mirrorDistanceScale) ?
        std::clamp(value.mirrorDistanceScale,0.5f,4.0f):1.0f;
    return value;
}

// Configured on the application thread before a frame is built. Gather workers
// borrow these immutable settings for that frame; launcher edits apply at startup.
inline NativeRenderSettings nativeRenderSettingsStorage{};
inline void configureNativeRenderSettings(const NativeRenderSettings& value) noexcept
{
    nativeRenderSettingsStorage=validateNativeRenderSettings(value);
}
inline const NativeRenderSettings& nativeRenderSettings() noexcept
{
    return nativeRenderSettingsStorage;
}

// Host capability, not a user setting: false when the renderer cannot draw the six
// environment-cube faces (render targets 8..13), so the game does not build them.
inline bool nativeEnvironmentFacesSupported=true;
// Host capability: at most this many environment faces are rendered per frame (0 = no
// limit). Faces that are due but not rendered stay pending and are taken in turn, so a
// slow host refreshes the reflection gradually instead of rendering six extra views.
inline std::uint32_t nativeEnvironmentFaceBudget=0;
// Host setting: particles are culled on their centre only, as the PS2 did (PAL), instead of
// also keeping the quads whose centre is off screen but which still overlap it (the PC
// renderer clips those to the screen). Near the camera such quads are the largest (up to
// the authored 512-pixel cap scaled to the display), and in tyre smoke or dust the RSX
// cannot fill them; the PS3 renderer's rsx_debug c keeps them (an A/B). Atomic: that
// renderer sets it from its own thread.
#if defined(__PPU__)
inline std::atomic<bool> nativeParticleCenterCull{true};
#else
inline std::atomic<bool> nativeParticleCenterCull{false};
#endif
// The player's Graphics choice (NativeGraphicsMode::Performance), published by hosts that offer one
// (PS3: Options > Display > Graphics). Read by the renderer and the scene code each frame; it changes
// parts of the picture for frame rate, never the output resolution. Atomic: the menu sets it on the
// game thread, the PS3 renderer reads it on its own.
inline std::atomic<bool> nativeGraphicsPerformance{false};
// Host A/B switch (PS3 rsx_debug j): the scene jobs run on the calling thread only
// (NativeSceneEffectiveHardwareConcurrency reports one processor). Atomic: the PS3
// renderer sets it from its own thread.
inline std::atomic<bool> nativeSceneSerialJobs{false};
inline float nativeViewDistanceScale(std::int32_t viewId) noexcept
{
    return viewId==3 ? nativeRenderSettings().mirrorDistanceScale :
        viewId==1 || viewId==2 ? nativeRenderSettings().drawDistanceScale:1.0f;
}

} // namespace hp2
#endif
