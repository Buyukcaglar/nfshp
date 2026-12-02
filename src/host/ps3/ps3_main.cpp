// PS3 host: process entry, game-data lookup, pad input, XMB callbacks, pacing and the session log.
//
// Frames are drawn by the RSX renderer (src/render/rsx) and paced by its vsync flip. When the
// RSX cannot be set up the host runs headless: frames are retired as a presenter would and
// paced to 60 Hz. No sound yet: it takes the game's own no-device path. Everything the
// engine reports goes to /dev_hdd0/game/NFHP30001/USRDIR/nfshp2.log.
#include "indep/inc/Flags.hpp"
#include "indep/inc/CarDriver.hpp"
#include "indep/inc/Ecstasy.hpp"
#include "bsound/include/bSound.h"
#include "bware/inc/bFile.hpp"
#include "bware/inc/bWare.hpp"
#include "src/render/rsx/rsx_device.hpp"
#include "indep/inc/NativeRenderSettings.hpp"

#include <audio/audio.h>
#include <io/pad.h>
#include <sys/event_queue.h>
#include <ppu-lv2.h>
#include <sys/process.h>
#include <sys/stat.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sysutil/sysutil.h>

#include <fcntl.h>
#include <pthread.h>
#include <unwind.h>
#include <cxxabi.h>

// libgcc's FDE lookup (unwind-dw2-fde.h); declared here for the bring-up check.
struct dwarf_eh_bases {
    void* tbase;
    void* dbase;
    void* func;
};
extern "C" const void* _Unwind_Find_FDE(void* pc, dwarf_eh_bases* bases);
#include <malloc.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <algorithm>
#include <vector>
#include <map>
#include <string>
#include <thread>

// Main thread: normal priority, 2 MB stack (the engine's frontend recursion is deep).
SYS_PROCESS_PARAM(1001, 2u * 1024u * 1024u)

// newlib on the PS3 has no pathconf(); libstdc++'s std::filesystem::current_path asks it for
// the longest path to size its buffer. lv2 paths are limited to 1024 bytes (CELL_FS_MAX_FS_PATH_LENGTH).
extern "C" long pathconf(const char*, int) { return 1024; }

namespace {

constexpr const char* kDataDirectory = "/dev_hdd0/game/NFHP30001/USRDIR";
constexpr const char* kSaveDirectory = "/dev_hdd0/game/NFHP30001/USRDIR/save";
constexpr const char* kLogFile = "/dev_hdd0/game/NFHP30001/USRDIR/nfshp2.log";
constexpr const char* kErrorFile = "/dev_hdd0/game/NFHP30001/USRDIR/nfshp2_error.txt";
constexpr const char* kShotTrigger = "/dev_hdd0/game/NFHP30001/USRDIR/nfshp2_shot.trigger";
constexpr const char* kShotFile = "/dev_hdd0/game/NFHP30001/USRDIR/nfshp2_shot.bmp";
constexpr int kDisplayWidth = 1280;
constexpr int kDisplayHeight = 720;

std::atomic<bool> g_quitRequested{false};

// Calls of each host entry point, logged for the first few and counted by the watchdog.
std::atomic<int> g_tracePoll{0}, g_traceWait{0}, g_traceInput{0}, g_traceSubmit{0}, g_traceAudio{0};
// Watchdog probe: where the newest log write is (0 = not writing).
std::atomic<int> g_writeStage{0};
} // namespace
// Heap growth state (ps3_sbrk.c).
extern "C" volatile std::uint64_t hp2HeapMappedBytes, hp2HeapFailures, hp2HeapFailedIncrement;
extern "C" volatile std::uint64_t hp2LargeBytes, hp2LargeBlocks, hp2LargeFailures; // ps3_large_alloc.c
extern "C" std::size_t hp2HeapDescribe(char* out, std::size_t size); // bring-up heap trace
#include "indep/inc/NativeProfile.hpp"
#include <sys/systime.h>
// Background reads started and finished (bware/src/bFile.cpp).
extern std::atomic<int> hp2ReadsBegun, hp2ReadsEnded;
namespace hp2 {
// Last ApplicationRuntime::Tick stage reached (indep/src/main.cpp).
extern std::atomic<int> hp2MainStage, hp2StageDetail;
}
namespace {

// ---------------------------------------------------------------- session log
// Stage 1 writes every line through to the disk at once, so a hang or crash leaves the
// last event in the file. Any thread may log.
class Ps3Log final {
public:
    Ps3Log()
    {
        file_ = std::fopen(kLogFile, "w");
        started_ = std::chrono::steady_clock::now();
    }
    ~Ps3Log()
    {
        if (file_) std::fclose(file_);
    }
    void Write(const char* event, const char* detail) noexcept
    {
        if (!file_) return;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_).count();
        g_writeStage = 1;  // waiting for the log mutex
        std::lock_guard<std::mutex> lock(mutex_);
        g_writeStage = 2;  // inside fprintf
        std::fprintf(file_, "%8lld %s %s\n", static_cast<long long>(ms), event ? event : "?", detail ? detail : "");
        g_writeStage = 3;  // inside fflush
        std::fflush(file_);
        g_writeStage = 0;
        lastMs_ = ms;
        std::snprintf(lastEvent_, sizeof(lastEvent_), "%s", event ? event : "?");
    }
    void Flush() noexcept
    {
        if (!file_) return;
        std::lock_guard<std::mutex> lock(mutex_);
        std::fflush(file_);
    }
    // The newest event and when it was written, for the watchdog.
    void Last(char* event, std::size_t capacity, long long& ms) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::snprintf(event, capacity, "%s", lastEvent_);
        ms = lastMs_;
    }

