// PS Vita host: process entry, game-data lookup, input, pacing and the session log.
//
// Stage 2: pictures through the GXM renderer (src/render/gxm). When GXM or its shaders
// are unavailable (for example in an emulator without the shader compiler and without
// bundled shaders) the host runs headless: frames are retired and paced to vblank.
// Sound: the bSound software mixer through sceAudioOut. Everything the engine reports goes to ux0:data/nfshp2/nfshp2.log.
#include "indep/inc/Flags.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "src/host/vita/vita_pgo.hpp"
#include "indep/inc/NativeProfile.hpp"
#include "indep/inc/NativeRenderSettings.hpp"
#include "bsound/include/bSound.h"
#include "bware/inc/bFile.hpp"
#include "bware/inc/bWare.hpp"
#include "src/render/gxm/gxm_device.hpp"
#include "indep/src/MoviePlayer/DCTImage.h"

#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/touch.h>

#include <malloc.h>
#include <sys/stat.h>

#include <algorithm>
#include <map>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Memory and stack budget for the process. The heap is sized below the standard
// application budget; the session log records what is left so it can be tuned.
extern "C" {
unsigned int _newlib_heap_size_user = 224u * 1024u * 1024u;
unsigned int sceUserMainThreadStackSize = 2u * 1024u * 1024u;
}

namespace {

constexpr const char* kDataDirectory = "ux0:data/nfshp2";
constexpr const char* kLogFile = "ux0:data/nfshp2/nfshp2.log";
constexpr const char* kErrorFile = "ux0:data/nfshp2/nfshp2_error.txt";
// Test switches, as on the PS3 (tools/vita/console.py writes and removes them):
// while autopilot.txt exists the AI drives the player's car from the next green light;
// a number in race_seed.txt seeds the quick race's track and car picks (hp2::testRaceSeed);
// while test_hold.txt exists game port 0 also holds the buttons and stick values it names,
// e.g. "cross r1 lx=0" (Ps2Button names; rx=/ry=/lx=/ly= 0..255). Read every 30 frames
// (the switches) and every 5 input polls (the held input).
constexpr const char* kAutopilotFile = "ux0:data/nfshp2/autopilot.txt";
constexpr const char* kRaceSeedFile = "ux0:data/nfshp2/race_seed.txt";
constexpr const char* kTestHoldFile = "ux0:data/nfshp2/test_hold.txt";
// Test switch: while this file exists, a stall of 5 s ends the process with a fault, so the
// system writes a core dump with every thread's registers (tools/vita/coredump.py shows
// where each one is).
constexpr const char* kStallDumpFile = "ux0:data/nfshp2/stall_dump.txt";
// Test switch: a number in movie_threads.txt replaces kMovieDecodeThreads (read at start).
constexpr const char* kMovieThreadsFile = "ux0:data/nfshp2/movie_threads.txt";
// Test switch, read at start: while serial_jobs.txt exists the scene jobs run on the game
// thread alone (hp2::nativeSceneSerialJobs), for an A/B against the three cores.
constexpr const char* kSerialJobsFile = "ux0:data/nfshp2/serial_jobs.txt";
// Test switch, read when the sound opens: while audio_default_priority.txt exists the mixer
// thread keeps the default priority, as before 18 Dec (an A/B for the audio.mix figures).
constexpr const char* kAudioDefaultPriorityFile = "ux0:data/nfshp2/audio_default_priority.txt";
constexpr const char* kAudioDumpFile = "ux0:data/nfshp2/audio_dump.txt";
// A test switch: the output level in dB (e.g. -6), read when the sound opens; absent: 0 dB.
constexpr const char* kAudioGainFile = "ux0:data/nfshp2/audio_gain.txt";
// Test switch, read at start: while bounds_check.txt exists every bounds test runs both ways
// (NEON and scalar, ecstasyClassifyBounds) and gxm.stats counts the disagreements.
constexpr const char* kBoundsCheckFile = "ux0:data/nfshp2/bounds_check.txt";
// Test switch, read at start: while cpu_strips.txt exists, solid strips stay on the CPU path
// instead of the resident one (GxmDevice::Create), for an A/B.
constexpr const char* kCpuStripsFile = "ux0:data/nfshp2/cpu_strips.txt";
// Test switch, read at start: while serial_render.txt exists, the GXM commands are built on
// the game thread (no render thread), for an A/B.
constexpr const char* kSerialRenderFile = "ux0:data/nfshp2/serial_render.txt";
// Extra threads decoding movie frames with the game thread (rows of macroblocks, the RGBA
// conversion): the intro's 512x256 frames take about 30 ms on one core, more than a frame
// of a 30 frames-a-second movie. Same pixels for every count.
constexpr int kMovieDecodeThreads = 2;
constexpr int kDisplayWidth = 960;
constexpr int kDisplayHeight = 544;

// ---------------------------------------------------------------- session log
// Buffered; the watchdog thread (main) flushes it four times a second, so logging never
// stalls frames and a hang or a crash loses at most the last quarter second.
class VitaLog final {
public:
    VitaLog()
    {
        file_ = std::fopen(kLogFile, "w");
        if (file_) std::setvbuf(file_, nullptr, _IOFBF, 64 * 1024);
        started_ = std::chrono::steady_clock::now();
    }
    ~VitaLog()
    {
        if (file_) std::fclose(file_);
    }
    void Write(const char* event, const char* detail) noexcept
    {
        if (!file_) return;
        const auto now = std::chrono::steady_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count();
        std::lock_guard<std::mutex> lock(mutex_);
        std::fprintf(file_, "%8lld %s %s\n", static_cast<long long>(ms), event ? event : "?", detail ? detail : "");
    }
    void Flush() noexcept
    {
        if (!file_) return;
        std::lock_guard<std::mutex> lock(mutex_);
        std::fflush(file_);
    }

private:
    std::FILE* file_{};
    std::mutex mutex_;
    std::chrono::steady_clock::time_point started_{};
};

VitaLog* g_log{};

// Progress counters of the host's entry points, for the watchdog's stall report.
std::atomic<std::uint64_t> g_frames{0}, g_inputPolls{0}, g_audioGrains{0};

void LogEvent(const char* event, const char* detail) noexcept
{
    if (g_log) g_log->Write(event, detail);
}

// Test switch file, read at start: test.txt names the A/B test switches to turn on (TestActive
// in NativeProfile.hpp), separated by spaces, commas or new lines. Unknown names are logged.
constexpr const char* kTestFile = "ux0:data/nfshp2/test.txt";
constexpr std::pair<const char*, hp2::TestSwitch> kTestSwitchNames[] = {
    {"full_superseded", hp2::kTestFullSuperseded},
    {"no_overlap", hp2::kTestNoOverlap},
    {"overlap_check", hp2::kTestOverlapCheck},
    {"fixed_step", hp2::kTestFixedStep},
    {"uber_shader", hp2::kTestUberShader},
    {"even_step", hp2::kTestEvenStep},
};

void ReadTestSwitches()
{
    std::FILE* file = std::fopen(kTestFile, "rb");
    if (!file) return;
    char text[512]{};
    const auto size = std::fread(text, 1, sizeof(text) - 1, file);
    std::fclose(file);
    text[size] = 0;
    for (char* token = std::strtok(text, " ,\r\n\t"); token; token = std::strtok(nullptr, " ,\r\n\t")) {
        bool known = false;
        for (const auto& [name, which] : kTestSwitchNames)
            if (!std::strcmp(token, name)) {
                hp2::hp2TestModes[which].store(1, std::memory_order_relaxed);
                known = true;
            }
        LogEvent(known ? "test.switch" : "test.unknown", token);
    }
}

void LogMemory(const char* when)
{
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof(info);
    char detail[160]{};
    // newlib reserves its whole heap at start, so the system's free figure stays put;
    // the heap's own statistics show what the game really uses.
    const struct mallinfo heap = mallinfo();
    const int systemOk = sceKernelGetFreeMemorySize(&info) >= 0;
    std::snprintf(detail, sizeof(detail),
        "when=%s heap_used_kb=%u heap_peak_arena_kb=%u heap_size_kb=%u user_free_kb=%d cdram_free_kb=%d",
        when, static_cast<unsigned>(heap.uordblks / 1024), static_cast<unsigned>(heap.arena / 1024),
        _newlib_heap_size_user / 1024, systemOk ? info.size_user / 1024 : -1, systemOk ? info.size_cdram / 1024 : -1);
    LogEvent("memory", detail);
}

// ---------------------------------------------------------------- input
// Vita buttons in the PS2 pad's layout. The PS TV and paired DualShock controllers report
// L2/R2/L3/R3 through the extended sampling call. The Vita itself has no such buttons, but
// every controller layout of the game needs them (gear shifts on L2/R2, the horn and Hot
// Pursuit actions on R3, Triangle + L2/R2), so the rear touchpad stands in for them: its
// upper left and right quarters are L2 and R2, its lower quarters L3 and R3.
void MapRearTouch(hp2::platform::ControllerState& state)
{
    using hp2::platform::Ps2Button;
    static SceTouchPanelInfo panel{};
    static bool ready = false;
    if (!ready) {
        sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &panel);
        if (panel.maxAaX <= panel.minAaX || panel.maxAaY <= panel.minAaY) {
            panel.minAaX = 0; panel.maxAaX = 1919; panel.minAaY = 108; panel.maxAaY = 889;
        }
        ready = true;
    }
    SceTouchData touch{};
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &touch, 1) < 1) return;
    const int middleX = (panel.minAaX + panel.maxAaX) / 2, middleY = (panel.minAaY + panel.maxAaY) / 2;
    for (unsigned i = 0; i < touch.reportNum && i < SCE_TOUCH_MAX_REPORT; ++i) {
        const bool right = touch.report[i].x >= middleX, lower = touch.report[i].y >= middleY;
        hp2::platform::SetButton(state, lower ? (right ? Ps2Button::R3 : Ps2Button::L3) : (right ? Ps2Button::R2 : Ps2Button::L2),
            true);
    }
}

