// PS3 bring-up profiler: time spent per frame in named sections of the game loop.
//
// HP2_PROFILE(section) opens a scope that adds its elapsed time, less the time of
// scopes nested in it, to that section's total. HP2_PROFILE_SWITCH(section) charges
// the innermost open scope's time so far to its section and continues it as another,
// which splits a long function into consecutive sections without new braces.
// The PS3 host logs the totals as milliseconds per frame ("profile.ms"). On other
// platforms it compiles to nothing.
#pragma once

#include <cstdint>

namespace hp2 {

enum ProfileSection : int {
    kProfileTick,             // the rest of ApplicationRuntime::Tick
    kProfileSimulation,       // the rest of the logical update (input, replay, clocks)
    kProfileTrafficPursuit,   // traffic scheduler, pursuit pre-think
    kProfileThink,            // driver think for every car
    kProfileDrive,            // carDrive for every car
    kProfilePreStep,          // car frame pre-step
    kProfileCollision,        // participants and collision system step
    kProfilePostStep,         // car frame post-step
    kProfileInteraction,      // interaction setup and feedback
    kProfileParticleAdvance,  // world particle simulation
    kProfileSurfaceEffects,   // surface effects near the player
    kProfileEventsRace,       // events, car list sort, players, race frame
    kProfileInspect,          // per-step state inspection
    kProfileMenusCameras,     // menus, presentation, camera movers
    kProfileSound,            // sound update and audio pump
    kProfileCapture,          // the rest of the display capture
    kProfileScenery,          // scenery render, all views
    kProfileSceneExtras,      // NIS, sun, skids, movers, driving line, light flares
    kProfileWorldObjects,     // world objects
    kProfileCars,             // car models
    kProfileParticles,        // particle projection
    kProfileAlphaAttach,      // AttachAlphaPolys
    kProfileSolidAttach,      // AttachSolidPolys
    kProfileSeal,             // frame seal
    kProfileSubmit,           // the rest of SubmitFrame (RSX)
    kProfileDrawList,         // draw list build (main thread's part)
    kProfileDrawListWait,     // waiting for the draw list worker half
    kProfileResources,        // frame resource service
    kProfileEnvironment,      // environment map views
    kProfileUpload,           // RSX: geometry copy into RSX memory
    kProfileTextures,         // RSX: texture resolve and upload
    kProfileCommands,         // RSX: batch state and draw commands
    // AttachSolidPolys, split (the rest stays in kProfileSolidAttach):
    kProfileSolidScan,        // alpha packets moved out
    kProfileSolidChains,      // texture chains per target
    kProfileSolidPriorities,  // priority lists and linked-texture anchors
    kProfileSolidOrder,       // chain walk into the order
    kProfileSolidPermute,     // commands moved into that order
    kProfileSolidTeardown,    // scratch containers destroyed
    kProfileSectionCount
};

inline const char* const kProfileSectionNames[kProfileSectionCount] = {
    "tick", "sim", "traffic", "think", "drive", "prestep", "collide", "poststep", "interact",
    "fx_sim", "surface", "events", "inspect", "menus_cam", "sound", "capture", "scenery",
    "scene_extra", "objects", "cars", "fx_draw", "alpha", "solid", "seal", "submit", "drawlist",
    "dl_wait", "resources", "envmap", "upload", "textures", "commands",
    "sol_scan", "sol_chain", "sol_prio", "sol_order", "sol_perm", "sol_free",
};

} // namespace hp2

#if defined(__PPU__)
#include <atomic>

namespace hp2 {

inline std::atomic<std::uint64_t> hp2ProfileTicks[kProfileSectionCount]{};

class ProfileScope final {
public:
    explicit ProfileScope(int section) noexcept : parent_(Current()), section_(section), start_(__builtin_ppc_get_timebase())
    {
        Current() = this;
    }
    ~ProfileScope()
    {
        const std::uint64_t total = __builtin_ppc_get_timebase() - start_;
        hp2ProfileTicks[section_].fetch_add(total - children_, std::memory_order_relaxed);
        if (parent_) parent_->children_ += total;
        Current() = parent_;
    }
    static void Switch(int section) noexcept
    {
        auto* scope = Current();
        if (!scope) return;
        const std::uint64_t now = __builtin_ppc_get_timebase();
        hp2ProfileTicks[scope->section_].fetch_add(now - scope->start_ - scope->children_, std::memory_order_relaxed);
        if (scope->parent_) scope->parent_->children_ += now - scope->start_;
        scope->start_ = now;
        scope->children_ = 0;
        scope->section_ = section;
    }
    ProfileScope(const ProfileScope&) = delete;
    ProfileScope& operator=(const ProfileScope&) = delete;

private:
    static ProfileScope*& Current() noexcept
    {
        static thread_local ProfileScope* current = nullptr;
        return current;
    }
    ProfileScope* parent_;
    int section_;
    std::uint64_t start_;
    std::uint64_t children_{};
};

} // namespace hp2

#define HP2_PROFILE_JOIN2(a, b) a##b
#define HP2_PROFILE_JOIN(a, b) HP2_PROFILE_JOIN2(a, b)
#define HP2_PROFILE(section) ::hp2::ProfileScope HP2_PROFILE_JOIN(hp2ProfileScope, __LINE__)(section)
#define HP2_PROFILE_SWITCH(section) ::hp2::ProfileScope::Switch(section)
#else
#define HP2_PROFILE(section) ((void)0)
#define HP2_PROFILE_SWITCH(section) ((void)0)
#endif
