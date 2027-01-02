// PS3 bring-up profiler: time spent per frame in named sections of the game loop.
//
// HP2_PROFILE(section) opens a scope that adds its elapsed time, less the time of
// scopes nested in it, to that section's total. HP2_PROFILE_SWITCH(section) charges
// the innermost open scope's time so far to its section and continues it as another,
// which splits a long function into consecutive sections without new braces.
// The PS3 and PS Vita hosts log the totals as milliseconds per frame ("profile.ms"). On
// other platforms it compiles to nothing. Ticks: the PPU timebase on the PS3, microseconds
// of process time on the Vita (ProfileNow).
#pragma once

#include <atomic>
#include <cstdint>
#include "indep/inc/NativeRenderSettings.hpp"

namespace hp2 {

// Test switch, all platforms: from the green light the AI drives the player's car (the
// takeover the game makes at the finish line), so a measurement sees real play: a moving
// camera and traffic that is recycled. The hosts set it: HP2_AUTOPILOT (PC), the file
// USRDIR/autopilot.txt (PS3). It is read when a race starts. With two players it drives
// player one only; player two stays with the second pad (or its test input).
inline std::atomic<bool> testAutopilot{false};
// Test switch, all platforms: player one's race is finished this many seconds after the green
// light (0: off), as crossing the line does, so that leaving a race can be tested many times
// over. The hosts set it: HP2_FINISH_AFTER (PC), "finish SECONDS" in USRDIR/autopilot.txt (PS3).
inline std::atomic<std::uint32_t> testFinishAfter{0};
// Test switch, all platforms: a quick race picks its track and the player's car from this
// seed instead of the running random state (0: off), so two test runs race the same event.
// The seed is applied when the quick race starts, so whatever draws from that state before
// then (it is seeded from the clock at start-up) does not matter. The hosts set it: HP2_RACE_SEED (PC), the file USRDIR/race_seed.txt (PS3).
inline std::atomic<std::uint32_t> testRaceSeed{0};
// A/B switch, all platforms (PS3 rsx_debug y): catch-up captures that are never drawn do all
// of a capture's work again (as before run 69) instead of skipping particle projection and
// the race cars' geometry. Atomic: the PS3 renderer sets it from its own thread.
inline std::atomic<bool> testFullCatchUpCaptures{false};
// A/B switch, PS3 (rsx_debug m): the audio device lock also takes a std::mutex, which on the
// PS3 is an lv2 kernel mutex (a system call to lock and another to unlock): the lock's cost
// before run 72. The lock itself is now a lightweight mutex, which makes no system call
// unless another thread holds it.
inline std::atomic<bool> testAudioKernelLock{false};
// The PS3 software mixer's fast path (bsound NativeMixKernel.hpp, run 73). A/B switch
// (rsx_debug o): every span takes the general path, as before run 73. Check (rsx_debug A):
// every fast span is mixed both ways. The mixer counts its spans by path; audio.mix logs
// the fast share and, from the check, the largest difference of one output sample's
// contribution and the largest position drift (source frames) at the end of a fast run.
inline std::atomic<bool> testGeneralMixer{false};
inline std::atomic<bool> testMixerCheck{false};
inline std::atomic<std::uint64_t> mixerFastSpans{0}, mixerGeneralSpans{0}, mixerCheckedSpans{0};
inline std::atomic<std::uint32_t> mixerCheckWorstBits{0}, mixerCheckDriftBits{0}; // floats' bits

// Per-frame A/B, PS3 (rsx_debug X, run 77): frames alternate between variant 0 and variant 1,
// the test switches below apply to variant 1 frames only, and the profiler keeps the two
// variants' sections apart (profile.ms: variant 0, profile.ms_b: variant 1, each with its
// frames' mean time). Both variants then see the same scenes, which separate windows never
// do: neighbouring windows' sections differ by more than the few per cent a change makes.
// A frame's variant holds for all of its work: the game thread's from one hand-off to the
// next (AdvanceAbFrame), the renderer's from that frame's hand-off to the next one's
// (HoldAbVariant), and that of the workers either thread waits for meanwhile.
inline std::atomic<bool> hp2AbAlternate{false};
inline std::atomic<int> hp2AbVariantGlobal{0};

// A/B test switches, PS3, set by the renderer from rsx_debug letters: 0 off, 1 on, 2 on in
// variant 1 frames only (the letter together with X).
enum TestSwitch : int {
    kTestPlainAppend, // Z: PrepareAppend does nothing (NativeAppend.hpp), as before run 75
    kTestNoPrefetch,  // Y: no prefetch in strip visibility, strip capture or the texture pass (runs 75-76)
    kTestPlainRelease, // U: the frame's release without its light-context pass, as before run 78
    kTestNoMirror,    // Q: the rear-view mirror's view is not drawn (the mirror shows its last image)
    kTestNoEnvironment, // K: the environment map's cube views are not drawn (reflections show its last image)
    kTestEarlyRelease, // B: the frame's commands, posed strips and world polygons destroyed before retirement, as before run 83
    kTestPpuParticles, // J: particle projection on the PPU (scene jobs), as before run 86
    kTestParticleCheck, // F: particle projection on the SPUs and on the PPU, compared bit for bit (the PPU's is drawn)
    kTestNoDrawDigest, // I: the draw list built from the commands alone, as before run 88
    kTestDrawDigestCheck, // l: the draw list built with and without the SPUs' digests, compared (the latter is drawn)
    kTestPpuParticleStep, // S: the particle step on the PPU, as before run 107
    kTestParticleStepCheck, // s: the particle step on the SPUs and on the PPU, compared bit for bit (the PPU's is kept)
    kTestPerformance, // 0: Graphics: Performance whatever the player chose (GraphicsPerformance)
    // Vita only (test.txt names the switches, all on; see vita_main.cpp kTestSwitchNames):
    kTestFullSuperseded, // full_superseded: superseded captures walk every view's scenery, as before 8 Dec
    kTestNoOverlap,      // no_overlap: the game thread waits for the frame's retirement in SubmitFrame (as before 8 Dec)
    kTestOverlapCheck,   // overlap_check: overlap, and the frame's borrowed objects digested (gxm.overlap)
    kTestFixedStep,      // fixed_step: 1/60 s steps with catch-up, as before 17 Dec (sim.check runs compare with it)
    kTestUberShader,     // uber_shader: one fragment program for every draw state, as before 17 Dec
    kTestEvenStep,       // even_step: every step 2/60 s, taken at once: a seeded race is the same frames every run (race.py --bench)
    kTestSwitchCount
};
inline std::atomic<int> hp2TestModes[kTestSwitchCount]{};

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
    kProfileSound,            // soundUpdate (the host's audio pump is audio_pump)
    kProfileCapture,          // the rest of the display capture
    kProfileScenery,          // scenery render, all views
    kProfileSceneExtras,      // NIS, sun, skids, movers, driving line, light flares
    kProfileWorldObjects,     // world objects
    kProfileCars,             // car models
    kProfileParticles,        // particle projection
    kProfileAlphaAttach,      // AttachAlphaPolys
    kProfileSolidAttach,      // AttachSolidPolys
    kProfileSeal,             // frame seal
    kProfileSubmit,           // the render thread's Render, less its parts below (frame set-up, residents, flip)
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
    // The collision step, split (the rest stays in kProfileCollision):
    kProfileCollideCapture,   // physics cars captured (movement mode 1): their movement step
    kProfileCollideMovers,    // the other cars captured (traffic, cop, belt, mellow, ... movers)
    kProfileCollideObjects,   // breakable objects and munitions advanced (the same loop)
    kProfileCollideObsolete,  // obsolete pairs destroyed
    kProfileCollideFind,      // pairs found for dirty shapes (terrain and sweep)
    kProfileCollideQueue,     // a contact queued for every pair
    kProfileCollideResolve,   // contacts resolved, affected shapes re-paired
    kProfileCollideImpacts,   // expired impacts removed
    // carMovementCapture, split (the mover itself stays in col_capture or col_movers):
    kProfileCarPerformance,   // carMovementUpdateRacePerformance
    kProfileCarAfterMove,     // after the mover: recovery, collision windows, published state
    kProfileAudioPump,        // host PumpAudio: stream decode and audio commands (sound: soundUpdate)
    // Finer splits (run 68), each taken out of the section around it:
    kProfileParticleJobs,     // particle projection on the scene jobs (the owner's share and its wait)
    kProfileParticleAttach,   // projected particle groups attached to the frame
    kProfileModel,            // RenderModel: visible strips and their capture, every caller
    kProfileCarTextures,      // car scene textures (lights, damage)
    kProfileCarLights,        // car light contexts (body, wheels, brakes)
    kProfileCarFlares,        // car light flares
    kProfileCarShadows,       // car sun and road shadows
    kProfileCarDamage,        // DamageAbove (the damage display)
    kProfileAudioDecode,      // audio pump: cue, stream and music decode
    kProfileAudioLock,        // any thread waiting for the audio device lock (pump or mix)
    kProfileParticleSpawn,    // particle simulation: emitters (new particles) and the curve bases
    // The audio pump, split (run 73; the rest stays in kProfileAudioPump: the command loop and
    // the other commands):
    kProfileAudioRefill,      // file stream refills before the commands (decode excluded)
    kProfileAudioObserve,     // voice status observation (OBSERVE commands; refills inside it included)
    // RenderModel, split (run 74; the rest stays in kProfileModel: animation, lighting state,
    // texture bindings):
    kProfileModelVisible,     // visible strips (ecstasyDetermineVisibleStrips)
    kProfileModelCapture,     // the strips' capture into draw commands (CaptureStrip), every chunk
    // The game thread's frame hand-off (host SubmitFrame), until run 74 part of kProfileSubmit:
    // waiting for the render thread to finish the previous frame and to build and upload this one.
    kProfilePresent,
    // Scenery on the screen views, split (run 75; the paused-view reuse and the set-up before
    // the section list stay in kProfileScenery):
    kProfileSceneryWalk,      // sections, tree walk, LOD choice, extended-range dedupe
    kProfileSceneryPrepare,   // strip visibility and light contexts (scene jobs: the owner's share and wait)
    kProfileSceneryCapture,   // the draws' capture (their RenderModel time is in model)
    // The render thread's release of the frame before retirement (run 76, until then part of
    // kProfileCommands): EcstasyFrame::Complete, its draw commands, particle groups and posed
    // strips, and the texture animations. The game thread waits for it.
    kProfileRelease,
    // Skinned strips' copies posed by their bones (RenderModel, run 78; until then part of
    // kProfileModelCapture). The game thread's share only: posing in scene jobs is not timed.
    kProfileModelPose,
    // The render thread's release of the frame's commands, posed strips and world polygons
    // after the flip (run 83; until then before retirement, in kProfileRelease).
    kProfileReleaseLate,
    kProfileDrawListMerge,    // joining the draw list's two halves
    kProfileDrawListDigest,   // waiting for the SPUs after both halves (run 88)
    kProfileMovieDecode,      // movie frames decoded (MV3), inside menus_cam
    kProfileMovieRead,        // movie ring refills between decoded frames
    kProfileMovieHuffman,     // MV3 coefficient and vector decode (inside mv_decode)
    kProfileMovieBlocks,      // MV3 DC prediction, motion copies and inverse transforms (inside mv_decode)
    kProfileSectionCount
};

