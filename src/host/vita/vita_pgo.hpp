#pragma once
// PS Vita PGO training builds (src/host/vita/vita_pgo.cpp).
namespace hp2::vita {
// True in a build with -fprofile-generate counters (CMake HP2_VITA_PGO=generate).
bool PgoEnabled() noexcept;
// Writes every object's counters to path; the number of objects, or -1 on failure.
int PgoDump(const char* path) noexcept;
} // namespace hp2::vita
