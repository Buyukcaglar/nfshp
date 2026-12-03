#include "ps3_perf_trace.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>

#ifndef HP2_PERF_SOURCE_REV
#define HP2_PERF_SOURCE_REV "unknown"
#endif

namespace hp2::perf {
namespace {
struct RecordData {
    std::uint64_t ticks, frame;
    std::uint32_t event, a, b, c;
};
static_assert(sizeof(RecordData) == 32, "The flight recorder budget assumes 32-byte records");
constexpr unsigned kLanes = 4;
constexpr std::uint32_t kCapacity[kLanes] = {32768, 24576, 4096, 4096};
constexpr std::size_t kRecords = 65536;
static_assert(kRecords * sizeof(RecordData) == 2 * 1024 * 1024, "Trace budget changed");

struct alignas(128) LaneState {
    std::atomic_flag gate = ATOMIC_FLAG_INIT;
    std::atomic<std::uint32_t> contention{0};
    RecordData* records{};
    std::uint32_t next{}, count{};
    std::uint64_t dropped{};
};
LaneState lanes[kLanes];
RecordData* storage{};
std::atomic<bool> active{false};
std::atomic<std::uint64_t> gameFrame{1};
std::uint64_t started{}, ended{}, frequency{};
bool frozen{};

void Lock(LaneState& lane) noexcept
{
    while (lane.gate.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
}
void Unlock(LaneState& lane) noexcept { lane.gate.clear(std::memory_order_release); }
} // namespace

bool Enabled() noexcept { return active.load(std::memory_order_acquire); }
std::uint64_t GameFrame() noexcept { return gameFrame.load(std::memory_order_relaxed); }
void AdvanceGameFrame() noexcept { gameFrame.fetch_add(1, std::memory_order_relaxed); }
std::uint64_t Now() noexcept
{
#if defined(__PPU__)
    return __builtin_ppc_get_timebase();
#else
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

void RecordAt(Lane lane, Event event, std::uint64_t frame, std::uint64_t ticks,
              std::uint32_t a, std::uint32_t b, std::uint32_t c) noexcept
{
    if (!Enabled()) return;
    const auto index = static_cast<unsigned>(lane);
    if (index >= kLanes) return;
    auto& out = lanes[index];
    // Single-producer in ordinary operation. A reentrant callback must drop its
    // sample, never spin on the producer it interrupted. Such losses are explicit.
    if (out.gate.test_and_set(std::memory_order_acquire)) {
        out.contention.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (Enabled() && ticks >= started) {
        out.records[out.next] = {ticks, frame, static_cast<std::uint32_t>(event), a, b, c};
        out.next = (out.next + 1) % kCapacity[index];
        if (out.count < kCapacity[index]) ++out.count;
        else ++out.dropped;
    }
    Unlock(out);
}

void Record(Lane lane, Event event, std::uint64_t frame,
            std::uint32_t a, std::uint32_t b, std::uint32_t c) noexcept
{
    if (Enabled()) RecordAt(lane, event, frame, Now(), a, b, c);
}

bool Start(std::uint64_t ticksPerSecond) noexcept
{
    if (Enabled() || !ticksPerSecond) return false;
    // Acquire every lane even while stopped: a producer may have observed active
    // just before Stop. It rechecks active under its gate before touching data.
    for (auto& lane : lanes) Lock(lane);
    if (!storage) storage = static_cast<RecordData*>(std::malloc(kRecords * sizeof(RecordData)));
    if (!storage) {
        for (auto& lane : lanes) Unlock(lane);
        return false;
    }
    std::size_t offset = 0;
    for (unsigned i = 0; i < kLanes; ++i) {
        auto& lane = lanes[i];
        lane.records = storage + offset;
        offset += kCapacity[i];
        lane.next = lane.count = 0;
        lane.dropped = 0;
        lane.contention.store(0, std::memory_order_relaxed);
    }
    frequency = ticksPerSecond;
    started = Now();
    ended = 0;
    frozen = false;
    for (auto& lane : lanes) Unlock(lane);
    active.store(true, std::memory_order_release);
    return true;
}

void Stop() noexcept
{
    if (!active.exchange(false, std::memory_order_acq_rel)) return;
    for (auto& lane : lanes) Lock(lane);
    // The cutoff follows all admitted writers, including events timestamped
    // explicitly at the beginning of a completed audio mix.
    ended = Now();
    frozen = true;
    for (auto& lane : lanes) Unlock(lane);
}

bool Frozen() noexcept { return frozen && !Enabled(); }
std::uint64_t StartedTicks() noexcept { return started; }

bool Dump(const char* path) noexcept
{
    if (!path || !Frozen()) return false;
    // Do not replace an existing capture, including a prior partial write.
    if (auto* existing = std::fopen(path, "rb")) { std::fclose(existing); return false; }
    auto* file = std::fopen(path, "wb");
    if (!file) return false;
    bool ok = std::fprintf(file,
        "{\"type\":\"header\",\"format\":\"hp2.ps3.perf_trace\",\"version\":1,"
        "\"ticks_per_second\":%llu,\"start_ticks\":%llu,\"end_ticks\":%llu,"
        "\"source_revision\":\"%s\",\"build_date\":\"%s\",\"build_time\":\"%s\","
        "\"storage_bytes\":%u}\n",
        static_cast<unsigned long long>(frequency), static_cast<unsigned long long>(started),
        static_cast<unsigned long long>(ended), HP2_PERF_SOURCE_REV, __DATE__, __TIME__,
        static_cast<unsigned>(kRecords * sizeof(RecordData))) >= 0;
    for (unsigned i = 0; i < kLanes && ok; ++i) {
        const auto& lane = lanes[i];
        const auto first = (lane.next + kCapacity[i] - lane.count) % kCapacity[i];
        for (std::uint32_t j = 0; j < lane.count && ok; ++j) {
            const auto& r = lane.records[(first + j) % kCapacity[i]];
            ok = std::fprintf(file,
                "{\"type\":\"event\",\"lane\":%u,\"ticks\":%llu,\"frame\":%llu,"
                "\"event\":%u,\"a\":%u,\"b\":%u,\"c\":%u}\n", i,
                static_cast<unsigned long long>(r.ticks), static_cast<unsigned long long>(r.frame),
                r.event, r.a, r.b, r.c) >= 0;
        }
    }
    if (ok) ok = std::fprintf(file, "{\"type\":\"end\",\"frozen\":true,\"lanes\":[") >= 0;
    for (unsigned i = 0; i < kLanes && ok; ++i) {
        const auto& lane = lanes[i];
        ok = std::fprintf(file,
            "%s{\"lane\":%u,\"count\":%u,\"dropped\":%llu,\"capacity\":%u,\"contention_dropped\":%u}",
            i ? "," : "", i, lane.count, static_cast<unsigned long long>(lane.dropped),
            kCapacity[i], lane.contention.load(std::memory_order_relaxed)) >= 0;
    }
    if (ok) ok = std::fprintf(file, "]}\n") >= 0;
    if (std::ferror(file)) ok = false;
    if (std::fclose(file) != 0) ok = false;
    return ok;
}
} // namespace hp2::perf