inline const char* const kProfileSectionNames[kProfileSectionCount] = {
    "tick", "sim", "traffic", "think", "drive", "prestep", "collide", "poststep", "interact",
    "fx_sim", "surface", "events", "inspect", "menus_cam", "sound", "capture", "scenery",
    "scene_extra", "objects", "cars", "fx_draw", "alpha", "solid", "seal", "submit", "drawlist",
    "dl_wait", "resources", "envmap", "upload", "textures", "commands",
    "sol_scan", "sol_chain", "sol_prio", "sol_order", "sol_perm", "sol_free",
    "col_capture", "col_movers", "col_objects", "col_obsolete", "col_find", "col_queue", "col_resolve", "col_impacts",
    "car_perf", "car_after", "audio_pump",
    "fx_jobs", "fx_attach", "model", "car_tex", "car_light", "car_flare", "car_shadow", "car_damage",
    "audio_decode", "audio_lock", "fx_spawn", "audio_refill", "audio_observe", "model_vis", "model_cap", "present",
    "scn_walk", "scn_prep", "scn_cap", "release", "model_pose", "release_late", "dl_merge", "dl_digest",
    "mv_decode", "mv_read", "mv_huff", "mv_blocks",
};

// Per-frame event counts beside the sections (profile.counts: mean and largest per frame).
enum ProfileCount : int {
    kCountParticles,          // particles visited by projection, every view
    kCountParticlesDrawn,     // particle quads projected
    kCountParticleGroups,     // particle groups visited
    kCountParticleJobs,       // projections handed to the scene jobs
    kCountCars,               // car appearances past their bounds test, every view
    kCountModels,             // RenderModel calls with visible strips
    kCountStrips,             // visible strips those calls captured
    kCountParticlesAdvanced,  // particles simulated (world and frame effects)
    kCountParticlesSpawned,   // particles emitted
    kCountSteps,              // logical updates run for the frame
    kCountCaptures,           // scene captures, superseded catch-up captures included
    kCountAudioLocks,         // audio device lock acquisitions, every thread
    kCountAudioRequests,      // audio commands the pump applied
    kCountPosedStrips,        // skinned strips posed (a copy each, every view)
    kCountSpuGroups,          // particle groups projected on the SPUs (run 86)
    kCountSpuFallbacks,       // views the SPUs gave back (the PPU projected them)
    kCountSpuMismatches,      // check (F): groups whose SPU and PPU results differ in any bit
    kCountSpuStepped,         // particles stepped on the SPUs (run 107)
    kCountSpuStepFallbacks,   // steps the SPUs gave back (the PPU stepped them)
    kCountSpuStepMismatches,  // check (s): particles whose SPU and PPU steps differ in any bit
    kCountSpuStepWalkTicks,   // timebase ticks (12.5 ns) of a gathering step's walk, of the SPUs' work
    kCountSpuStepRunTicks,    //   and the wait for it, and of the copy back
    kCountSpuStepBackTicks,
    kCountSpuStepHelped,      // of the stepped particles: those the game thread stepped meanwhile (run 109)
    kCountDigestCommands,     // draw commands built from an SPU digest (run 88)
    kCountDigestWaits,        // chunks the builder had to wait for
    kCountDigestMismatches,   // check (l): frames whose two draw lists differ
    kCountDigestMismatchWhere, // the first difference: 100 x the place + the command kind (draw_list.cpp)
    kCountDigestMismatchFields, // the first differing batch's fields (bits, draw_list.cpp)
    kCountDigestMismatchIndex,  // and its index
    kCountDigestMismatchBatches, kCountDigestMismatchVertices, kCountDigestMismatchResidents,
    kCountDigestMismatchEmpty,  // size differences + 100000 (draw_list.cpp)
    kCountDigestMismatchTriangles, kCountDigestMismatchTargets,
    kCountDigestMismatchA, kCountDigestMismatchB, kCountDigestMismatchNext,
    kCountDigestPackBad, kCountDigestPacked, // check: packed blocks that differ from their command (draw_list.cpp)
    kCountDigestPackBadHead, kCountDigestPackBadSize, kCountDigestPackBadData, kCountDigestPackBadWire,
    kCountDigestPackBadTail, kCountDigestPackBadStrip, kCountDigestPackBadParticle, kCountDigestPackBadPolygon,
    // Check (l) only: timebase ticks (12.5 ns on the PS3) of the digest path's parts, both threads.
    kCountDigestTicksState,   // eligibility and the batch's state
    kCountDigestTicksRaster,  // raster, depth range, scroll
    kCountDigestTicksShared,  // lighting and transform
    kCountDigestTicksEmit,    // the resident and the two appends
    kCountDigestTicksLoop,    // the rest of a digest command's loop iteration
    kCountDigestTicksGeneral, // commands built by the general path
    kCountDigestGeneral,      // their number
    kCountDigestTicksWait,    // waiting for chunks (not in the parts above)
    // kCountDigestTicksGeneral by the command's kind.
    kCountDigestTicksUi, kCountDigestTicksParticle, kCountDigestTicksWorldStrip, kCountDigestTicksWorldPolygon,
    kCountDigestTicksSolid, kCountDigestTicksOther,
    kCountDigestGeneralState, kCountDigestGeneralRaster, kCountDigestGeneralEmit, // the general path's parts
    kCountMovieFrames,        // movie frames decoded
    kCountMovieCatchUp,       // movie updates that decoded more than one frame
    // Strip visibility (ecstasyDetermineVisibleStrips, every caller and thread):
    kCountVisCalls,           // calls
    kCountVisBounds,          // strip bounds tests
    kCountVisInverses,        // general inverses for the angular (cone) test
    kCountMusicDry,           // audio pumps finding a music voice with nothing queued, its next chunk still decoding
    kCountCount
};

