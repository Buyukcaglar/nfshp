// Appending to large vectors on the PS3 without reading their memory first.
//
// The PPU allocates a cache line on a store miss by reading the line from memory, then
// overwrites it. A frame's capture writes megabytes of draw commands (408 bytes each) into
// vectors whose storage the 512 KB L2 no longer holds, so every new command waited for the
// reads of the lines it was about to fill. dcbz allocates a line zeroed instead, without the
// read: the strips' capture took 10-15% less time with it (runs 75-77). The renderer's draw
// list build does not use it: its batches and vertices were not appended faster (run 79).
#pragma once

#include "indep/inc/NativeProfile.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hp2 {

// The stride that touches every cache line: 32 bytes on the Vita's Cortex-A9, 128 on the PPU;
// an x86's adjacent-line prefetch fills the rest of 128.
#if defined(__vita__)
constexpr std::size_t kPrefetchStride = 32;
#else
constexpr std::size_t kPrefetchStride = 128;
#endif

// Asks for the lines of `bytes` bytes at `address`, ahead of their use.
inline void PrefetchLines(const void* address, std::size_t bytes) noexcept
{
#if defined(__GNUC__) || defined(__clang__)
    const auto* at = static_cast<const char*>(address);
    for (std::size_t offset = 0; offset < bytes; offset += kPrefetchStride) __builtin_prefetch(at + offset);
    __builtin_prefetch(at + bytes - 1);
#else
    (void)address;
    (void)bytes;
#endif
}

// Readies the storage of the next `count` elements of `vector`, called just before they are
// written: on the PS3, every whole cache line at or after the vector's end and inside its
// capacity is allocated zeroed. That memory belongs to the vector and holds no element, so
// nothing is lost; the line holding the end itself is left alone (elements before the end may
// share it). At most 4 KB ahead: lines zeroed far ahead of their writes leave the 512 KB L2
// again first, and are then written back and read once more. Nothing when the vector must grow
// for these elements (new storage). The Vita prefetches instead; nothing elsewhere.
template<class T>
inline void PrepareAppend(std::vector<T>& vector, std::size_t count) noexcept
{
#if defined(__PPU__)
    // A/B switch (rsx_debug Z): nothing, as before run 75.
    if (vector.capacity() - vector.size() < count || TestActive(kTestPlainAppend)) return;
    constexpr std::uintptr_t kLine = 128, kAhead = 4096;
    const auto used = reinterpret_cast<std::uintptr_t>(vector.data() + vector.size());
    const auto end = std::min(reinterpret_cast<std::uintptr_t>(vector.data() + vector.size() + count), used + kAhead);
    const auto capacityEnd = reinterpret_cast<std::uintptr_t>(vector.data() + vector.capacity());
    for (auto line = (used + kLine - 1) & ~(kLine - 1); line < end && line + kLine <= capacityEnd; line += kLine)
        __asm__ volatile("dcbz 0,%0" : : "r"(line) : "memory");
#elif defined(__vita__)
    // The Cortex-A9 has no line allocation without a read for user code (a store miss reads the
    // line, 0.14 us): the lines of an element two appends ahead are asked for instead.
    if (vector.capacity() - vector.size() < count + 3) return;
    PrefetchLines(vector.data() + vector.size() + count + 1, sizeof(T));
#else
    (void)vector;
    (void)count;
#endif
}

} // namespace hp2