private:
    std::FILE* file_{};
    std::mutex mutex_;
    std::chrono::steady_clock::time_point started_{};
    char lastEvent_[64]{};
    long long lastMs_{};
};

Ps3Log* g_log{};
void WriteErrorFile(const char* message);
// Newest event and its first words, copied without a lock for the watchdog (a torn
// read only garbles one watchdog line).
char g_lastEvent[96]{};

void LogEvent(const char* event, const char* detail) noexcept
{
    std::snprintf(g_lastEvent, sizeof(g_lastEvent), "%s %.60s", event ? event : "?", detail ? detail : "");
    if (g_log) g_log->Write(event, detail);
}

// lv2 syscall 352: the process's total and still available user memory.
struct UserMemoryInfo {
    std::uint32_t total;
    std::uint32_t available;
};

bool QueryUserMemory(UserMemoryInfo& info)
{
    lv2syscall1(352, reinterpret_cast<std::uint64_t>(&info));
    return static_cast<std::int32_t>(p1) == 0;
}

void LogMemory(const char* when)
{
    UserMemoryInfo info{};
    const bool systemOk = QueryUserMemory(info);
    const struct mallinfo heap = mallinfo();
    char detail[192]{};
    std::snprintf(detail, sizeof(detail),
        "when=%s heap_used_kb=%u heap_arena_kb=%u user_total_kb=%d user_free_kb=%d",
        when, static_cast<unsigned>(heap.uordblks / 1024), static_cast<unsigned>(heap.arena / 1024),
        systemOk ? static_cast<int>(info.total / 1024) : -1, systemOk ? static_cast<int>(info.available / 1024) : -1);
    LogEvent("memory", detail);
}

// ---------------------------------------------------------------- watchdog
// A raw lv2 thread above every game thread (all 1001) that shares no lock with the game:
// every 2 s it writes the frame count and the newest log event to its own file with plain
// write() calls. Lines continuing with a frozen frame count mean a hang (the event says
// where); no new lines at all mean the whole process died.
constexpr const char* kWatchdogFile = "/dev_hdd0/game/NFHP30001/USRDIR/nfshp2_watchdog.txt";
std::atomic<std::uint64_t> g_frames{0};
std::atomic<bool> g_watchdogStop{false};
sys_ppu_thread_t g_watchdogThread{};