inline const char* const kProfileCountNames[kCountCount] = {
    "particles", "drawn", "groups", "fx_jobs", "cars", "models", "strips", "simulated", "spawned", "steps", "captures",
    "audio_locks", "audio_requests", "posed", "spu_groups", "spu_fallbacks", "spu_mismatch",
    "spu_stepped", "spu_step_back", "spu_step_bad", "sst_walk", "sst_run", "sst_back", "sst_helped",
    "digest_cmds", "digest_waits", "digest_mismatch", "digest_where", "digest_fields", "digest_index",
    "dgm_batches", "dgm_vertices", "dgm_residents", "dgm_empty",
    "dgm_tris", "dgm_targets", "dgm_a", "dgm_b", "dgm_next", "dgp_bad", "dgp_packed",
    "dgp_head", "dgp_size", "dgp_data", "dgp_wire", "dgp_tail", "dgp_strip", "dgp_particle", "dgp_polygon",
    "dg_state", "dg_raster", "dg_shared", "dg_emit", "dg_loop", "dg_general", "dg_gcmds", "dg_wait",
    "dgk_ui", "dgk_particle", "dgk_wstrip", "dgk_wpoly", "dgk_solid", "dgk_other",
    "dgg_state", "dgg_raster", "dgg_emit", "mv_frames", "mv_catchup",
    "vis_calls", "vis_bounds", "vis_inverses", "music_dry",
};

} // namespace hp2

