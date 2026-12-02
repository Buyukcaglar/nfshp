// PS Vita host: process entry, game-data lookup, input, pacing and the session log.
//
// Stage 2: pictures through the GXM renderer (src/render/gxm). When GXM or its shaders
// are unavailable (for example in an emulator without the shader compiler and without
// bundled shaders) the host runs headless: frames are retired and paced to vblank.
// Sound: the bSound software mixer through sceAudioOut. Everything the engine reports goes to ux0:data/nfshp2/nfshp2.log.
#include "indep/inc/Flags.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "bsound/include/bSound.h"
#include "bware/inc/bFile.hpp"
#include "bware/inc/bWare.hpp"
#include "src/render/gxm/gxm_device.hpp"

#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include <malloc.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <atomic>
#include <memory>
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
constexpr int kDisplayWidth = 960;
constexpr int kDisplayHeight = 544;

// ---------------------------------------------------------------- session log
// Buffered, flushed at most once a second and at exit, so logging never stalls frames.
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
        std::fprintf(file_, "%8lld %s %s\n", static_cast<long long>(ms), event ? event : "?", detail ? detail : "");
        if (now - flushed_ > std::chrono::seconds(1)) Flush();
    }
    void Flush() noexcept
    {
        if (!file_) return;
        std::fflush(file_);
        flushed_ = std::chrono::steady_clock::now();
    }

private:
    std::FILE* file_{};
    std::chrono::steady_clock::time_point started_{}, flushed_{};
};

VitaLog* g_log{};

void LogEvent(const char* event, const char* detail) noexcept
{
    if (g_log) g_log->Write(event, detail);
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
// Vita buttons in the PS2 pad's layout. The Vita has no L2/R2/L3/R3; the PS TV and
// paired DualShock controllers report them through the extended sampling call.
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
    bool PollEvents() override { return true; }
    bool RuntimePublishesVideoBlanks() const noexcept override { return true; }
    void RecordSessionEvent(const char* event, const char* detail) noexcept override { LogEvent(event, detail); }

    void WaitUntil(hp2::NativeFrameTiming::Clock::time_point deadline) override
    {
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (deadline <= now) return;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        sceKernelDelayThread(static_cast<SceUInt>(us > 100000 ? 100000 : us));
    }

    void SetMenuInput(bool menu, bool, bool) noexcept override { menuInput_ = menu; }

    int32_t ReadInput(int32_t port, JoystickControls& destination) override
    {
        if (port != 0) return 0;
        SceCtrlData pad{};
        if (sceCtrlPeekBufferPositiveExt2(0, &pad, 1) < 0 && sceCtrlPeekBufferPositive(0, &pad, 1) < 0) return 0;
        hp2::platform::ControllerState state;
        state.connected = true;
        MapButtons(pad.buttons, state);
        state.sticks = {pad.rx, pad.ry, pad.lx, pad.ly};
        destination = hp2::platform::NativeScannerControls(state);
        destination.nativeHostInput = 1;
        destination.nativeMenuInput = menuInput_ ? 1 : 0;
        return 1;
    }
    void SetRumble(int32_t, uint8_t, uint8_t) override {}

    // The shared draw list follows the frame's draw order; Seal need not move the commands.
    bool ConsumesDrawOrder() const noexcept override { return true; }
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
        if ((frames_ % 600) == 0) {
            LogMemory("frame");
            if (g_log) g_log->Flush();
        }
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
            std::vector<float> mixed(kAudioGrain * 2);
            std::vector<std::int16_t> pcm(kAudioGrain * 2);
            while (audioRunning_) {
                sound.MixSoftwareDevice(mixed.data(), kAudioGrain);
                for (std::size_t i = 0; i < mixed.size(); ++i)
                    pcm[i] = static_cast<std::int16_t>(mixed[i] * 32767.0f);
                sceAudioOutOutput(audioPort_, pcm.data());
            }
        });
        LogEvent("audio.device", "operation=open result=0 route=sceAudioOut_48k_stereo");
        return WORLD_AUDIO_OK;
    }
    WorldAudioResult PumpAudio(bSound& sound) override
    {
        const auto result = sound.PumpSoftwareDevice();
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

    void AttachRenderer(std::unique_ptr<hp2::render::gxm::GxmDevice> device) { device_ = std::move(device); }

private:
    static constexpr int kAudioGrain = 256;
    std::unique_ptr<hp2::render::gxm::GxmDevice> device_;
    int audioPort_{-1};
    std::atomic<bool> audioRunning_{false};
    std::thread audioThread_;
    WorldAudioResult audioPumpResult_{WORLD_AUDIO_OK};
    bool menuInput_{};
    std::uint64_t frames_{};
};

// ---------------------------------------------------------------- game data
// Either the disc image or the PS2 archive pair, copied by the player to ux0:data/nfshp2.
std::filesystem::path FindGameData()
{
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

} // namespace

int main()
{
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);

    sceIoMkdir(kDataDirectory, 0777);
    sceIoMkdir("ux0:data/nfshp2/save", 0777);
    VitaLog log;
    g_log = &log;
    hp2::platform::BindSessionSink(SessionSink);
    LogEvent("session.start", "NFSHP2 PS Vita host, stage 2 (GXM)");
    LogMemory("start");

    int exitCode = 0;
    try {
        const auto data = FindGameData();
        if (data.empty())
            throw std::runtime_error("Game data not found: copy the disc image to ux0:data/nfshp2/nfshp2.iso");
        LogEvent("launch.resources", data.string().c_str());

        auto files = std::make_unique<hp2::GameResources>(data);
        LogMemory("resources_open");

        VitaHost host;
        host.AttachRenderer(hp2::render::gxm::GxmDevice::Create(SessionSink));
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
    LogMemory("end");
    log.Flush();
    hp2::platform::BindSessionSink(nullptr);
    g_log = nullptr;
    sceKernelExitProcess(exitCode);
    return exitCode;
}