void Watchdog(void*)
{
    const int fd = ::open(kWatchdogFile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    std::uint64_t seen = g_frames.load();
    int still = 0;
    std::map<int, unsigned> stageSamples; // bring-up profiler: where the game thread spends time
    std::map<int, unsigned> renderSamples; // inside stage 50 (SubmitFrame): renderer phase markers
    std::map<int, unsigned> scenerySamples; // inside stage 408 (world views): scenery markers 41xx
    unsigned totalSamples = 0, totalRender = 0, totalScenery = 0;
    for (unsigned tick = 1; !g_watchdogStop; ++tick) {
        for (int sample = 0; sample < 100; ++sample) {
            sysUsleep(1000);
            const int stage = hp2::hp2MainStage.load(std::memory_order_relaxed);
            ++stageSamples[stage];
            ++totalSamples;
            if (stage == 50) {
                const int detail = hp2::hp2StageDetail.load(std::memory_order_relaxed);
                ++renderSamples[detail >= 100000 ? detail / 100000 * 100000 : detail];
                ++totalRender;
            } else if (stage == 408) {
                const int detail = hp2::hp2StageDetail.load(std::memory_order_relaxed);
                ++scenerySamples[detail >= 4100 && detail < 4200 ? detail : 0]; // 0: outside scenery
                ++totalScenery;
            }
        }
        if (fd >= 0 && (tick % 50) == 0 && totalSamples) {
            std::vector<std::pair<unsigned, int>> top;
            for (const auto& entry : stageSamples) top.emplace_back(entry.second, entry.first);
            std::sort(top.rbegin(), top.rend());
            char line[400];
            int n = std::snprintf(line, sizeof(line), "  profile samples=%u", totalSamples);
            for (std::size_t i = 0; i < top.size() && i < 14 && n < 360; ++i)
                n += std::snprintf(line + n, sizeof(line) - n, " %d:%u%%", top[i].second, top[i].first * 100u / totalSamples);
            if (n < static_cast<int>(sizeof(line)) - 1) line[n++] = '\n';
            ::write(fd, line, static_cast<std::size_t>(n));
            if (totalRender) {
                top.clear();
                for (const auto& entry : renderSamples) top.emplace_back(entry.second, entry.first);
                std::sort(top.rbegin(), top.rend());
                n = std::snprintf(line, sizeof(line), "  render samples=%u", totalRender);
                for (std::size_t i = 0; i < top.size() && i < 14 && n < 360; ++i)
                    n += std::snprintf(line + n, sizeof(line) - n, " %d:%u%%", top[i].second, top[i].first * 100u / totalRender);
                if (n < static_cast<int>(sizeof(line)) - 1) line[n++] = '\n';
                ::write(fd, line, static_cast<std::size_t>(n));
            }
            if (totalScenery) {
                top.clear();
                for (const auto& entry : scenerySamples) top.emplace_back(entry.second, entry.first);
                std::sort(top.rbegin(), top.rend());
                n = std::snprintf(line, sizeof(line), "  scenery samples=%u", totalScenery);
                for (std::size_t i = 0; i < top.size() && i < 14 && n < 360; ++i)
                    n += std::snprintf(line + n, sizeof(line) - n, " %d:%u%%", top[i].second, top[i].first * 100u / totalScenery);
                if (n < static_cast<int>(sizeof(line)) - 1) line[n++] = '\n';
                ::write(fd, line, static_cast<std::size_t>(n));
            }
            stageSamples.clear();
            renderSamples.clear();
            scenerySamples.clear();
            totalSamples = 0;
            totalRender = 0;
            totalScenery = 0;
        }
        const auto now = g_frames.load();
        still = now == seen ? still + 1 : 0;
        seen = now;
        // While no frame has been presented for 2 s, this thread also answers the XMB,
        // so "Quit Game" still works when the main thread is stuck.
        if (still >= 20) {
            sysUtilCheckCallback();
            if (g_quitRequested) {
                if (fd >= 0) ::write(fd, "xmb_quit_while_stalled\n", 23);
                std::_Exit(0);
            }
        }
        if (fd >= 0 && (tick % 20) == 0) {
            char line[320];
            const int n = std::snprintf(line, sizeof(line),
                "t=%us frames=%llu tick_stage=%d detail=%d heap_mapped_kb=%llu heap_failures=%llu heap_failed_bytes=%llu poll=%d wait=%d input=%d submit=%d write_stage=%d reads=%d/%d last=%s\n", tick / 10,
                static_cast<unsigned long long>(now), hp2::hp2MainStage.load(), hp2::hp2StageDetail.load(),
                static_cast<unsigned long long>(hp2HeapMappedBytes / 1024), static_cast<unsigned long long>(hp2HeapFailures),
                static_cast<unsigned long long>(hp2HeapFailedIncrement), g_tracePoll.load(), g_traceWait.load(), g_traceInput.load(),
                g_traceSubmit.load(), g_writeStage.load(), hp2ReadsBegun.load(), hp2ReadsEnded.load(), g_lastEvent);
            if (n > 0) ::write(fd, line, static_cast<std::size_t>(n < static_cast<int>(sizeof(line)) ? n : sizeof(line) - 1));
        }
    }
    if (fd >= 0) ::close(fd);
    sysThreadExit(0);
}


[[noreturn]] void TerminateHandler()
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
    // The stack is still intact here (terminate runs before unwinding), so the back
    // chain leads to the throw. PPC64 ELFv1: back chain at 0(r1), saved LR at 16(r1).
    // Map the addresses with tools/ps3/addr2line_wsl.sh.
    {
        char trace[512];
        int used = 0;
        auto* frame = static_cast<std::uint64_t*>(__builtin_frame_address(0));
        for (int depth = 0; frame && depth < 24 && used < static_cast<int>(sizeof(trace)) - 20; ++depth) {
            const auto next = reinterpret_cast<std::uint64_t*>(frame[0]);
            if (!next || next <= frame) break;
            used += std::snprintf(trace + used, sizeof(trace) - used, " 0x%llx",
                static_cast<unsigned long long>(next[2]));
            frame = next;
        }
        trace[used] = 0;
        LogEvent("session.terminate.stack", trace);
    }
    WriteErrorFile(what);
    std::_Exit(3);
}

// Logs the first few calls of a host entry point, to show how far the first frame gets.
void TraceCall(const char* name, std::atomic<int>& count)
{
    const int n = ++count;
    if (n > 3) return;
    char detail[64]{};
    std::snprintf(detail, sizeof(detail), "%s call=%d", name, n);
    LogEvent("host.trace", detail);
}

// ---------------------------------------------------------------- XMB
void SystemCallback(std::uint64_t status, std::uint64_t, void*)
{
    if (status == SYSUTIL_EXIT_GAME) g_quitRequested = true;
}

// ---------------------------------------------------------------- input
// The DualShock 3 has the PS2 pad's layout, so the mapping is one to one.
void MapButtons(const padData& pad, hp2::platform::ControllerState& state)
{
    using hp2::platform::Ps2Button;
    const struct { bool down; Ps2Button ps2; } map[] = {
        {pad.BTN_SELECT != 0, Ps2Button::Select}, {pad.BTN_L3 != 0, Ps2Button::L3},
        {pad.BTN_R3 != 0, Ps2Button::R3},         {pad.BTN_START != 0, Ps2Button::Start},
        {pad.BTN_UP != 0, Ps2Button::Up},         {pad.BTN_RIGHT != 0, Ps2Button::Right},
        {pad.BTN_DOWN != 0, Ps2Button::Down},     {pad.BTN_LEFT != 0, Ps2Button::Left},
        {pad.BTN_L2 != 0, Ps2Button::L2},         {pad.BTN_R2 != 0, Ps2Button::R2},
        {pad.BTN_L1 != 0, Ps2Button::L1},         {pad.BTN_R1 != 0, Ps2Button::R1},
        {pad.BTN_TRIANGLE != 0, Ps2Button::Triangle}, {pad.BTN_CIRCLE != 0, Ps2Button::Circle},
        {pad.BTN_CROSS != 0, Ps2Button::Cross},   {pad.BTN_SQUARE != 0, Ps2Button::Square},
    };
    for (const auto& m : map)
        if (m.down) hp2::platform::SetButton(state, m.ps2, true);
}

