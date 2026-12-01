#ifndef NFSHP2_BWARE_ALIGNED_HPP
#define NFSHP2_BWARE_ALIGNED_HPP

// One aligned-allocation boundary for every host. Windows has its own pair;
// every other target (Linux, VitaSDK and PSL1GHT newlib) provides memalign,
// whose blocks are released with free. posix_memalign is not available on
// the console C libraries.
#include <cstddef>
#include <cstdlib>
#include <malloc.h>

namespace hp2::platform {

inline void* AlignedAllocate(std::size_t bytes,std::size_t alignment) noexcept
{
#if defined(_WIN32)
    return _aligned_malloc(bytes,alignment);
#else
    return memalign(alignment,bytes);
#endif
}

inline void AlignedRelease(void* allocation) noexcept
{
#if defined(_WIN32)
    _aligned_free(allocation);
#else
    std::free(allocation);
#endif
}

} // namespace hp2::platform

#endif
