// Call-chain recorder for the PS3 diagnostic build (CMake option HP2_PS3_FUNCTION_TRACE).
//
// The retail kernel gives no crash report: a faulting secondary thread simply ends with
// result -1. With -finstrument-functions every engine function reports entry and exit here;
// the traced thread keeps a shadow stack plus a ring of recent entries, which the host
// writes out after the thread is gone. Addresses are function descriptors (ELFv1 .opd);
// resolve them with nm. Without the option these hooks are never called.
#include <cstdint>
#include <cstdio>

#define HP2_NO_TRACE __attribute__((no_instrument_function))

namespace hp2trace {

constexpr int kDepth = 256;
constexpr int kRing = 64;

thread_local bool t_traced = false;
std::uintptr_t g_stack[kDepth];
int g_depth = 0;
std::uintptr_t g_ring[kRing];
unsigned g_ringNext = 0;
unsigned long long g_calls = 0;

HP2_NO_TRACE void TraceThisThread() noexcept { t_traced = true; }

HP2_NO_TRACE void Dump(const char* path) noexcept
{
    std::FILE* file = std::fopen(path, "w");
    if (!file) return;
    std::fprintf(file, "calls=%llu depth=%d\n", g_calls, g_depth);
    const int shown = g_depth < kDepth ? g_depth : kDepth;
    for (int i = 0; i < shown; ++i) std::fprintf(file, "stack %3d 0x%llx\n", i, static_cast<unsigned long long>(g_stack[i]));
    for (unsigned i = 0; i < static_cast<unsigned>(kRing); ++i) {
        const auto value = g_ring[(g_ringNext + i) % kRing];
        if (value) std::fprintf(file, "recent %2u 0x%llx\n", i, static_cast<unsigned long long>(value));
    }
    std::fclose(file);
}

} // namespace hp2trace

extern "C" {

HP2_NO_TRACE void __cyg_profile_func_enter(void* function, void*)
{
    using namespace hp2trace;
    if (!t_traced) return;
    const auto address = reinterpret_cast<std::uintptr_t>(function);
    if (g_depth < kDepth) g_stack[g_depth] = address;
    ++g_depth;
    g_ring[g_ringNext++ % kRing] = address;
    ++g_calls;
}

HP2_NO_TRACE void __cyg_profile_func_exit(void*, void*)
{
    using namespace hp2trace;
    if (!t_traced) return;
    if (g_depth > 0) --g_depth;
}

} // extern "C"