// ---------------------------------------------------------------- audio output
// libaudio port: 48 kHz stereo float in 16 blocks of 256 frames. A high-priority thread
// keeps kAhead blocks mixed ahead of the hardware read position (about 43 ms).
class Ps3AudioOut {
public:
    ~Ps3AudioOut() { Stop(); }
    bool Start(bSound& sound)
    {
        if (audioInit() != 0) return false;
        initialized_ = true;
        audioPortParam param{};
        param.numChannels = AUDIO_PORT_2CH;
        param.numBlocks = AUDIO_BLOCK_16;
        if (audioPortOpen(&param, &port_) != 0 || audioGetPortConfig(port_, &config_) != 0) {
            Stop();
            return false;
        }
        opened_ = true;
        if (audioCreateNotifyEventQueue(&queue_, &key_) != 0) {
            Stop();
            return false;
        }
        queued_ = true;
        audioSetNotifyEventQueue(key_);
        sysEventQueueDrain(queue_);
        std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(config_.audioDataStart)), 0,
            config_.numBlocks * 2 * AUDIO_BLOCK_SAMPLES * sizeof(float));
        sound_ = &sound;
        running_ = true;
        audioPortStart(port_);
        started_ = true;
        char name[] = "hp2_audio";
        if (sysThreadCreate(&thread_, Run, this, 100, 64 * 1024, THREAD_JOINABLE, name) != 0) {
            Stop();
            return false;
        }
        threaded_ = true;
        return true;
    }
    void Stop()
    {
        running_ = false;
        if (threaded_) {
            u64 result = 0;
            sysThreadJoin(thread_, &result);
            threaded_ = false;
        }
        if (started_) audioPortStop(port_);
        if (queued_) {
            audioRemoveNotifyEventQueue(key_);
            sysEventQueueDestroy(queue_, 0);
        }
        if (opened_) audioPortClose(port_);
        if (initialized_) audioQuit();
        started_ = queued_ = opened_ = initialized_ = false;
        sound_ = nullptr;
    }
    std::uint64_t Underruns() const noexcept { return underruns_.load(); }

private:
    static constexpr unsigned kAhead = 8;
    static void Run(void* self)
    {
        static_cast<Ps3AudioOut*>(self)->Loop();
        sysThreadExit(0);
    }
    void Loop()
    {
        const unsigned blocks = static_cast<unsigned>(config_.numBlocks);
        auto* data = reinterpret_cast<float*>(static_cast<std::uintptr_t>(config_.audioDataStart));
        const auto* read = reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uintptr_t>(config_.readIndex));
        unsigned next = (static_cast<unsigned>(*read) + 1) % blocks;
        while (running_) {
            sys_event_t event{};
            sysEventQueueReceive(queue_, &event, 20 * 1000);
            const unsigned current = static_cast<unsigned>(*read) % blocks;
            unsigned distance = (next + blocks - current) % blocks;
            if (distance == 0 || distance > kAhead + 1) {
                // The hardware passed the mixed region: restart just behind it.
                ++underruns_;
                next = (current + 1) % blocks;
                distance = 1;
            }
            for (; distance <= kAhead; ++distance) {
                sound_->MixSoftwareDevice(data + next * 2 * AUDIO_BLOCK_SAMPLES, AUDIO_BLOCK_SAMPLES);
                next = (next + 1) % blocks;
            }
        }
    }
    bSound* sound_{};
    audioPortConfig config_{};
    u32 port_{};
    sys_event_queue_t queue_{};
    sys_ipc_key_t key_{};
    sys_ppu_thread_t thread_{};
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> underruns_{0};
    bool initialized_{}, opened_{}, queued_{}, started_{}, threaded_{};
};

// ---------------------------------------------------------------- host
class Ps3Host final : public hp2::NativeApplicationHost {
public:
    Ps3Host() { nextFrame_ = hp2::NativeFrameTiming::Clock::now(); }

    bool RuntimePublishesVideoBlanks() const noexcept override { return true; }
    bool PollEvents() override
    {
        TraceCall("PollEvents", g_tracePoll);
        sysUtilCheckCallback();
        return !g_quitRequested;
    }
    void RecordSessionEvent(const char* event, const char* detail) noexcept override { LogEvent(event, detail); }

    void WaitUntil(hp2::NativeFrameTiming::Clock::time_point deadline) override
    {
        TraceCall("WaitUntil", g_traceWait);
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (deadline <= now) return;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        sysUsleep(static_cast<std::uint32_t>(us > 100000 ? 100000 : us));
    }

    void SetMenuInput(bool menu, bool, bool split) noexcept override
    {
        menuInput_ = menu;
        split_ = split; // split-screen: two players own ports 0 and 1 (see PollPads)
    }
    // Race steps can take longer than 1/60 s here; at most 4 steps of debt are kept,
    // so a slow stretch slows the game down instead of starving presentation.
    hp2::NativeFrameTiming::Clock::duration MaximumSimulationLag() const noexcept override
    {
        return std::chrono::microseconds(66667);
    }