void MapButtons(unsigned buttons, hp2::platform::ControllerState& state)
{
    using hp2::platform::Ps2Button;
    struct Mapping { unsigned vita; Ps2Button ps2; };
    static constexpr Mapping kMap[] = {
        {SCE_CTRL_SELECT, Ps2Button::Select}, {SCE_CTRL_L3, Ps2Button::L3},       {SCE_CTRL_R3, Ps2Button::R3},
        {SCE_CTRL_START, Ps2Button::Start},   {SCE_CTRL_UP, Ps2Button::Up},       {SCE_CTRL_RIGHT, Ps2Button::Right},
        {SCE_CTRL_DOWN, Ps2Button::Down},     {SCE_CTRL_LEFT, Ps2Button::Left},   {SCE_CTRL_L2, Ps2Button::L2},
        {SCE_CTRL_R2, Ps2Button::R2},         {SCE_CTRL_L1, Ps2Button::L1},       {SCE_CTRL_R1, Ps2Button::R1},
        {SCE_CTRL_TRIANGLE, Ps2Button::Triangle}, {SCE_CTRL_CIRCLE, Ps2Button::Circle},
        {SCE_CTRL_CROSS, Ps2Button::Cross},   {SCE_CTRL_SQUARE, Ps2Button::Square},
    };
    for (const auto& m : kMap)
        if (buttons & m.vita) hp2::platform::SetButton(state, m.ps2, true);
}

// ---------------------------------------------------------------- host
class VitaHost final : public hp2::NativeApplicationHost {
public:
    // The test switches are files on ux0; opening one takes long enough to show in a race at
    // 60 input polls a second. A thread of their own reads them (every 100 ms; the others every
    // 500 ms) and publishes the held input as one word, so the game thread does no file IO.
    VitaHost() : switchThread_([this] { SwitchLoop(); }) {}
    ~VitaHost() override
    {
        switchRunning_ = false;
        if (switchThread_.joinable()) switchThread_.join();
    }
    bool PollEvents() override { return true; }
    // As on the PS3: race steps can take longer than 1/60 s here; at most 4 steps of debt are
    // kept, so a slow stretch slows the game down instead of starving presentation (without it,
    // the race showed no frame for 5 s and more while the steps caught up).
    hp2::NativeFrameTiming::Clock::duration MaximumSimulationLag() const noexcept override
    {
        return std::chrono::microseconds(66667);
    }
    // The PS2's own pacing: one step a picture, up to 3/60 s long. With 1/60 s steps a 100 ms
    // race frame carried 5 steps and 4 captures nobody saw.
    std::uint32_t MaximumStepIntervals() const noexcept override
    {
        return hp2::TestActive(hp2::kTestFixedStep) ? 1 : 3;
    }
    bool RuntimePublishesVideoBlanks() const noexcept override { return true; }
    void RecordSessionEvent(const char* event, const char* detail) noexcept override { LogEvent(event, detail); }

    void WaitUntil(hp2::NativeFrameTiming::Clock::time_point deadline) override
    {
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (deadline <= now) return;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        sceKernelDelayThread(static_cast<SceUInt>(us > 100000 ? 100000 : us));
    }

    void SetMenuInput(std::array<bool, 2> menu, bool, bool) noexcept override { menuInput_ = menu[0]; }

