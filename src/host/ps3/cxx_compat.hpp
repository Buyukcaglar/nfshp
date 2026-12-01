// Force-included into every PS3 translation unit (-include src/host/ps3/cxx_compat.hpp).
//
// ps3toolchain's libstdc++ is configured against newlib 1.20, which lacks the long double
// math functions, so libstdc++ leaves out all of its C99 <cmath> additions (the
// _GLIBCXX_USE_C99_MATH_TR1 group). newlib does have the float/double versions the engine
// uses; this brings them into namespace std, as every other platform's library does.
#ifndef NFSHP2_PS3_CXX_COMPAT_HPP
#define NFSHP2_PS3_CXX_COMPAT_HPP

#if defined(__PPU__) && defined(__cplusplus)
#include <cmath>
#include <math.h>

namespace std {
using ::lround;
using ::round;
using ::trunc;
using ::hypot;
inline float round(float value) { return ::roundf(value); }
inline float trunc(float value) { return ::truncf(value); }
inline long lround(float value) { return ::lroundf(value); }
inline float hypot(float x, float y) { return ::hypotf(x, y); }
} // namespace std
#endif

#endif