    int32_t ReadInput(int32_t port, JoystickControls& destination) override
    {
        TraceCall("ReadInput", g_traceInput);
        if (port < 0 || port >= 2) return 0;
        if (port == 0) PollPads();
        const int slot = port == 0 ? primary_ : secondary_;
        if (slot < 0) return 0;
        const padData& pad = last_[slot];
        hp2::platform::ControllerState state;
        state.connected = true;
        MapButtons(pad, state);
        state.sticks = {static_cast<std::uint8_t>(pad.ANA_R_H), static_cast<std::uint8_t>(pad.ANA_R_V),
                        static_cast<std::uint8_t>(pad.ANA_L_H), static_cast<std::uint8_t>(pad.ANA_L_V)};
        destination = hp2::platform::NativeScannerControls(state);
        destination.nativeHostInput = 1;
        destination.nativeMenuInput = menuInput_ ? 1 : 0;
        return 1;
    }
    void SetRumble(int32_t, uint8_t, uint8_t) override {}

    // Game port 0 is the pad the player is using, not physical slot 0: the menus only
    // accept some choices (Quick Race, the event tree) from port 0, and slot 0 can be
    // taken by another device such as webMAN's virtual pad.
    // One player (no split screen): port 0 moves to whichever pad presses a button, so
    // any controller in any slot can take over at any time, also after another pad (or
    // webMAN's virtual pad) was used.
    // Split screen: until the port-0 pad has been pressed, port 0 moves to whichever pad
    // is pressed first; after that it stays until that pad disconnects, so the two players
    // never swap. Port 1 is the next connected pad.
    void PollPads()
    {
        padInfo info{};
        if (ioPadGetInfo(&info) != 0) {
            primary_ = secondary_ = -1;
            return;
        }
        bool connected[kPadSlots]{};
        bool pressed[kPadSlots]{};
        bool newPress[kPadSlots]{};
        for (int slot = 0; slot < kPadSlots; ++slot) {
            if (!info.status[slot]) {
                last_[slot] = padData{};
                held_[slot] = 0;
                continue;
            }
            connected[slot] = true;
            padData pad{};
            // A report with no length means "no change since the last one".
            if (ioPadGetData(static_cast<u32>(slot), &pad) == 0 && pad.len != 0) last_[slot] = pad;
            const unsigned buttons = ((last_[slot].button[2] & 0xffu) << 8) | (last_[slot].button[3] & 0xffu);
            pressed[slot] = buttons != 0;
            newPress[slot] = (buttons & ~held_[slot]) != 0; // a button went down since the last poll
            held_[slot] = buttons;
        }
        int primary = primary_ >= 0 && connected[primary_] ? primary_ : -1;
        if (primary != primary_) primaryUsed_ = false;
        if (primary >= 0 && pressed[primary]) primaryUsed_ = true;
        if (!split_) {
            if (primary < 0 || !newPress[primary])
                for (int slot = 0; slot < kPadSlots; ++slot)
                    if (connected[slot] && newPress[slot]) {
                        primary = slot;
                        break;
                    }
        } else if (primary < 0 || !primaryUsed_)
            for (int slot = 0; slot < kPadSlots; ++slot)
                if (connected[slot] && pressed[slot]) {
                    primary = slot;
                    break;
                }
        if (primary < 0)
            for (int slot = 0; slot < kPadSlots; ++slot)
                if (connected[slot]) {
                    primary = slot;
                    break;
                }
        int secondary = -1;
        for (int slot = 0; slot < kPadSlots; ++slot)
            if (connected[slot] && slot != primary) {
                secondary = slot;
                break;
            }
        if (primary != primary_) {
            char detail[48];
            std::snprintf(detail, sizeof(detail), "port0_slot=%d port1_slot=%d", primary, secondary);
            LogEvent("input.pads", detail);
        }
        if (primary != primary_) primaryUsed_ = primary >= 0 && pressed[primary];
        primary_ = primary;
        secondary_ = secondary;
    }