    int32_t ReadInput(int32_t port, JoystickControls& destination) override
    {
        if (port != 0) return 0;
        g_inputPolls.fetch_add(1, std::memory_order_relaxed);
        SceCtrlData pad{};
        const int ext2 = sceCtrlPeekBufferPositiveExt2(0, &pad, 1);
        int plain = 0;
        if (ext2 < 0 && (plain = sceCtrlPeekBufferPositive(0, &pad, 1)) < 0) return 0;
        hp2::platform::ControllerState state;
        state.connected = true;
        MapButtons(pad.buttons, state);
        MapRearTouch(state);
        state.sticks = {pad.rx, pad.ry, pad.lx, pad.ly};
        LogPad(pad, ext2, plain, state.held);
        const std::uint64_t held = heldInput_.load(std::memory_order_relaxed);
        if (held >> 63) {
            for (unsigned button = 0; button < 16; ++button)
                if (held & (1u << button))
                    hp2::platform::SetButton(state, static_cast<hp2::platform::Ps2Button>(button), true);
            for (std::size_t stick = 0; stick < 4; ++stick) {
                const auto value = static_cast<unsigned>((held >> (16 + 9 * stick)) & 511u);
                if (value) state.sticks[stick] = static_cast<std::uint8_t>(value - 1);
            }
        }
        destination = hp2::platform::NativeScannerControls(state);
        destination.nativeHostInput = 1;
        destination.nativeMenuInput = menuInput_ ? 1 : 0;
        return 1;
    }
    void SetRumble(int32_t, uint8_t, uint8_t) override {}

    // input.pad: what the physical controls read (sticks, buttons, the mapped PS2 buttons with
    // the rear touchpad), at most twice a second while a stick is off centre or a button is
    // down, and once when they come back: a session's log shows whether the stick reached the game.
    void LogPad(const SceCtrlData& pad, int ext2, int plain, std::uint16_t held)
    {
        const auto off = [](unsigned char v) { return v < 112 || v > 144; };
        const bool active = off(pad.lx) || off(pad.ly) || off(pad.rx) || off(pad.ry) || pad.buttons || held;
        const auto now = std::chrono::steady_clock::now();
        if (!active && !padActive_) return;
        if (active && padActive_ && now - lastPadLog_ < std::chrono::milliseconds(500)) return;
        padActive_ = active;
        lastPadLog_ = now;
        char detail[128];
        std::snprintf(detail, sizeof(detail), "lx=%u ly=%u rx=%u ry=%u buttons=%08x held=%04x ext2=0x%x plain=0x%x",
            pad.lx, pad.ly, pad.rx, pad.ry, pad.buttons, held, static_cast<unsigned>(ext2), static_cast<unsigned>(plain));
        LogEvent("input.pad", detail);
    }

    // The shared draw list follows the frame's draw order; Seal need not move the commands.
    bool ConsumesDrawOrder() const noexcept override { return true; }
    bool SubmitRetiresLater() const noexcept override { return device_ && device_->DeferredRetirement(); }
    void SettleSubmittedFrame() override
    {
        if (device_) device_->WaitRetired();
    }
    void SubmitFrame(hp2::EcstasyFrame& frame) override
    {
        if (device_) {
            device_->Render(frame);  // retires the frame and presents on vblank
        } else {
            // Headless: retire the capture as a presenter would and pace to the display.
            frame.MarkSubmitted();
            frame.Complete();
            sceDisplayWaitVblankStart();
        }
        ++frames_;
        g_frames.store(frames_, std::memory_order_relaxed);
        // Every 300 frames, or every 5 s when frames are slow (races while the port is young).
        const auto profileNow = std::chrono::steady_clock::now();
        if ((frames_ % 300) == 0 || profileNow - profileStart_ >= std::chrono::seconds(5)) LogProfile();
        if ((frames_ % 600) == 0) {
            LogMemory("frame");
            if (g_log) g_log->Flush();
        }
    }

    // The HUD's frame rate (Show FPS) counts the presentations accepted since the last read.
    // Every frame handed to the GXM device is drawn and shown (none dropped), so each submitted
    // frame is one presentation; without this the HUD showed "--" (as on the PS3 before).
    bool ReadRenderStatistics(hp2::EcstasyVulkanFrameStatistics& result) const noexcept override
    {
        if (!device_) return false;
        result = {};
        result.submittedFrame = frames_;
        result.presentationTarget = true;
        result.presentAccepted = frames_ != 0;
        return true;
    }

