#pragma once
#include "indep/inc/NativePerfTrace.hpp"

namespace hp2::perf {
// Control calls belong to the game thread, outside Record. Start allocates at
// most 2 MiB once; subsequent starts reuse it. Stop quiesces writers. Dump refuses
// an active recorder and never runs on a callback or the audio thread.
bool Start(std::uint64_t ticksPerSecond) noexcept;
void Stop() noexcept;
bool Frozen() noexcept;
std::uint64_t StartedTicks() noexcept;
bool Dump(const char* path) noexcept;
} // namespace hp2::perf