    long lastHeapAfter_{}, gameGrowth_{}, renderGrowth_{};
    // Milliseconds per frame in each profiled section since the last report.
    std::uint64_t profileLast_[hp2::kProfileSectionCount]{};
    unsigned long long profileFrames_{};
    void LogProfile()
    {
        static const double ticksPerMs = static_cast<double>(sysGetTimebaseFrequency()) / 1000.0;
        const auto frames = static_cast<double>(frames_ - profileFrames_);
        profileFrames_ = frames_;
        if (frames <= 0) return;
        char line[1000];
        int used = std::snprintf(line, sizeof(line), "frames=%.0f", frames);
        double total = 0;
        for (int i = 0; i < hp2::kProfileSectionCount; ++i) {
            const std::uint64_t now = hp2::hp2ProfileTicks[i].load(std::memory_order_relaxed);
            const double ms = static_cast<double>(now - profileLast_[i]) / ticksPerMs / frames;
            profileLast_[i] = now;
            total += ms;
            if (ms >= 0.05 && used > 0 && used < static_cast<int>(sizeof(line)))
                used += std::snprintf(line + used, sizeof(line) - used, " %s=%.1f", hp2::kProfileSectionNames[i], ms);
        }
        if (used > 0 && used < static_cast<int>(sizeof(line)))
            std::snprintf(line + used, sizeof(line) - used, " total=%.1f", total);
        LogEvent("profile.ms", line);
    }
    // The shared draw list follows the frame's draw order; Seal need not move the commands.
    // (rsx_debug.txt M: Seal moves them instead, for A/B tests.)
    bool ConsumesDrawOrder() const noexcept override { return !(device_ && device_->MaterializesDrawOrder()); }
    void SubmitFrame(hp2::EcstasyFrame& frame) override
    {
        TraceCall("SubmitFrame", g_traceSubmit);
        if (device_) {
            // Remote check: a trigger file in USRDIR asks for a screenshot of the next frame.
            struct stat trigger{};
            if ((frames_ % 30) == 0 && ::stat(kShotTrigger, &trigger) == 0) {
                // The trigger's text is the one-frame debug flags ("-" or empty: none).
                char flags[32]{};
                if (std::FILE* file = std::fopen(kShotTrigger, "r")) {
                    if (!std::fgets(flags, sizeof(flags), file)) flags[0] = 0;
                    std::fclose(file);
                }
                for (char* c = flags; *c; ++c)
                    if (*c == '\n' || *c == '\r' || *c == '-') *c = ' ';
                ::unlink(kShotTrigger);
                device_->RequestScreenshot(kShotFile, flags);
            }
            // Bring-up: heap growth inside Render vs. in the game between frames.
            const long before = static_cast<long>(mallinfo().uordblks);
            if (lastHeapAfter_) gameGrowth_ += before - lastHeapAfter_;
            device_->Render(frame); // retires the frame and presents on the vsync flip
            lastHeapAfter_ = static_cast<long>(mallinfo().uordblks);
            renderGrowth_ += lastHeapAfter_ - before;
            if ((frames_ % 60) == 0) {
                UserMemoryInfo memory{};
                const bool memoryOk = QueryUserMemory(memory);
                char detail[256];
                std::snprintf(detail, sizeof(detail),
                    "frames=%llu used_kb=%ld game_growth_kb=%ld render_growth_kb=%ld large_kb=%llu large_blocks=%llu "
                    "large_failures=%llu heap_mapped_kb=%llu user_free_kb=%d",
                    static_cast<unsigned long long>(frames_), lastHeapAfter_ / 1024, gameGrowth_ / 1024, renderGrowth_ / 1024,
                    static_cast<unsigned long long>(hp2LargeBytes / 1024), static_cast<unsigned long long>(hp2LargeBlocks),
                    static_cast<unsigned long long>(hp2LargeFailures), static_cast<unsigned long long>(hp2HeapMappedBytes / 1024),
                    memoryOk ? static_cast<int>(memory.available / 1024) : -1);
                LogEvent("heap.growth", detail);
                if ((frames_ % 300) == 0) LogProfile();
                if ((frames_ % 600) == 0) {
                    static char callers[1100];
                    const std::size_t length = hp2HeapDescribe(callers, sizeof(callers));
                    for (std::size_t at = 0; at < length; at += 240) {
                        char part[248];
                        std::snprintf(part, sizeof(part), "%.240s", callers + at);
                        LogEvent("heap.callers", part);
                    }
                }
                gameGrowth_ = renderGrowth_ = 0;
            }
        } else {
            // Headless: retire the capture as a presenter would and pace to 60 Hz.
            frame.MarkSubmitted();
            frame.Complete();
            nextFrame_ += std::chrono::microseconds(16667);
            const auto now = hp2::NativeFrameTiming::Clock::now();
            if (nextFrame_ < now - std::chrono::milliseconds(100)) nextFrame_ = now;
            while (hp2::NativeFrameTiming::Clock::now() < nextFrame_) WaitUntil(nextFrame_);
        }
        ++frames_;
        g_frames = frames_;
        if ((frames_ % 600) == 0) LogMemory("frame");
    }

    WorldAudioResult OpenAudio(bSound& sound) override
    {
        const auto result = sound.OpenSoftwareDevice();
        char detail[160]{};
        if (result != WORLD_AUDIO_OK) {
            std::snprintf(detail, sizeof(detail), "operation=open result=%d reason=%s", static_cast<int>(result),
                sound.SoftwareFailure().reason.c_str());
            LogEvent("audio.device", detail);
            return result;
        }
        if (!audio_.Start(sound)) {
            // No usable output port: retire the device and take the game's no-sound path.
            LogEvent("audio.device", "operation=open result=no_output_port");
            const auto closed = sound.CloseSoftwareDevice();
            return closed != WORLD_AUDIO_OK ? closed : WORLD_AUDIO_NO_OUTPUT_DEVICE;
        }
        LogEvent("audio.device", "operation=open result=0 route=libaudio_48k_stereo");
        return WORLD_AUDIO_OK;
    }
    WorldAudioResult PumpAudio(bSound& sound) override
    {
        TraceCall("PumpAudio", g_traceAudio);
        const auto result = sound.PumpSoftwareDevice();
        const auto now = hp2::NativeFrameTiming::Clock::now();
        if (now - lastAudioStats_ >= std::chrono::seconds(10)) {
            lastAudioStats_ = now;
            std::uint32_t voices = 0;
            float peak = 0.0f;
            std::uint64_t outputFrames = 0;
            if (sound.TakeSoftwareMixStatistics(voices, peak, outputFrames)) {
                char detail[128]{};
                std::snprintf(detail, sizeof(detail), "max_voices=%u peak=%.3f output_s=%.1f underruns=%llu",
                    static_cast<unsigned>(voices), static_cast<double>(peak), static_cast<double>(outputFrames) / 48000.0,
                    static_cast<unsigned long long>(audio_.Underruns()));
                LogEvent("audio.mix", detail);
                LogEvent("audio.voices", sound.DescribeSoftwareVoices().substr(0, 1500).c_str());
            }
        }
        if (result != audioPumpResult_) {
            audioPumpResult_ = result;
            char detail[192]{};
            std::snprintf(detail, sizeof(detail), "operation=pump result=%d reason=%s", static_cast<int>(result),
                sound.SoftwareFailure().reason.c_str());
            LogEvent("audio.device", detail);
        }
        return result;
    }
    WorldAudioResult CloseAudio(bSound& sound) override
    {
        audio_.Stop(); // join the output thread before the device goes away
        const auto result = sound.CloseSoftwareDevice();
        char detail[96]{};
        std::snprintf(detail, sizeof(detail), "operation=close result=%d underruns=%llu", static_cast<int>(result),
            static_cast<unsigned long long>(audio_.Underruns()));
        LogEvent("audio.device", detail);
        return result;
    }