    WorldAudioResult OpenAudio(bSound& sound) override
    {
        const auto result = sound.OpenSoftwareDevice();
        if (result != WORLD_AUDIO_OK) {
            LogEvent("audio.device", sound.SoftwareFailure().reason.c_str());
            return result;
        }
        // Main port: 48 kHz stereo, 256-frame grains; the blocking output call paces the thread.
        audioPort_ = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, kAudioGrain, bSound::SoftwareOutputRate,
            SCE_AUDIO_OUT_MODE_STEREO);
        if (audioPort_ < 0) {
            LogEvent("audio.device", "operation=open result=no_output_port");
            const auto closed = sound.CloseSoftwareDevice();
            return closed != WORLD_AUDIO_OK ? closed : WORLD_AUDIO_NO_OUTPUT_DEVICE;
        }
        audioRunning_ = true;
        audioThread_ = std::thread([this, &sound] {
            // Every other thread runs at the default priority, and the kernel does not share a
            // core between threads of one priority: with the scene jobs, the render thread and
            // the game thread busy on all three cores the mixer missed its 5.3 ms grains
            // (crackling music and movie sound). It sleeps in sceAudioOutOutput most of the time.
            const int before = sceKernelGetThreadCurrentPriority();
            int changed = 0;
            if (struct stat st{}; ::stat(kAudioDefaultPriorityFile, &st) != 0) changed = sceKernelChangeThreadPriority(0, kAudioPriority);
            char detail[96];
            std::snprintf(detail, sizeof(detail), "before=%d after=%d result=0x%x", before,
                sceKernelGetThreadCurrentPriority(), static_cast<unsigned>(changed));
            LogEvent("audio.priority", detail);
            std::vector<float> mixed(kAudioGrain * 2);
            // sceAudioOutOutput returns once the port has taken the buffer, while the hardware
            // is still reading it: mixing the next grain into the same buffer overwrote samples
            // still playing (harsh treble and crackle on the Vita only). Two buffers, alternated.
            std::vector<std::int16_t> pcmBuffers[2] = {std::vector<std::int16_t>(kAudioGrain * 2),
                std::vector<std::int16_t>(kAudioGrain * 2)};
            unsigned pcmIndex = 0;
            // audio_dump.txt (read when the sound opens): the first 60 s of the output, 16-bit
            // stereo at 48 kHz, written to audio_dump.raw once complete (headless: HP2_AUDIO_DUMP).
            std::vector<std::int16_t> dump;
            if (struct stat st{}; ::stat(kAudioDumpFile, &st) == 0) dump.reserve(48000u * 60u * 2u);
            const bool dumping = dump.capacity() != 0;
            float outputScale = 32767.0f;
            if (std::FILE* file = std::fopen(kAudioGainFile, "r")) {
                float db = 0.0f;
                if (std::fscanf(file, "%f", &db) == 1 && db <= 0.0f && db >= -40.0f)
                    outputScale = 32767.0f * std::pow(10.0f, db / 20.0f);
                std::fclose(file);
                char gain[64];
                std::snprintf(gain, sizeof(gain), "db=%.1f scale=%.0f", db, outputScale);
                LogEvent("audio.gain", gain);
            }
            auto returned = sceKernelGetProcessTimeWide();
            while (audioRunning_) {
                const auto start = sceKernelGetProcessTimeWide();
                sound.MixSoftwareDevice(mixed.data(), kAudioGrain);
                auto& pcm = pcmBuffers[pcmIndex];
                pcmIndex ^= 1u;
                for (std::size_t i = 0; i < mixed.size(); ++i)
                    pcm[i] = static_cast<std::int16_t>(std::clamp(mixed[i] * outputScale, -32768.0f, 32767.0f));
                if (dumping && dump.size() < dump.capacity()) {
                    dump.insert(dump.end(), pcm.begin(), pcm.end());
                    if (dump.size() >= dump.capacity()) {
                        if (std::FILE* file = std::fopen("ux0:data/nfshp2/audio_dump.raw", "wb")) {
                            std::fwrite(dump.data(), sizeof(std::int16_t), dump.size(), file);
                            std::fclose(file);
                        }
                        LogEvent("audio.dump", "written");
                    }
                }
                const auto mixedAt = sceKernelGetProcessTimeWide();
                sceAudioOutOutput(audioPort_, pcm.data());
                const auto now = sceKernelGetProcessTimeWide();
                // A grain is 5333 us; one that comes back more than 1.5 grains after the last
                // one left the port without data for a while.
                const auto mixUs = static_cast<std::uint32_t>(mixedAt - start);
                const auto gapUs = static_cast<std::uint32_t>(now - returned);
                returned = now;
                if (mixUs > audioMixMaxUs_.load(std::memory_order_relaxed)) audioMixMaxUs_.store(mixUs, std::memory_order_relaxed);
                if (gapUs > audioGapMaxUs_.load(std::memory_order_relaxed)) audioGapMaxUs_.store(gapUs, std::memory_order_relaxed);
                if (gapUs > kAudioGrainUs * 3 / 2) audioLateGrains_.fetch_add(1, std::memory_order_relaxed);
                g_audioGrains.fetch_add(1, std::memory_order_relaxed);
            }
        });
        LogEvent("audio.device", "operation=open result=0 route=sceAudioOut_48k_stereo");
        return WORLD_AUDIO_OK;
    }
    WorldAudioResult PumpAudio(bSound& sound) override
    {
        if (hp2::vita::PgoEnabled()) {
            // A PGO training build writes its counters every 20 s (and at exit): a run stopped
            // at any point leaves a profile of what it ran.
            const auto now = std::chrono::steady_clock::now();
            if (now - lastPgoDump_ >= std::chrono::seconds(20)) {
                lastPgoDump_ = now;
                DumpPgo();
            }
        }
        const auto result = sound.PumpSoftwareDevice();
        // audio.mix every 5 s: the largest output sample, the samples clipped at full scale,
        // the slowest mix of one grain, the longest time between two grains and the late ones.
        if (const auto now = std::chrono::steady_clock::now(); now - lastAudioLog_ >= std::chrono::seconds(5)) {
            lastAudioLog_ = now;
            std::uint32_t voices = 0;
            float peak = 0.0f;
            std::uint64_t frames = 0, clipped = 0;
            if (sound.TakeSoftwareMixStatistics(voices, peak, frames, clipped)) {
                char detail[200];
                std::snprintf(detail, sizeof(detail),
                    "max_voices=%u peak=%.3f clipped=%llu mix_max_us=%u gap_max_us=%u late_grains=%u output_s=%.1f",
                    static_cast<unsigned>(voices), static_cast<double>(peak), static_cast<unsigned long long>(clipped),
                    static_cast<unsigned>(audioMixMaxUs_.exchange(0)), static_cast<unsigned>(audioGapMaxUs_.exchange(0)),
                    static_cast<unsigned>(audioLateGrains_.exchange(0)), static_cast<double>(frames) / 48000.0);
                LogEvent("audio.mix", detail);
            }
        }
        if (result != audioPumpResult_) {
            audioPumpResult_ = result;
            LogEvent("audio.pump", sound.SoftwareFailure().reason.c_str());
        }
        return result;
    }
    WorldAudioResult CloseAudio(bSound& sound) override
    {
        audioRunning_ = false;
        if (audioThread_.joinable()) audioThread_.join();
        if (audioPort_ >= 0) sceAudioOutReleasePort(audioPort_);
        audioPort_ = -1;
        return sound.CloseSoftwareDevice();
    }

    static void DumpPgo()
    {
        const int objects = hp2::vita::PgoDump("ux0:data/nfshp2/pgo.bin");
        char detail[48];
        std::snprintf(detail, sizeof(detail), "objects=%d", objects);
        LogEvent("pgo.dump", detail);
    }

    int Width() const override { return kDisplayWidth; }
    int Height() const override { return kDisplayHeight; }
    std::size_t AvailableMemory() const override
    {
        // Room left in the heap: never handed out plus freed blocks inside it.
        const struct mallinfo heap = mallinfo();
        const std::size_t reserved = heap.arena > _newlib_heap_size_user ? _newlib_heap_size_user : heap.arena;
        return static_cast<std::size_t>(_newlib_heap_size_user - reserved) + static_cast<std::size_t>(heap.fordblks);
    }
    void ApplyDisplaySettings(int32_t, int32_t, bool, bool) override {}

    void AttachRenderer(std::unique_ptr<hp2::render::gxm::GxmDevice> device)
    {
        device_ = std::move(device);
        const bool check = hp2::TestActive(hp2::kTestOverlapCheck);
        if (device_) device_->SetDeferredRetirement(check || !hp2::TestActive(hp2::kTestNoOverlap), check);
    }

