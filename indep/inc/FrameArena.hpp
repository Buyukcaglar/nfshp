// Draw-command state shared by the strips of one model: the two matrices, the screen
// projection and the light context of EcstasyDrawCommand.
//
// Every strip and material pass used to copy them, 200 bytes of a command of some 360, into
// a megabyte or more of commands a frame, with an atomic count for the light context. On the
// Vita (HP2_SHARED_FRAME_STATE) the commands point at one copy instead, in an arena that
// lives until the next capture begins: the renderer has retired the frame by then
// (EcstasyFrame::BeginNextFrame). Only the paused scenery cache keeps commands longer; it
// copies their state into an arena of its own (OwnFrameState). Elsewhere the commands keep
// the values themselves; the PS3's SPU jobs read them by offset.
#pragma once

#include "indep/inc/eLight.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#if defined(__vita__) && !defined(HP2_SHARED_FRAME_STATE)
#define HP2_SHARED_FRAME_STATE 1
#endif

namespace hp2 {

// Bump allocation from any thread; Reset from one, with nothing allocating or reading.
class FrameArena {
public:
    void* Allocate(std::size_t bytes)
    {
        bytes = (bytes + kAlign - 1) & ~(kAlign - 1);
        if (block_) {
            const auto at = used_.fetch_add(bytes, std::memory_order_relaxed);
            if (at + bytes <= kBlock) return block_.get()[at / kAlign].bytes;
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        overflow_.push_back(std::make_unique<Line[]>(bytes / kAlign));
        return overflow_.back().get();
    }
    void Reset()
    {
        if (!block_) block_.reset(new Line[kBlock / kAlign]);
        used_.store(0, std::memory_order_relaxed);
        overflow_.clear();
    }

private:
    static constexpr std::size_t kAlign = 32, kBlock = 768 * 1024;
    struct alignas(8) Line {
        unsigned char bytes[kAlign];
    };
    std::unique_ptr<Line[]> block_;
    std::atomic<std::size_t> used_{0};
    std::mutex mutex_;
    std::vector<std::unique_ptr<Line[]>> overflow_;
};

inline float* WriteMatrix(std::array<float, 16>& matrix) noexcept { return matrix.data(); }
inline void WriteLight(std::shared_ptr<const SceneLightContext>& out, const SceneLightContext& light)
{
    out = std::make_shared<const SceneLightContext>(light);
}

#if defined(HP2_SHARED_FRAME_STATE)
inline FrameArena frameArena;

// A matrix in the arena; zero until WriteMatrix gives it storage of its own.
class FrameMatrix {
public:
    const float* data() const noexcept { return values_; }
    const float* begin() const noexcept { return values_; }
    const float* end() const noexcept { return values_ + 16; }
    float operator[](std::size_t index) const noexcept { return values_[index]; }
    float* Write(FrameArena& arena = frameArena)
    {
        auto* storage = static_cast<float*>(arena.Allocate(16 * sizeof(float)));
        values_ = storage;
        return storage;
    }

private:
    static constexpr float kZero[16]{};
    const float* values_{kZero};
};
inline float* WriteMatrix(FrameMatrix& matrix) { return matrix.Write(); }

class FrameLight {
public:
    const SceneLightContext* get() const noexcept { return light_; }
    const SceneLightContext& operator*() const noexcept { return *light_; }
    const SceneLightContext* operator->() const noexcept { return light_; }
    explicit operator bool() const noexcept { return light_ != nullptr; }
    bool operator==(const FrameLight& other) const noexcept { return light_ == other.light_; }
    void Write(const SceneLightContext& light, FrameArena& arena = frameArena)
    {
        static_assert(std::is_trivially_destructible_v<SceneLightContext>);
        light_ = new (arena.Allocate(sizeof(SceneLightContext))) SceneLightContext(light);
    }

private:
    const SceneLightContext* light_{};
};
inline void WriteLight(FrameLight& out, const SceneLightContext& light) { out.Write(light); }

using CommandMatrix = FrameMatrix;
using CommandLight = FrameLight;

// Copies the state `commands` point at into `arena`; neighbours that share a copy still do.
template <class Command>
void OwnFrameState(std::vector<Command>& commands, FrameArena& arena)
{
    const float* from[3]{};
    FrameMatrix to[3];
    FrameLight lightFrom, lightTo;
    for (auto& command : commands) {
        FrameMatrix* matrices[3] = {&command.localToWorld, &command.localToClip, &command.clipToScreen};
        for (int k = 0; k < 3; ++k) {
            if (matrices[k]->data() != from[k]) {
                from[k] = matrices[k]->data();
                std::memcpy(to[k].Write(arena), from[k], 16 * sizeof(float));
            }
            *matrices[k] = to[k];
        }
        if (!command.lightContext) continue;
        if (!(command.lightContext == lightFrom)) {
            lightFrom = command.lightContext;
            lightTo.Write(*lightFrom, arena);
        }
        command.lightContext = lightTo;
    }
}
#else
using CommandMatrix = std::array<float, 16>;
using CommandLight = std::shared_ptr<const SceneLightContext>;
#endif

} // namespace hp2