    int Width() const override { return device_ ? static_cast<int>(device_->Width()) : kDisplayWidth; }
    int Height() const override { return device_ ? static_cast<int>(device_->Height()) : kDisplayHeight; }
    std::size_t AvailableMemory() const override
    {
        // Memory the system can still give the process plus free blocks inside the heap.
        UserMemoryInfo info{};
        const struct mallinfo heap = mallinfo();
        const std::size_t system = QueryUserMemory(info) ? info.available : 0;
        return system + static_cast<std::size_t>(heap.fordblks);
    }
    void ApplyDisplaySettings(int32_t, int32_t, bool, bool) override {}

    void AttachRenderer(std::unique_ptr<hp2::render::rsx::RsxDevice> device) { device_ = std::move(device); }

private:
    std::unique_ptr<hp2::render::rsx::RsxDevice> device_;
    Ps3AudioOut audio_;
    WorldAudioResult audioPumpResult_{WORLD_AUDIO_OK};
    hp2::NativeFrameTiming::Clock::time_point lastAudioStats_{};
    hp2::NativeFrameTiming::Clock::time_point nextFrame_{};
    static constexpr int kPadSlots = 7; // ioPadInit(7)
    padData last_[kPadSlots]{};
    unsigned held_[kPadSlots]{}; // digital buttons at the last poll, for new presses
    int primary_{-1}, secondary_{-1};
    bool primaryUsed_{};
    bool menuInput_{};
    bool split_{};
    std::uint64_t frames_{};
};

// ---------------------------------------------------------------- game data
// Either the disc image or the PS2 archive pair, copied by the player to the game's folder.
bool IsFile(const std::string& path)
{
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::filesystem::path FindGameData()
{
    const std::string root(kDataDirectory);
    for (const char* name : {"/nfshp2.iso", "/NFSHP2.ISO"})
        if (IsFile(root + name)) return root + name;
    if (IsFile(root + "/ZZDATA.BIN")) return root + "/ZZDATA.BIN";
    // A disc image kept for webMAN's PS2 launcher is used in place (read only).
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator("/dev_hdd0/PS2ISO", error)) {
        const auto name = entry.path().filename().string();
        const bool iso = name.size() > 4 && (name.compare(name.size() - 4, 4, ".iso") == 0 ||
                                             name.compare(name.size() - 4, 4, ".ISO") == 0);
        const bool hp2 = name.find("Hot Pursuit 2") != std::string::npos || name.find("SLUS20362") != std::string::npos ||
                         name.find("SLUS-20362") != std::string::npos || name.find("SLES50731") != std::string::npos ||
                         name.find("SLES-50731") != std::string::npos;
        if (iso && hp2 && IsFile(entry.path().string())) return entry.path();
    }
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

// ---------------------------------------------------------------- game thread
// The game runs on its own thread with a large stack: the frame builder keeps big scratch
// arrays on the stack (64 KB in EcstasyFrame::AttachSolidPolys alone) and the primary
// thread overflowed with the 2 MB that SYS_PROCESS_PARAM asks for.
constexpr std::uint64_t kGameStack = 8u * 1024u * 1024u;
int g_exitCode = 0;

std::atomic<int> g_gameDone{0};

#if defined(HP2_PS3_FUNCTION_TRACE)
} // namespace
namespace hp2trace {
void TraceThisThread() noexcept;
void Dump(const char* path) noexcept;
}
namespace {
#endif

void GameThread(void*)
{
#if defined(HP2_PS3_FUNCTION_TRACE)
    hp2trace::TraceThisThread();
#endif
    {
        char base[64]{};
        std::snprintf(base, sizeof(base), "frame=0x%llx",
            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0))));
        LogEvent("game.thread.start", base);
    }
    // Bring-up check: C++ exceptions unwind on this thread.
    try {
        hp2::Require(false, "exception self-test");
    } catch (const std::exception& error) {
        LogEvent("game.thread.exceptions", error.what());
    }
    try {
        const auto data = FindGameData();
        if (data.empty())
            throw std::runtime_error("Game data not found: copy the disc image to /dev_hdd0/game/NFHP30001/USRDIR/nfshp2.iso");
        LogEvent("launch.resources", data.string().c_str());

        auto files = std::make_unique<hp2::GameResources>(data);
        LogMemory("resources_open");

        Ps3Host host;
        // The RSX is driven from this thread only: the device is created and used here.
        // Car paint is the environment reflection pass (it samples render target 14, built
        // from the six cube faces). RSX draws the offscreen targets; one face is refreshed
        // per frame so the reflection costs one small extra view instead of six.
        hp2::nativeEnvironmentFacesSupported = true;
        hp2::nativeEnvironmentFaceBudget = 1;
    host.AttachRenderer(hp2::render::rsx::RsxDevice::Create(SessionSink));
        hp2::ApplicationRuntime application(*files, host, std::filesystem::path(kSaveDirectory));
        LogEvent("startup.phase", "initialize_application");
        application.Initialize();
        LogMemory("initialized");
        application.SetDisplayOptions(host.Width(), host.Height(), true, true);
        LogEvent("startup.phase", "run_application");
        while (application.Tick()) {}
        LogEvent("startup.phase", "shutdown");
        application.Shutdown();
        LogEvent("session.end", g_quitRequested ? "xmb_quit" : "normal");
    } catch (const std::exception& error) {
        LogEvent("session.fatal", error.what());
        WriteErrorFile(error.what());
        g_exitCode = 1;
    } catch (...) {
        LogEvent("session.fatal", "non-standard exception");
        WriteErrorFile("non-standard exception");
        g_exitCode = 1;
    }
    g_gameDone = 1;
    LogEvent("game.thread.exit", nullptr);
    sysThreadExit(0);
}

} // namespace