private:
    static bool Exists(const char* path)
    {
        struct stat st{};
        return ::stat(path, &st) == 0;
    }

    void ReadTestSwitches()
    {
        const bool autopilot = Exists(kAutopilotFile);
        if (autopilot != hp2::testAutopilot.load(std::memory_order_relaxed)) {
            hp2::testAutopilot.store(autopilot, std::memory_order_relaxed);
            LogEvent("test.autopilot", autopilot ? "on" : "off");
        }
        std::uint32_t seed = 0;
        if (std::FILE* file = std::fopen(kRaceSeedFile, "r")) {
            char text[24]{};
            if (std::fgets(text, sizeof(text), file)) seed = static_cast<std::uint32_t>(std::strtoul(text, nullptr, 0));
            std::fclose(file);
        }
        if (seed != hp2::testRaceSeed.load(std::memory_order_relaxed)) {
            hp2::testRaceSeed.store(seed, std::memory_order_relaxed);
            char detail[32];
            std::snprintf(detail, sizeof(detail), "seed=%lu", static_cast<unsigned long>(seed));
            LogEvent("test.race_seed", detail);
        }
    }

    // kTestHoldFile: button names in Ps2Button order and rx=/ry=/lx=/ly= stick values.
    void ReadTestHold()
    {
        char text[160]{};
        bool present = false;
        if (std::FILE* file = std::fopen(kTestHoldFile, "r")) {
            present = true;
            text[std::fread(text, 1, sizeof(text) - 1, file)] = 0;
            std::fclose(file);
        }
        if (present == testHoldActive_ && std::strcmp(text, testHoldText_) == 0) return;
        std::memcpy(testHoldText_, text, sizeof(text));
        testHoldActive_ = present;
        testHold_ = 0;
        testSticks_ = {{-1, -1, -1, -1}};
        static const char* const kButtons[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left", "l2",
            "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        static const char* const kSticks[4] = {"rx=", "ry=", "lx=", "ly="};
        char* rest = text;
        while (*rest) {
            rest += std::strspn(rest, " ,\t\r\n");
            const std::size_t length = std::strcspn(rest, " ,\t\r\n");
            if (!length) break;
            const std::string token(rest, length);
            rest += length;
            for (unsigned button = 0; button < 16; ++button)
                if (token == kButtons[button]) testHold_ |= static_cast<std::uint16_t>(1u << button);
            for (std::size_t stick = 0; stick < 4; ++stick)
                if (token.compare(0, 3, kSticks[stick]) == 0) testSticks_[stick] = std::clamp(std::atoi(token.c_str() + 3), 0, 255);
        }
        char detail[200];
        std::snprintf(detail, sizeof(detail), "active=%d buttons=%04x sticks=%d,%d,%d,%d text=\"%.110s\"", present ? 1 : 0,
            testHold_, testSticks_[0], testSticks_[1], testSticks_[2], testSticks_[3], text);
        for (char* c = detail; *c; ++c)
            if (*c == '\n' || *c == '\r') *c = ' ';
        LogEvent("test.hold", detail);
        // Published: bit 63 active, bits 0-15 buttons, then each stick's value + 1 in 9 bits.
        std::uint64_t held = present ? (std::uint64_t{1} << 63) | testHold_ : 0;
        for (std::size_t stick = 0; stick < 4; ++stick)
            if (testSticks_[stick] >= 0) held |= static_cast<std::uint64_t>(testSticks_[stick] + 1) << (16 + 9 * stick);
        heldInput_.store(held, std::memory_order_relaxed);
    }
    void SwitchLoop()
    {
        for (unsigned tick = 0; switchRunning_; ++tick) {
            ReadTestHold();
            if (tick % 5 == 0) ReadTestSwitches();
            sceKernelDelayThread(100000);
        }
    }

    // profile.ms: each section's milliseconds per frame over the last window (NativeProfile.hpp;
    // ticks are microseconds here); profile.counts: the counters' mean per frame / largest.
    // wall: the window's real time per frame; the sections' total leaves out time spent outside
    // every profile scope.
    void LogProfile()
    {
        const auto frames = static_cast<double>(frames_ - profileFrames_);
        profileFrames_ = frames_;
        const auto now = std::chrono::steady_clock::now();
        const double wall = std::chrono::duration<double, std::milli>(now - profileStart_).count();
        profileStart_ = now;
        if (frames <= 0) return;
        char line[2000];
        int used = 0;
        // Bucket 0: the presented captures' work; bucket 2 (profile.ms_s): superseded captures
        // while the simulation catches up (NativeProfile.hpp), per frame of the window.
        for (int bucket : {0, 2}) {
            used = bucket == 0 ? std::snprintf(line, sizeof(line), "frames=%.0f wall=%.1f", frames, wall / frames)
                               : std::snprintf(line, sizeof(line), "frames=%.0f", frames);
            double total = 0;
            for (int i = 0; i < hp2::kProfileSectionCount; ++i) {
                const std::uint64_t now = hp2::hp2ProfileTicks[bucket][i].load(std::memory_order_relaxed);
                const double ms = static_cast<double>(now - profileLast_[bucket][i]) / 1000.0 / frames;
                profileLast_[bucket][i] = now;
                total += ms;
                if (ms >= 0.05 && used > 0 && used < static_cast<int>(sizeof(line)))
                    used += std::snprintf(line + used, sizeof(line) - used, " %s=%.2f", hp2::kProfileSectionNames[i], ms);
            }
            if (used > 0 && used < static_cast<int>(sizeof(line)))
                std::snprintf(line + used, sizeof(line) - used, " total=%.1f", total);
            if (bucket == 0 || total > 0) LogEvent(bucket ? "profile.ms_s" : "profile.ms", line);
        }
        used = std::snprintf(line, sizeof(line), "frames=%.0f", frames);
        for (int i = 0; i < hp2::kCountCount; ++i) {
            const std::uint64_t now = hp2::hp2ProfileCounts[i].load(std::memory_order_relaxed);
            const double mean = static_cast<double>(now - countLast_[i]) / frames;
            countLast_[i] = now;
            if (mean > 0 && used > 0 && used < static_cast<int>(sizeof(line)))
                used += std::snprintf(line + used, sizeof(line) - used, " %s=%.0f", hp2::kProfileCountNames[i], mean);
        }
        LogEvent("profile.counts", line);
    }

    static constexpr int kAudioGrain = 256;
    static constexpr std::uint32_t kAudioGrainUs = 5333; // 256 frames at 48 kHz
    static constexpr int kAudioPriority = 64;             // the highest user priority
    std::unique_ptr<hp2::render::gxm::GxmDevice> device_;
    int audioPort_{-1};
    std::atomic<bool> audioRunning_{false};
    std::thread audioThread_;
    WorldAudioResult audioPumpResult_{WORLD_AUDIO_OK};
    std::chrono::steady_clock::time_point lastPgoDump_{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastAudioLog_{std::chrono::steady_clock::now()};
    std::atomic<std::uint32_t> audioMixMaxUs_{0}, audioGapMaxUs_{0}, audioLateGrains_{0};
    std::chrono::steady_clock::time_point lastPadLog_{};
    bool padActive_{};
    bool menuInput_{};
    std::uint64_t frames_{};
    bool testHoldActive_{};
    std::uint16_t testHold_{};
    std::array<int, 4> testSticks_{{-1, -1, -1, -1}};
    char testHoldText_[160]{};
    std::atomic<std::uint64_t> heldInput_{0};
    std::atomic<bool> switchRunning_{true};
    std::thread switchThread_; // after the members SwitchLoop uses: it starts when constructed
    std::uint64_t profileFrames_{};
    std::chrono::steady_clock::time_point profileStart_{std::chrono::steady_clock::now()};
    std::uint64_t profileLast_[hp2::kProfileBuckets][hp2::kProfileSectionCount]{};
    std::uint64_t countLast_[hp2::kCountCount]{};
};

// ---------------------------------------------------------------- game data
// The disc image inside the package (a full VPK), else the disc image or the PS2 archive pair
// copied by the player to ux0:data/nfshp2.
std::filesystem::path FindGameData()
{
    constexpr const char* kPackagedImage = "app0:/nfshp2.iso";
    if (SceIoStat packaged{}; sceIoGetstat(kPackagedImage, &packaged) >= 0) return kPackagedImage;
    const std::filesystem::path root(kDataDirectory);
    for (const char* name : {"nfshp2.iso", "NFSHP2.ISO"}) {
        const auto candidate = root / name;
        SceIoStat st{};
        if (sceIoGetstat(candidate.string().c_str(), &st) >= 0) return candidate;
    }
    SceIoStat st{};
    if (sceIoGetstat((root / "ZZDATA.BIN").string().c_str(), &st) >= 0) return root / "ZZDATA.BIN";
    return {};
}

void WriteErrorFile(const char* message)
{
    if (std::FILE* f = std::fopen(kErrorFile, "w")) {
        std::fprintf(f, "%s\n", message);
        std::fclose(f);
    }
}

void SessionSink(const char* event, const char* detail) noexcept { LogEvent(event, detail); }

// Test switch, read at start: while sample.txt exists a sampling profiler runs (Sampler).
constexpr const char* kSampleFile = "ux0:data/nfshp2/sample.txt";
// Section timing (profile.ms lines): off unless this exists, it costs about 7 ms a race frame.
constexpr const char* kProfileFile = "ux0:data/nfshp2/profile.txt";

// Sampling profiler (test switch sample.txt): about every millisecond, the game thread's stage
// marker (HP2_STAGE; inside the world views 408 its scenery detail) and the render thread's
// phase marker (HP2_RENDER_DETAIL: GXM 12xx, draw list 11xx, 0 idle). Every 10 s it logs both
// histograms (sample.game, sample.render: marker:percent, the largest first). Each sample is
// two relaxed loads; the markers cost the marked threads a store each.
class Sampler final {
public:
    Sampler() { thread_ = std::thread([this] { Run(); }); }
    ~Sampler()
    {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

private:
    static void Report(const char* event, std::map<int, unsigned>& samples)
    {
        unsigned total = 0;
        std::vector<std::pair<unsigned, int>> top;
        for (const auto& entry : samples) {
            total += entry.second;
            top.emplace_back(entry.second, entry.first);
        }
        if (!total) return;
        std::sort(top.rbegin(), top.rend());
        char line[600];
        int n = std::snprintf(line, sizeof(line), "samples=%u", total);
        for (std::size_t i = 0; i < top.size() && i < 24 && n < 560; ++i)
            n += std::snprintf(line + n, sizeof(line) - n, " %d:%.1f", top[i].second, top[i].first * 100.0 / total);
        LogEvent(event, line);
        samples.clear();
    }
    // The game thread's profile sections by name (-1: outside every scope).
    // Keys: section, or stage * 1000 + section (pairs).
    static void ReportSections(const char* event, std::map<int, unsigned>& samples)
    {
        unsigned total = 0;
        std::vector<std::pair<unsigned, int>> top;
        for (const auto& entry : samples) {
            total += entry.second;
            top.emplace_back(entry.second, entry.first);
        }
        if (!total) return;
        std::sort(top.rbegin(), top.rend());
        char line[800];
        int n = std::snprintf(line, sizeof(line), "samples=%u", total);
        for (std::size_t i = 0; i < top.size() && i < 32 && n < 740; ++i) {
            const int key = top[i].second;
            const int id = key >= 0 ? key % 1000 : -1, stage = key >= 0 ? key / 1000 : 0;
            const char* name = id >= 0 && id < hp2::kProfileSectionCount ? hp2::kProfileSectionNames[id] : "none";
            if (stage)
                n += std::snprintf(line + n, sizeof(line) - n, " %d/%s:%.1f", stage, name, top[i].first * 100.0 / total);
            else
                n += std::snprintf(line + n, sizeof(line) - n, " %s:%.1f", name, top[i].first * 100.0 / total);
        }
        LogEvent(event, line);
        samples.clear();
    }
    void Run()
    {
        // supersededStages: a superseded capture's samples, its own time by stage and the
        // sections it calls as 1000000 + section.
        std::map<int, unsigned> game, render, section, supersededStages;
        auto last = sceKernelGetProcessTimeWide();
        while (running_) {
            sceKernelDelayThread(997);
            const int stage = hp2::hp2MainStage.load(std::memory_order_relaxed);
            const int detail = hp2::hp2StageDetail.load(std::memory_order_relaxed);
            // Stage details: 41xx scenery (stage 408), 42xx UI and track map (404, 417, 450, 451, 453).
            const bool detailed = (stage == 408 && detail >= 4100 && detail < 4200) ||
                ((stage == 10 || stage == 461) && detail >= 4300 && detail < 4400) ||
                ((stage == 404 || stage == 417 || stage == 450 || stage == 451 || stage == 453) && detail >= 4200 && detail < 4300);
            ++game[detailed ? stage * 10000 + detail : stage];
            ++render[hp2::hp2RenderDetail.load(std::memory_order_relaxed)];
            const int sampledSection = hp2::hp2SampledSection.load(std::memory_order_relaxed);
            ++section[sampledSection];
            // EcstasyDisplayFrame's own time (capture) by stage: 9000000 + stage (shown captures);
            // 7999999 counts the samples taken in a superseded capture.
            const bool superseded = hp2::hp2SupersededCaptureNow.load(std::memory_order_relaxed);
            if (superseded) {
                ++game[7999999];
                ++supersededStages[sampledSection == hp2::kProfileCapture ? stage : 1000000 + sampledSection];
            } else if (sampledSection == hp2::kProfileCapture) {
                ++game[9000000 + stage];
            }
            const auto now = sceKernelGetProcessTimeWide();
            if (now - last >= 10000000) {
                last = now;
                Report("sample.game", game);
                Report("sample.render", render);
                Report("sample.superseded", supersededStages);
                ReportSections("sample.section", section);
            }
        }
    }
    std::atomic<bool> running_{true};
    std::thread thread_;
};

// Flushes the log four times a second and reports a stall: no frame for 5 s (once per stall,
// with the entry points' counters, so a hang shows where the game stopped calling the host).
class Watchdog final {
public:
    Watchdog() { thread_ = std::thread([this] { Run(); }); }
    ~Watchdog()
    {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

private:
    void Run()
    {
        std::uint64_t lastFrames = 0;
        int still = 0;
        bool reported = false;
        unsigned ticks = 0;
        while (running_) {
            sceKernelDelayThread(250000);
            if (g_log) g_log->Flush();
            // Once a second, as every Vita game does while it plays: no automatic suspend and
            // no screen-off during movies, attract scenes or races without input (the system
            // otherwise blanks the screen, then suspends an app that sees no input for a while).
            if (++ticks % 4 == 0) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
            const auto frames = g_frames.load(std::memory_order_relaxed);
            if (frames != lastFrames) {
                if (reported) LogEvent("watchdog.resumed", "");
                lastFrames = frames;
                still = 0;
                reported = false;
                continue;
            }
            if (++still < 20 || reported) continue;
            reported = true;
            char detail[256];
            std::snprintf(detail, sizeof(detail),
                "frames=%llu input_polls=%llu audio_grains=%llu still_ms=%d stage=%d detail=%d render=%d movie_frames=%llu",
                static_cast<unsigned long long>(frames),
                static_cast<unsigned long long>(g_inputPolls.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(g_audioGrains.load(std::memory_order_relaxed)), still * 250,
                hp2::hp2MainStage.load(std::memory_order_relaxed), hp2::hp2StageDetail.load(std::memory_order_relaxed),
                hp2::hp2RenderDetail.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(hp2::hp2ProfileCounts[hp2::kCountMovieFrames].load(std::memory_order_relaxed)));
            LogEvent("watchdog.stall", detail);
            // Progress while stalled: the same fields once a second for ten seconds, and where the
            // time went: each profile section's milliseconds in that second (NativeProfile.hpp).
            std::uint64_t sections[hp2::kProfileSectionCount];
            for (int k = 0; k < hp2::kProfileSectionCount; ++k)
                sections[k] = hp2::hp2ProfileTicks[0][k].load(std::memory_order_relaxed);
            for (int i = 0; i < 10 && running_; ++i) {
                sceKernelDelayThread(1000000);
                char spent[1200];
                int used = 0;
                for (int k = 0; k < hp2::kProfileSectionCount; ++k) {
                    const std::uint64_t now = hp2::hp2ProfileTicks[0][k].load(std::memory_order_relaxed);
                    const double ms = static_cast<double>(now - sections[k]) / 1000.0;
                    sections[k] = now;
                    if (ms >= 1.0 && used >= 0 && used < static_cast<int>(sizeof(spent)))
                        used += std::snprintf(spent + used, sizeof(spent) - used, "%s%s=%.0f", used ? " " : "",
                            hp2::kProfileSectionNames[k], ms);
                }
                LogEvent("watchdog.profile_ms", used ? spent : "none");
                std::snprintf(detail, sizeof(detail), "stage=%d detail=%d render=%d movie_frames=%llu input_polls=%llu frames=%llu",
                    hp2::hp2MainStage.load(std::memory_order_relaxed), hp2::hp2StageDetail.load(std::memory_order_relaxed),
                    hp2::hp2RenderDetail.load(std::memory_order_relaxed),
                    static_cast<unsigned long long>(hp2::hp2ProfileCounts[hp2::kCountMovieFrames].load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_inputPolls.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_frames.load(std::memory_order_relaxed)));
                LogEvent("watchdog.progress", detail);
            }
            struct stat st{};
            if (::stat(kStallDumpFile, &st) == 0) {
                LogEvent("watchdog.dump", "faulting for a core dump");
                if (g_log) g_log->Flush();
                sceKernelDelayThread(2000000);
                *static_cast<volatile int*>(nullptr) = 0;
            }
        }
    }
    std::atomic<bool> running_{true};
    std::thread thread_;
};

// An exception that leaves a thread, or anything else that ends in std::terminate,
// otherwise ends the process with no dump and no log line.
[[noreturn]] void Terminate() noexcept
{
    const char* what = "no active exception";
    if (const auto current = std::current_exception()) {
        try {
            std::rethrow_exception(current);
        } catch (const std::exception& error) {
            what = error.what();
        } catch (...) {
            what = "non-standard exception";
        }
    }
    LogEvent("session.terminate", what);
    if (g_log) g_log->Flush();
    WriteErrorFile(what);
    sceKernelExitProcess(2);
    for (;;) {}
}

// The cost of the primitives the engine's hot paths are built from (bench.txt).
thread_local int benchThreadLocal = 0;
void BenchPrimitives()
{
    const auto run = [](const char* name, int count, auto&& body) {
        const auto start = sceKernelGetProcessTimeWide();
        for (int i = 0; i < count; ++i) body(i);
        const auto took = sceKernelGetProcessTimeWide() - start;
        char line[96];
        std::snprintf(line, sizeof(line), "%s ns=%.0f", name, static_cast<double>(took) * 1000.0 / count);
        LogEvent("bench", line);
    };
    volatile std::uint64_t sink = 0;
    run("empty", 1000000, [&](int i) { sink = static_cast<std::uint64_t>(i); });
    run("steady_clock", 20000, [&](int) { sink = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()); });
    run("process_time_wide", 20000, [&](int) { sink = sceKernelGetProcessTimeWide(); });
    run("process_time_low", 20000, [&](int) { sink = sceKernelGetProcessTimeLow(); });
    run("system_time_wide", 20000, [&](int) { sink = sceKernelGetSystemTimeWide(); });
    run("thread_local", 50000, [&](int i) { benchThreadLocal += i; __asm__ volatile("" : : : "memory"); });
    run("thread_id", 50000, [&](int) { sink = static_cast<std::uint64_t>(sceKernelGetThreadId()); });
    std::mutex mutex;
    run("mutex", 50000, [&](int) { std::lock_guard<std::mutex> lock(mutex); });
    run("malloc_free_64", 50000, [&](int) { void* p = std::malloc(64); __asm__ volatile("" : : "r"(p) : "memory"); std::free(p); });
    run("malloc_free_4096", 20000, [&](int) { void* p = std::malloc(4096); __asm__ volatile("" : : "r"(p) : "memory"); std::free(p); });
    run("profile_scope", 50000, [&](int) { HP2_PROFILE(hp2::kProfileCapture); });
    run("profile_switch", 50000, [&](int) { HP2_PROFILE_SWITCH(hp2::kProfileCapture); });
    run("test_active", 50000, [&](int) { sink = hp2::TestActive(hp2::kTestUberShader); });
    run("atomic_add", 100000, [&](int) { HP2_COUNT(hp2::kCountVisCalls, 1); });
    run("fenv", 50000, [&](int) { hp2::NativeSceneFloatingPointState state; state.Apply(); });
    for (const unsigned workers : {1u, 2u, 3u}) {
        char name[32];
        std::snprintf(name, sizeof(name), "pool_run_%u", workers);
        run(name, 2000, [&](int) { hp2::RunNativeSceneJobs(3, [&](std::size_t) {}, 1, workers); });
    }
    std::vector<std::uint32_t> big(2 * 1024 * 1024);
    run("cache_miss", 100000, [&, at = 0u](int) mutable { at = (at + 40503u * 16u) % big.size(); sink = big[at]; });
    const SceUID uid = sceKernelAllocMemBlock("bench", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 1024 * 1024, nullptr);
    void* base = nullptr;
    if (uid >= 0 && sceKernelGetMemBlockBase(uid, &base) >= 0) {
        std::array<float, 108> block{};
        run("uncached_memcpy_432", 20000, [&](int i) { std::memcpy(static_cast<char*>(base) + (i % 2000) * 512, block.data(), 432); });
        sceKernelFreeMemBlock(uid);
    }
}

} // namespace

int main()
{
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    // ReadInput reads through sceCtrlPeekBufferPositiveExt2, which has its own sampling mode.
    const int ctrlExtMode = sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    // No analog triggers: layouts E-H (accelerator on R2) are not offered; layout A is the default.
    joystickSetNativeTriggerLayouts(0);

    sceIoMkdir(kDataDirectory, 0777);
    sceIoMkdir("ux0:data/nfshp2/save", 0777);
    VitaLog log;
    g_log = &log;
    {
        char detail[48];
        std::snprintf(detail, sizeof(detail), "ext_mode_result=0x%x", static_cast<unsigned>(ctrlExtMode));
        LogEvent("input.ctrl", detail);
    }
    hp2::platform::BindSessionSink(SessionSink);
    std::set_terminate(Terminate);
    auto watchdog = std::make_unique<Watchdog>();
    std::unique_ptr<Sampler> sampler;
    {
        struct stat st{};
        if (::stat(kSampleFile, &st) == 0) {
            hp2::ProfileSampledThread() = true; // the game thread (this one)
            hp2::hp2SectionSampling.store(true, std::memory_order_relaxed);
            sampler = std::make_unique<Sampler>();
        }
    }
    LogEvent("session.start", "NFSHP2 PS Vita host, stage 2 (GXM)");
    LogMemory("start");
    {
        // The game thread's VFP mode: flush-to-zero (bit 24) and default NaN (bit 25) decide
        // whether NEON arithmetic (always both) gives the VFP's results.
        unsigned fpscr = 0;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
        char detail[64];
        std::snprintf(detail, sizeof(detail), "fpscr=%08x fz=%u dn=%u", fpscr, (fpscr >> 24) & 1u, (fpscr >> 25) & 1u);
        LogEvent("session.fpscr", detail);
    }
    int movieThreads = kMovieDecodeThreads;
    if (std::FILE* file = std::fopen(kMovieThreadsFile, "r")) {
        int value = 0;
        if (std::fscanf(file, "%d", &value) == 1 && value >= 0 && value <= 3) movieThreads = value;
        std::fclose(file);
    }
    // The movie workers take cores 1 and 2 (the game thread's own mask is logged, unchanged).
    const int mainDefaultMask = sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId());
    hp2::movie::SetMovieDecodeThreads(movieThreads, [](std::int32_t index) {
        const SceUID self = sceKernelGetThreadId();
        const int defaultMask = sceKernelGetThreadCpuAffinityMask(self);
        const int mask = index % 2 == 0 ? SCE_KERNEL_CPU_MASK_USER_1 : SCE_KERNEL_CPU_MASK_USER_2;
        const int result = sceKernelChangeThreadCpuAffinityMask(self, mask);
        char detail[96];
        std::snprintf(detail, sizeof(detail), "index=%d default_mask=0x%x mask=0x%x result=0x%x",
            static_cast<int>(index), defaultMask, mask, result);
        LogEvent("movie.worker", detail);
    });
    {
        struct stat st{};
        hp2::nativeSceneSerialJobs.store(::stat(kSerialJobsFile, &st) == 0, std::memory_order_relaxed);
        hp2::ecstasyBoundsMode.store(::stat(kBoundsCheckFile, &st) == 0 ? 2 : 0, std::memory_order_relaxed);
        hp2::hp2ProfileEnabled.store(::stat(kProfileFile, &st) == 0, std::memory_order_relaxed);
        ReadTestSwitches();
        if (hp2::ecstasyBoundsMode.load() == 2) {
            std::uint32_t prepared = 0;
            const auto mismatches = hp2::ecstasyBoundsSelfTest(1000000, prepared);
            char line[96];
            std::snprintf(line, sizeof(line), "cases=1000000 neon_path=%u mismatches=%u", prepared, mismatches);
            LogEvent("bounds.selftest", line);
        }
        char detail[96];
        std::snprintf(detail, sizeof(detail), "reported=%u effective=%u serial=%d", std::thread::hardware_concurrency(),
            hp2::NativeSceneEffectiveHardwareConcurrency(), hp2::nativeSceneSerialJobs.load() ? 1 : 0);
        LogEvent("scene.jobs", detail);
    }
    {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "count=%d main_default_mask=0x%x main_mask=0x%x", movieThreads,
            mainDefaultMask, sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId()));
        LogEvent("movie.decode_threads", detail);
    }

    if (struct stat st{}; ::stat("ux0:data/nfshp2/bench.txt", &st) == 0) BenchPrimitives();

    int exitCode = 0;
    try {
        const auto data = FindGameData();
        if (data.empty())
            throw std::runtime_error("Game data not found: copy the disc image to ux0:data/nfshp2/nfshp2.iso");
        LogEvent("launch.resources", data.string().c_str());

        auto files = std::make_unique<hp2::GameResources>(data);
        LogMemory("resources_open");

        VitaHost host;
        struct stat cpuStrips{};
        struct stat serialRender{};
        host.AttachRenderer(hp2::render::gxm::GxmDevice::Create(SessionSink, ::stat(kCpuStripsFile, &cpuStrips) != 0,
            ::stat(kSerialRenderFile, &serialRender) != 0));
        LogMemory("renderer");
        hp2::ApplicationRuntime application(*files, host, std::filesystem::path(kDataDirectory) / "save");
        LogEvent("startup.phase", "initialize_application");
        application.Initialize();
        LogMemory("initialized");
        application.SetDisplayOptions(kDisplayWidth, kDisplayHeight, true, true);
        LogEvent("startup.phase", "run_application");
        while (application.Tick()) {}
        LogEvent("startup.phase", "shutdown");
        application.Shutdown();
        LogEvent("session.end", "normal");
    } catch (const std::exception& error) {
        LogEvent("session.fatal", error.what());
        WriteErrorFile(error.what());
        exitCode = 1;
    } catch (...) {
        LogEvent("session.fatal", "non-standard exception");
        WriteErrorFile("non-standard exception");
        exitCode = 1;
    }
    if (hp2::vita::PgoEnabled()) VitaHost::DumpPgo();
    LogMemory("end");
    watchdog.reset();
    log.Flush();
    hp2::platform::BindSessionSink(nullptr);
    g_log = nullptr;
    sceKernelExitProcess(exitCode);
    return exitCode;
}
