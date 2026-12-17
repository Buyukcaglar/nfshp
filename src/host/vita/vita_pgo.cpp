// Profile-guided optimization on the PS Vita (CMake HP2_VITA_PGO=generate): the counters of every
// instrumented object are listed in section gcov_info (-fprofile-info-section), and
// VitaPgoDump serializes them with libgcov's __gcov_info_to_gcda into one file,
// ux0:data/nfshp2/pgo.bin: per object, a little-endian u32 name length, the .gcda path the
// compiler chose (in the build directory), a u32 data length and the .gcda bytes.
// tools/vita/pgo_unpack.py writes them back for the "use" build. Other builds: nothing.
#include "src/host/vita/vita_pgo.hpp"

#if defined(HP2_VITA_PGO_GENERATE)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct gcov_info;
extern "C" {
void __gcov_info_to_gcda(const gcov_info* info, void (*filename)(const char*, void*),
    void (*dump)(const void*, unsigned, void*), void* (*allocate)(unsigned, void*), void* argument);
extern const gcov_info* const __start_gcov_info[];
extern const gcov_info* const __stop_gcov_info[];
}

namespace {
struct Output {
    std::vector<unsigned char> bytes;
    std::size_t lengthAt = 0; // where the current object's data length goes
};
void PutU32(std::vector<unsigned char>& bytes, std::uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<unsigned char>(value >> shift));
}
void Filename(const char* name, void* argument)
{
    auto& out = *static_cast<Output*>(argument);
    const auto length = static_cast<std::uint32_t>(std::strlen(name));
    PutU32(out.bytes, length);
    out.bytes.insert(out.bytes.end(), name, name + length);
    out.lengthAt = out.bytes.size();
    PutU32(out.bytes, 0);
}
void Dump(const void* data, unsigned length, void* argument)
{
    auto& out = *static_cast<Output*>(argument);
    const auto* bytes = static_cast<const unsigned char*>(data);
    out.bytes.insert(out.bytes.end(), bytes, bytes + length);
}
void* Allocate(unsigned length, void*) { return std::malloc(length); }
} // namespace

namespace hp2::vita {
bool PgoEnabled() noexcept { return true; }
int PgoDump(const char* path) noexcept
{
    try {
        Output out;
        int objects = 0;
        for (const auto* info = __start_gcov_info; info != __stop_gcov_info; ++info) {
            if (!*info) continue;
            __gcov_info_to_gcda(*info, Filename, Dump, Allocate, &out);
            const auto length = static_cast<std::uint32_t>(out.bytes.size() - out.lengthAt - 4);
            for (int shift = 0; shift < 32; shift += 8)
                out.bytes[out.lengthAt + static_cast<std::size_t>(shift / 8)] = static_cast<unsigned char>(length >> shift);
            ++objects;
        }
        // Written beside the target and renamed over it: a reader never sees half a file.
        char temporary[256];
        std::snprintf(temporary, sizeof(temporary), "%s.tmp", path);
        std::FILE* file = std::fopen(temporary, "wb");
        if (!file) return -1;
        const bool written = std::fwrite(out.bytes.data(), 1, out.bytes.size(), file) == out.bytes.size();
        std::fclose(file);
        if (!written) return -1;
        std::remove(path);
        if (std::rename(temporary, path) != 0) return -1;
        return objects;
    } catch (...) {
        return -1;
    }
}
} // namespace hp2::vita
#else
namespace hp2::vita {
bool PgoEnabled() noexcept { return false; }
int PgoDump(const char*) noexcept { return 0; }
} // namespace hp2::vita
#endif