int main()
{
    ::mkdir(kDataDirectory, 0777);
    ::mkdir(kSaveDirectory, 0777);
    ::unlink(kErrorFile);
    Ps3Log log;
    g_log = &log;
    hp2::platform::BindSessionSink(SessionSink);
    LogEvent("session.start", "NFSHP2 PS3 host, stage 1 (headless)");
    LogMemory("start");

    std::set_terminate(TerminateHandler);
    sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, SystemCallback, nullptr);
    ioPadInit(7);
    char watchdogName[] = "hp2_watchdog";
    sysThreadCreate(&g_watchdogThread, Watchdog, nullptr, 500, 64 * 1024, THREAD_JOINABLE, watchdogName);

    // Bring-up check: does C++ exception unwinding work on the main thread and on a
    // pthread? (The sysThread game thread dies on any throw.) Each unwinder piece is
    // exercised separately first, so a hang shows which one.
    {
        LogEvent("exceptions.step", "find_fde");
        dwarf_eh_bases bases{};
        const void* fde = _Unwind_Find_FDE(reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(
                                               *reinterpret_cast<void* const*>(reinterpret_cast<const void*>(&WriteErrorFile))) + 8),
            &bases);
        char detail[96];
        std::snprintf(detail, sizeof(detail), "fde=%p func=%p", fde, bases.func);
        LogEvent("exceptions.find_fde", detail);
        int depth = 0;
        _Unwind_Backtrace([](_Unwind_Context*, void* count) -> _Unwind_Reason_Code {
            ++*static_cast<int*>(count);
            return _URC_NO_REASON;
        }, &depth);
        std::snprintf(detail, sizeof(detail), "frames=%d", depth);
        LogEvent("exceptions.backtrace", detail);
        void* object = __cxxabiv1::__cxa_allocate_exception(16);
        __cxxabiv1::__cxa_free_exception(object);
        LogEvent("exceptions.allocate", "ok");
    }
    try {
        hp2::Require(false, "main thread ok");
    } catch (const std::exception& error) {
        LogEvent("exceptions.main", error.what());
    }
    {
        pthread_t probe{};
        pthread_create(&probe, nullptr, [](void*) -> void* {
            try {
                hp2::Require(false, "pthread ok");
            } catch (const std::exception& error) {
                LogEvent("exceptions.pthread", error.what());
            }
            return nullptr;
        }, nullptr);
        pthread_join(probe, nullptr);
        LogEvent("exceptions.pthread_joined", nullptr);
    }

    char gameName[] = "hp2_game";
    sys_ppu_thread_t game{};
    const s32 created = sysThreadCreate(&game, GameThread, nullptr, 1001, kGameStack, THREAD_JOINABLE, gameName);
    if (created == 0) {
        u64 gameResult = 0;
        s32 joined = sysThreadJoin(game, &gameResult);
        for (int early = 0; !g_gameDone.load() && early < 1000; ++early) {
            char note[160]{};
            std::snprintf(note, sizeof(note), "join=0x%x result=0x%llx tick_stage=%d", static_cast<unsigned>(joined),
                static_cast<unsigned long long>(gameResult), hp2::hp2MainStage.load());
            LogEvent("game.thread.join_early", note);
#if defined(HP2_PS3_FUNCTION_TRACE)
            hp2trace::Dump("/dev_hdd0/game/NFHP30001/USRDIR/nfshp2_trace.txt");
#endif
            while (!g_gameDone.load()) sysUsleep(100 * 1000);
            joined = sysThreadJoin(game, &gameResult);
        }
        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "join=0x%x result=%llu game_done=%d tick_stage=%d detail=%d stack_low=0x%llx",
            static_cast<unsigned>(joined), static_cast<unsigned long long>(gameResult), g_gameDone.load(),
            hp2::hp2MainStage.load(), hp2::hp2StageDetail.load(),
            static_cast<unsigned long long>(hp2::hp2StackLow.load()));
        LogEvent("game.thread.end", detail);
    } else {
        LogEvent("session.fatal", "cannot create the game thread");
        g_exitCode = 1;
    }
    const int exitCode = g_exitCode;
    LogMemory("end");
    g_watchdogStop = true;
    u64 watchdogResult = 0;
    if (g_watchdogThread) sysThreadJoin(g_watchdogThread, &watchdogResult);
    log.Flush();
    hp2::platform::BindSessionSink(nullptr);
    g_log = nullptr;
    ioPadEnd();
    sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
    return exitCode;
}
