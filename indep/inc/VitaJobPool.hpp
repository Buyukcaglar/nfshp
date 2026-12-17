// The scene job pool on the PS Vita (NativeSceneWorkerPool; included by Ecstasy.hpp).
//
// The portable pool posts a job under a mutex and a condition variable and waits for every
// worker it asked for. Here that cost 160-230 us a job (bench.txt, 17 Dec), and it waited for
// workers with nothing to do: the render thread holds one of the three cores for most of a
// frame, so a worker could start long after the others had taken all of the work.
//
// Here a worker joins a job only while it is open, and the caller, which drains the job too,
// closes it when no index is left and waits only for the workers that joined. Which thread
// runs an index was never defined, and an index still runs exactly once.
#pragma once

#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace hp2 {

class NativeSceneWorkerPool final {
public:
    NativeSceneWorkerPool() = default;
    ~NativeSceneWorkerPool()
    {
        stopping_.store(true, std::memory_order_release);
        for (auto& worker : workers_) sceKernelSignalSema(worker->wake, 1);
        for (auto& worker : workers_) {
            if (worker->thread.joinable()) worker->thread.join();
            sceKernelDeleteSema(worker->wake);
        }
        if (done_ >= 0) sceKernelDeleteSema(done_);
    }
    NativeSceneWorkerPool(const NativeSceneWorkerPool&) = delete;
    NativeSceneWorkerPool& operator=(const NativeSceneWorkerPool&) = delete;

    template <class Task>
    void Run(std::size_t count, Task& task, unsigned workers)
    {
        if (!count) return;
        workers = static_cast<unsigned>(std::min<std::size_t>(count, std::max(1u, workers)));
        if (workers < 2 || NativeSceneExecutingJobs()) {
            for (std::size_t index = 0; index < count; ++index) task(index);
            return;
        }
        while (workers_.size() + 1 < workers) AddWorker();
        // The job is closed and no worker is in it: its fields are the caller's alone.
        function_ = [](void* context, std::size_t index) { (*static_cast<Task*>(context))(index); };
        context_ = &task;
        floatingPoint_.Capture();
        size_ = count;
        const auto shares = static_cast<std::size_t>(workers) * 8;
        chunk_ = std::max<std::size_t>(1, std::min<std::size_t>(32, count / shares + (count % shares != 0)));
        next_.store(0, std::memory_order_relaxed);
        canceled_.store(false, std::memory_order_relaxed);
        failure_ = nullptr;
        limit_.store(workers - 1, std::memory_order_relaxed);
        gate_.store(kOpen, std::memory_order_release);
        // A semaphore still signalled from an earlier job (its worker never got a core) is full:
        // that worker joins this job instead.
        for (unsigned index = 0; index + 1 < workers; ++index) sceKernelSignalSema(workers_[index]->wake, 1);
        Execute();
        Close();
        function_ = nullptr;
        context_ = nullptr;
        if (failure_) {
            auto failure = failure_;
            failure_ = nullptr;
            std::rethrow_exception(failure);
        }
    }

private:
    // gate_: the workers in the job, kOpen while one may join, kWaiting while the caller sleeps.
    static constexpr std::uint32_t kOpen = 1u << 31, kWaiting = 1u << 30, kCount = 0xffffu;
    struct WorkerThread {
        SceUID wake{-1};
        std::thread thread;
    };

    static SceUID MakeSemaphore(const char* name)
    {
        const SceUID semaphore = sceKernelCreateSema(name, 0, 0, 1, nullptr);
        if (semaphore < 0) throw std::runtime_error("sceKernelCreateSema failed for the scene job pool");
        return semaphore;
    }
    void AddWorker()
    {
        if (done_ < 0) done_ = MakeSemaphore("scene_done");
        auto worker = std::make_unique<WorkerThread>();
        worker->wake = MakeSemaphore("scene_wake");
        workers_.reserve(workers_.size() + 1);
        const SceUID wake = worker->wake;
        try {
            worker->thread = std::thread([this, wake] { Work(wake); });
        } catch (...) {
            sceKernelDeleteSema(wake);
            throw;
        }
        workers_.push_back(std::move(worker));
    }
    bool Join() noexcept
    {
        auto gate = gate_.load(std::memory_order_acquire);
        while ((gate & kOpen) && (gate & kCount) < limit_.load(std::memory_order_relaxed))
            if (gate_.compare_exchange_weak(gate, gate + 1, std::memory_order_acquire, std::memory_order_acquire)) return true;
        return false;
    }
    void Work(SceUID wake) noexcept
    {
        for (;;) {
            sceKernelWaitSema(wake, 1, nullptr);
            if (stopping_.load(std::memory_order_acquire)) return;
            if (!Join()) continue;
            Execute();
            // The last one out wakes a sleeping caller; otherwise the pool is not touched again.
            const auto before = gate_.fetch_sub(1, std::memory_order_acq_rel);
            if ((before & kWaiting) && (before & kCount) == 1) sceKernelSignalSema(done_, 1);
        }
    }
    void Close() noexcept
    {
        auto gate = gate_.fetch_and(~kOpen, std::memory_order_acq_rel);
        // The workers are in their last indices: mostly over before a sleep would be.
        for (int spin = 0; (gate & kCount) && spin < 2000; ++spin) {
            __asm__ volatile("yield");
            gate = gate_.load(std::memory_order_acquire);
        }
        if (!(gate & kCount)) return;
        gate = gate_.fetch_or(kWaiting, std::memory_order_acq_rel);
        if (gate & kCount) sceKernelWaitSema(done_, 1, nullptr);
        // The next job's release store of gate_ clears kWaiting.
        std::atomic_thread_fence(std::memory_order_acquire);
    }
    void Execute() noexcept
    {
        struct ExecutionScope {
            bool& executing{NativeSceneExecutingJobs()};
            bool previous{executing};
            NativeSceneFloatingPointState previousFloatingPoint;
            explicit ExecutionScope(const NativeSceneFloatingPointState& floatingPoint)
            {
                executing = true;
                floatingPoint.Apply();
            }
            ~ExecutionScope()
            {
                previousFloatingPoint.Apply();
                executing = previous;
            }
        } execution(floatingPoint_);
        try {
            while (!canceled_.load(std::memory_order_relaxed)) {
                const auto first = next_.fetch_add(chunk_, std::memory_order_relaxed);
                if (first >= size_) return;
                const auto last = first + std::min(chunk_, size_ - first);
                for (auto index = first; index < last; ++index) {
                    if (canceled_.load(std::memory_order_relaxed)) return;
                    function_(context_, index);
                }
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (!failure_) failure_ = std::current_exception();
            }
            canceled_.store(true, std::memory_order_release);
        }
    }

    std::vector<std::unique_ptr<WorkerThread>> workers_;
    SceUID done_{-1};
    void (*function_)(void*, std::size_t){};
    void* context_{};
    std::size_t size_{}, chunk_{1};
    NativeSceneFloatingPointState floatingPoint_;
    std::mutex mutex_; // failure_ during a job
    std::exception_ptr failure_;
    std::atomic<std::uint32_t> gate_{0}, limit_{0};
    std::atomic<std::size_t> next_{0};
    std::atomic<bool> canceled_{false}, stopping_{false};
};

} // namespace hp2
