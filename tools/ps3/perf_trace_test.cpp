// Host-only collector tests. Compile with HP2_PERF_TRACE_TEST and pthreads.
#include "src/host/ps3/ps3_perf_trace.hpp"
#include <array>
#include <atomic>
#include <cassert>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace {
std::uint64_t Field(const std::string& line, const std::string& name)
{
    const auto at = line.find("\"" + name + "\":");
    assert(at != std::string::npos);
    return std::stoull(line.substr(at + name.size() + 3));
}
void CheckFile(const std::string& path, unsigned expectedGame, unsigned firstGame)
{
    std::ifstream file(path);
    assert(file);
    std::string line;
    assert(std::getline(file, line));
    const auto start = Field(line, "start_ticks"), end = Field(line, "end_ticks");
    assert(start <= end);
    std::array<std::uint64_t, 4> last{};
    std::array<unsigned, 4> seen{};
    unsigned game = 0;
    bool footer = false;
    while (std::getline(file, line)) {
        if (line.find("\"type\":\"end\"") != std::string::npos) { footer = true; break; }
        assert(line.find("\"type\":\"event\"") != std::string::npos);
        const auto lane = Field(line, "lane"), tick = Field(line, "ticks");
        assert(lane < last.size());
        assert(tick >= start && tick <= end && tick >= last[lane]);
        last[lane] = tick;
        ++seen[lane];
        if (lane == 0) {
            if (expectedGame && game == 0) assert(Field(line, "a") == firstGame);
            ++game;
        }
    }
    assert(footer && !std::getline(file, line));
    if (expectedGame) assert(game == expectedGame);
    else for (auto count : seen) assert(count != 0);
}
}

int main(int argc, char** argv)
{
    using namespace hp2::perf;
    assert(argc == 2);
    const std::string dir = argv[1];
    assert(!dir.empty() && dir != "/");
    assert(!Enabled() && !Frozen() && !Start(0));
    assert(GameFrame() == 1);
    AdvanceGameFrame();
    assert(GameFrame() == 2);
    Record(Lane::Game, Event::TickBegin, 1);
    assert(Start(1000000000));
    assert(!Start(1000000000));
    assert(!Dump((dir + "/active.jsonl").c_str()));
    // A delayed event from the prior capture cannot leak into this one.
    RecordAt(Lane::Game, Event::TickBegin, 2, StartedTicks() - 1, 999999);
    for (unsigned i = 0; i < 32775; ++i) Record(Lane::Game, Event::TickBegin, 2, i);
    Stop();
    assert(!Enabled() && Frozen());
    Record(Lane::Game, Event::TickBegin, 2, 999999);
    const auto wrapped = dir + "/wrapped.jsonl";
    assert(Dump(wrapped.c_str()));
    assert(!Dump(wrapped.c_str())); // preserves an existing capture
    CheckFile(wrapped, 32768, 7);
    {
        std::ifstream file(wrapped);
        const std::string text((std::istreambuf_iterator<char>(file)), {});
        assert(text.find("\"dropped\":7,") != std::string::npos);
    }

    // One producer per lane races the control thread through freeze/rearm.
    std::atomic<bool> running{true};
    std::array<std::atomic<unsigned>, 4> calls{};
    const Event events[] = {Event::TickBegin, Event::RenderBegin, Event::FlipShown, Event::AudioMix};
    std::array<std::thread, 4> producers;
    for (unsigned lane = 0; lane < producers.size(); ++lane) {
        producers[lane] = std::thread([&, lane] {
            while (running.load(std::memory_order_relaxed)) {
                Record(static_cast<Lane>(lane), events[lane], lane < 2 ? 2 : 0, calls[lane].fetch_add(1));
            }
        });
    }
    for (unsigned round = 0; round < 25; ++round) {
        assert(Start(1000000000));
        std::array<unsigned, 4> before{};
        for (unsigned lane = 0; lane < calls.size(); ++lane) before[lane] = calls[lane].load();
        for (;;) {
            bool allProduced = true;
            for (unsigned lane = 0; lane < calls.size(); ++lane)
                allProduced = allProduced && calls[lane].load() - before[lane] >= 100;
            if (allProduced) break;
            std::this_thread::yield();
        }
        Stop();
        const auto path = dir + "/concurrent_" + std::to_string(round) + ".jsonl";
        assert(Dump(path.c_str()));
        CheckFile(path, 0, 0);
    }
    running = false;
    for (auto& thread : producers) thread.join();
    std::cout << "collector tests passed: bounded wrap, freeze/rearm, concurrent lanes, no active dump, no overwrite\n";
}