#if defined(__PPU__) || defined(__vita__)
#include <atomic>
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#endif

namespace hp2 {

inline std::uint64_t ProfileNow() noexcept
{
#if defined(__PPU__)
    return __builtin_ppc_get_timebase();
#else
    return static_cast<std::uint64_t>(sceKernelGetProcessTimeWide());
#endif
}

// Per-frame A/B (see hp2AbAlternate). The variant this thread holds, -1: none (the frame the
// game thread works on).
inline int& AbVariantHeld() noexcept
{
    static thread_local int variant = -1;
    return variant;
}
// The variant of the frame this thread works on.
inline int AbVariant() noexcept
{
    const int held = AbVariantHeld();
    return held >= 0 ? held : hp2AbVariantGlobal.load(std::memory_order_relaxed);
}
// The profile's buckets (run 79): 0 and 1, the variants' counted frames; 2, superseded captures
// (catching up, no geometry), whatever their frame; 3, the first two frames of each block of
// alternating frames, which count for neither variant (see AdvanceAbFrame).
constexpr int kProfileBuckets = 4;
inline std::atomic<int> hp2AbBucketGlobal{0};
inline int& AbBucketHeld() noexcept
{
    static thread_local int bucket = -1;
    return bucket;
}
inline int& ProfileBucketOverride() noexcept
{
    static thread_local int bucket = -1;
    return bucket;
}
inline int ProfileBucket() noexcept
{
    const int forced = ProfileBucketOverride();
    if (forced >= 0) return forced;
    const int held = AbBucketHeld();
    return held >= 0 ? held : hp2AbBucketGlobal.load(std::memory_order_relaxed);
}
// The game thread, around one capture and its seal (after a switch that ends the section before
// it): a superseded capture's sections go to bucket 2.
// Also published for a sampling thread (the Vita's sample.txt): a superseded capture is running.
inline std::atomic<bool> hp2SupersededCaptureNow{false};
inline void ProfileSupersededCapture(bool superseded) noexcept
{
    ProfileBucketOverride() = superseded ? 2 : -1;
    hp2SupersededCaptureNow.store(superseded, std::memory_order_relaxed);
}
// The renderer, as it starts on a frame (the game thread waits in the hand-off): that frame's
// variant and bucket for all of its work, also once the game thread has moved on to the next frame.
inline void HoldAbVariant() noexcept
{
    AbVariantHeld() = hp2AbVariantGlobal.load(std::memory_order_relaxed);
    AbBucketHeld() = hp2AbBucketGlobal.load(std::memory_order_relaxed);
}
inline bool TestActive(TestSwitch which) noexcept
{
    const int mode = hp2TestModes[which].load(std::memory_order_relaxed);
    return mode == 1 || (mode == 2 && AbVariant() == 1);
}
// Graphics: Performance (NativeGraphicsMode, nativeGraphicsPerformance in NativeRenderSettings.hpp):
// the player's choice, or the 0 test switch for A/B runs.
inline bool GraphicsPerformance() noexcept
{
    return nativeGraphicsPerformance.load(std::memory_order_relaxed) || TestActive(kTestPerformance);
}
// Each variant's counted frames and their time (from one hand-off to the next).
inline std::atomic<std::uint64_t> hp2AbFrames[2]{}, hp2AbFrameTicks[2]{};
// The game thread, after each frame's hand-off: that frame counts for its bucket's variant, and
// the next one takes its variant and bucket. With X, blocks of eight frames alternate between the
// variants (run 79; every frame alternated in runs 77-78). A frame also waits for work of the two
// frames before it: the renderer's batch loop of the one before (when it is still running) and,
// through that loop's wait for the GPU, the GPU's work of the one before that. So a block's first
// two frames count for neither variant (bucket 3), and a variant's frames hold only its own work.
inline void AdvanceAbFrame() noexcept
{
    static std::uint64_t last = 0;
    static unsigned frames = 0;
    const std::uint64_t now = ProfileNow();
    const int bucket = hp2AbBucketGlobal.load(std::memory_order_relaxed);
    if (last && bucket < 2) {
        hp2AbFrames[bucket].fetch_add(1, std::memory_order_relaxed);
        hp2AbFrameTicks[bucket].fetch_add(now - last, std::memory_order_relaxed);
    }
    last = now;
    ++frames; // the next frame's number
    const bool alternate = hp2AbAlternate.load(std::memory_order_relaxed);
    const int variant = alternate ? static_cast<int>((frames >> 3) & 1u) : 0;
    hp2AbVariantGlobal.store(variant, std::memory_order_relaxed);
    hp2AbBucketGlobal.store(alternate && (frames & 7u) < 2 ? 3 : variant, std::memory_order_relaxed);
}

// Section totals, per profile bucket (bucket 0 only unless X alternates or a capture is superseded).
inline std::atomic<std::uint64_t> hp2ProfileTicks[kProfileBuckets][kProfileSectionCount]{};
inline std::atomic<std::uint64_t> hp2ProfileCounts[kCountCount]{};

// Section timing on or off (counters always count). Off by default on the PS Vita, where each
// clock read costs about 0.7 us and the scopes cost about 7 ms of a race frame (7 Dec: 113
// against 120 ms); the host turns it on for test runs (profile.txt). The PS3 reads its timebase.
inline std::atomic<bool> hp2ProfileEnabled{
#if defined(__vita__)
    false
#else
    true
#endif
};

// Section sampling (the PS Vita's sampler, sample.txt): the sampled thread (the game thread)
// publishes the section it is in, with no clock read; nothing is done while it is off.
inline std::atomic<bool> hp2SectionSampling{false};
inline std::atomic<int> hp2SampledSection{-1};
inline bool& ProfileSampledThread() noexcept
{
    static thread_local bool sampled = false;
    return sampled;
}

class ProfileScope final {
public:
    explicit ProfileScope(int section) noexcept : parent_(nullptr), section_(section), start_(0)
    {
        if (hp2SectionSampling.load(std::memory_order_relaxed) && ProfileSampledThread()) {
            sampled_ = true;
            previous_ = hp2SampledSection.load(std::memory_order_relaxed);
            hp2SampledSection.store(section, std::memory_order_relaxed);
        }
        if (!hp2ProfileEnabled.load(std::memory_order_relaxed)) return;
        active_ = true;
        parent_ = Current();
        start_ = ProfileNow();
        Current() = this;
    }
    ~ProfileScope()
    {
        if (sampled_) hp2SampledSection.store(previous_, std::memory_order_relaxed);
        if (!active_) return;
        const std::uint64_t total = ProfileNow() - start_;
        hp2ProfileTicks[ProfileBucket()][section_].fetch_add(total - children_, std::memory_order_relaxed);
        if (parent_) parent_->children_ += total;
        Current() = parent_;
    }
    static void Switch(int section) noexcept
    {
        if (hp2SectionSampling.load(std::memory_order_relaxed) && ProfileSampledThread())
            hp2SampledSection.store(section, std::memory_order_relaxed);
#if defined(__vita__)
        // The thread-local lookup costs 0.4 us there (bench.txt), off or not.
        if (!hp2ProfileEnabled.load(std::memory_order_relaxed)) return;
#endif
        auto* scope = Current();
        if (!scope) return;
        const std::uint64_t now = ProfileNow();
        hp2ProfileTicks[ProfileBucket()][scope->section_].fetch_add(now - scope->start_ - scope->children_,
            std::memory_order_relaxed);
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
    int previous_{-1};
    bool active_{}, sampled_{};
};

} // namespace hp2

#define HP2_PROFILE_JOIN2(a, b) a##b
#define HP2_PROFILE_JOIN(a, b) HP2_PROFILE_JOIN2(a, b)
#define HP2_PROFILE(section) ::hp2::ProfileScope HP2_PROFILE_JOIN(hp2ProfileScope, __LINE__)(section)
#define HP2_PROFILE_SWITCH(section) ::hp2::ProfileScope::Switch(section)
#define HP2_COUNT(counter, amount) \
    ::hp2::hp2ProfileCounts[counter].fetch_add(static_cast<std::uint64_t>(amount), std::memory_order_relaxed)
#else
namespace hp2 {
inline int AbVariant() noexcept { return 0; }
inline void HoldAbVariant() noexcept {}
inline void AdvanceAbFrame() noexcept {}
inline void ProfileSupersededCapture(bool) noexcept {}
inline bool TestActive(TestSwitch which) noexcept
{
    return hp2TestModes[which].load(std::memory_order_relaxed) == 1;
}
inline bool GraphicsPerformance() noexcept
{
    return nativeGraphicsPerformance.load(std::memory_order_relaxed) || TestActive(kTestPerformance);
}
} // namespace hp2
#define HP2_PROFILE(section) ((void)0)
#define HP2_PROFILE_SWITCH(section) ((void)0)
#define HP2_COUNT(counter, amount) ((void)0)
#endif
