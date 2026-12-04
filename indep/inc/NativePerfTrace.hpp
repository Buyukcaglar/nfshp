// Opt-in PS3 flight recorder. Records contain PPU timebase ticks, not milliseconds.
// Each lane has one producer; the collector never allocates or writes files in Record.
#pragma once

#include <cstdint>

namespace hp2::perf {

enum class Lane : std::uint32_t { Game = 0, Render = 1, Display = 2, Audio = 3 };
enum class Event : std::uint32_t {
    TickBegin = 1, TickEnd = 2,
    SimulationStepBegin = 3, SimulationStepEnd = 4, SimulationStepSchedule = 5,
    SimulationLagDiscard = 6, SceneContext = 7, SceneLifecycle = 8,
    SimulationClockReset = 9,
    CaptureBegin = 10, CaptureEnd = 11, SealBegin = 12, SealEnd = 13,
    ResourcesBegin = 14, ResourcesEnd = 15,
    HostSubmitBegin = 16, HostSubmitEnd = 17,
    WaitPriorRenderBegin = 18, WaitPriorRenderEnd = 19,
    WaitRetirementBegin = 20, WaitRetirementEnd = 21,
    GameCounters = 22, GameCountersMore = 23, MemorySnapshot = 24,
    AudioPumpBegin = 25, AudioPumpEnd = 26,
    VoiceDiagnosticsBegin = 27, VoiceDiagnosticsEnd = 28,
    HostDiagnosticsBegin = 29, HostDiagnosticsEnd = 30,
    ScreenshotRequested = 31, FlowServiceBegin = 32, FlowServiceEnd = 33,
    ScenePosition = 34, SceneWorkload = 35,
    AudioDecodeBegin = 36, AudioDecodeEnd = 37,
    RenderBegin = 100, RenderConfig = 101, RenderConfigHigh = 102,
    RenderBuilt = 103, RenderRetired = 104, RenderResourceBytes = 105,
    RenderGpuWaitBegin = 106, RenderGpuWaitEnd = 107, RenderCopyDone = 108,
    RenderEncodeEnd = 109, RenderEnd = 110, RenderSupply = 111,
    RenderGpuPointers = 112, RenderGpuSample = 113, RenderGpuCategory = 114,
    RenderParticleCoverage = 115, RenderGeometry = 116, RenderEvictionBytes = 117,
    FlipQueued = 118, FlipQueueVblank = 119, RenderReleaseBegin = 120, RenderReleaseEnd = 121,
    FlipShown = 200,
    AudioMix = 300, AudioUnderrun = 301,
};

#if defined(__PPU__) || defined(HP2_PERF_TRACE_TEST)
bool Enabled() noexcept;
std::uint64_t Now() noexcept;
std::uint64_t GameFrame() noexcept;
void AdvanceGameFrame() noexcept;
void Record(Lane lane, Event event, std::uint64_t frame,
            std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0) noexcept;
void RecordAt(Lane lane, Event event, std::uint64_t frame, std::uint64_t ticks,
              std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0) noexcept;
#else
inline bool Enabled() noexcept { return false; }
inline std::uint64_t Now() noexcept { return 0; }
inline std::uint64_t GameFrame() noexcept { return 0; }
inline void AdvanceGameFrame() noexcept {}
inline void Record(Lane, Event, std::uint64_t, std::uint32_t = 0,
                   std::uint32_t = 0, std::uint32_t = 0) noexcept {}
inline void RecordAt(Lane, Event, std::uint64_t, std::uint64_t, std::uint32_t = 0,
                     std::uint32_t = 0, std::uint32_t = 0) noexcept {}
#endif

} // namespace hp2::perf
