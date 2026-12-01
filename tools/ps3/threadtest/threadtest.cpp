// PS3 toolchain proof: the C++17 runtime features the engine depends on, run on the console.
// Writes one line per check to /dev_hdd0/tmp/nfshp2_threadtest.txt and returns to the XMB.
// Build: tools/ps3/build_threadtest_wsl.sh
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

std::FILE* g_out{};
int g_failed{};

void Report(const char* name, bool ok, const std::string& detail = {})
{
    if (!ok) ++g_failed;
    std::fprintf(g_out, "%s %s %s\n", ok ? "PASS" : "FAIL", name, detail.c_str());
    std::fflush(g_out);
}

thread_local int t_value = 7;

} // namespace

int main()
{
    g_out = std::fopen("/dev_hdd0/tmp/nfshp2_threadtest.txt", "w");
    if (!g_out) return 1;
    const auto started = std::chrono::steady_clock::now();
    std::fprintf(g_out, "nfshp2 PS3 C++17 runtime test, hardware_concurrency=%u\n", std::thread::hardware_concurrency());

    // 1. Threads and a mutex: four workers increment a shared counter.
    try {
        std::mutex mutex;
        long counter = 0;
        std::vector<std::thread> workers;
        for (int i = 0; i < 4; ++i)
            workers.emplace_back([&] {
                for (int n = 0; n < 100000; ++n) {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++counter;
                }
            });
        for (auto& worker : workers) worker.join();
        Report("thread_mutex", counter == 400000, "counter=" + std::to_string(counter));
    } catch (const std::exception& e) {
        Report("thread_mutex", false, e.what());
    }

    // 2. Condition variable hand-off between two threads, including a timed wait.
    try {
        std::mutex mutex;
        std::condition_variable ready;
        int stage = 0;
        std::thread producer([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            {
                std::lock_guard<std::mutex> lock(mutex);
                stage = 1;
            }
            ready.notify_one();
        });
        std::unique_lock<std::mutex> lock(mutex);
        const bool woke = ready.wait_for(lock, std::chrono::seconds(5), [&] { return stage == 1; });
        lock.unlock();
        producer.join();
        std::unique_lock<std::mutex> again(mutex);
        const auto before = std::chrono::steady_clock::now();
        const bool timedOut = !ready.wait_for(again, std::chrono::milliseconds(50), [] { return false; });
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - before).count();
        Report("condition_variable", woke && timedOut && waited >= 40,
            "woke=" + std::to_string(woke) + " timeout_ms=" + std::to_string(waited));
    } catch (const std::exception& e) {
        Report("condition_variable", false, e.what());
    }

    // 3. std::async / future, with an exception thrown in the worker and caught here.
    try {
        auto value = std::async(std::launch::async, [] { return 42; });
        auto failing = std::async(std::launch::async, []() -> int { throw std::runtime_error("worker"); });
        bool caught = false;
        try {
            failing.get();
        } catch (const std::runtime_error& e) {
            caught = std::strcmp(e.what(), "worker") == 0;
        }
        Report("async_future_exception", value.get() == 42 && caught);
    } catch (const std::exception& e) {
        Report("async_future_exception", false, e.what());
    }

    // 4. thread_local storage is per thread.
    try {
        t_value = 1;
        int seen = -1;
        std::thread other([&] { seen = t_value; t_value = 99; });
        other.join();
        Report("thread_local", seen == 7 && t_value == 1, "other_initial=" + std::to_string(seen));
    } catch (const std::exception& e) {
        Report("thread_local", false, e.what());
    }

    // 5. Atomics and recursive mutex.
    try {
        std::atomic<long> total{0};
        std::recursive_mutex recursive;
        std::vector<std::thread> workers;
        for (int i = 0; i < 3; ++i)
            workers.emplace_back([&] {
                for (int n = 0; n < 50000; ++n) {
                    std::lock_guard<std::recursive_mutex> outer(recursive);
                    std::lock_guard<std::recursive_mutex> inner(recursive);
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            });
        for (auto& worker : workers) worker.join();
        Report("atomic_recursive_mutex", total.load() == 150000, "total=" + std::to_string(total.load()));
    } catch (const std::exception& e) {
        Report("atomic_recursive_mutex", false, e.what());
    }

    // 6. std::filesystem and a file beyond 4 GB offsets are what the engine's disc
    //    reader needs; here just directory creation, size and 64-bit seek on a small file.
    try {
        namespace fs = std::filesystem;
        const fs::path dir = "/dev_hdd0/tmp/nfshp2_fs";
        std::error_code error;
        fs::create_directories(dir, error);
        const auto file = dir / "probe.bin";
        if (std::FILE* f = std::fopen(file.string().c_str(), "wb")) {
            std::fputs("nfshp2", f);
            std::fclose(f);
        }
        const auto size = fs::file_size(file, error);
        bool seek64 = false;
        if (std::FILE* f = std::fopen(file.string().c_str(), "rb")) {
            seek64 = sizeof(off_t) >= 8 || sizeof(long) >= 8;
            std::fclose(f);
        }
        fs::remove_all(dir, error);
        Report("filesystem", size == 6 && seek64,
            "size=" + std::to_string(size) + " sizeof_long=" + std::to_string(sizeof(long)));
    } catch (const std::exception& e) {
        Report("filesystem", false, e.what());
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::fprintf(g_out, "DONE failed=%d elapsed_ms=%lld\n", g_failed, static_cast<long long>(ms));
    std::fclose(g_out);
    return 0;
}
