# CMake toolchain for the PS3 PPU: ps3toolchain GCC 13.2 + PSL1GHT, built inside WSL by
# tools/ps3/build_toolchain_wsl.sh and tools/ps3/build_threads_wsl.sh.
# Use: cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/ps3.toolchain.cmake ...
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR ppc64)
set(PS3 TRUE)

if(DEFINED ENV{PS3DEV})
    set(PS3DEV "$ENV{PS3DEV}")
else()
    set(PS3DEV "/usr/local/ps3dev")
endif()
set(PSL1GHT "${PS3DEV}")

set(CMAKE_C_COMPILER "${PS3DEV}/ppu/bin/powerpc64-ps3-elf-gcc")
set(CMAKE_CXX_COMPILER "${PS3DEV}/ppu/bin/powerpc64-ps3-elf-g++")
set(CMAKE_AR "${PS3DEV}/ppu/bin/powerpc64-ps3-elf-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${PS3DEV}/ppu/bin/powerpc64-ps3-elf-ranlib" CACHE FILEPATH "")
set(CMAKE_STRIP "${PS3DEV}/ppu/bin/powerpc64-ps3-elf-strip" CACHE FILEPATH "")

# PSL1GHT's ppu_rules machine flags. The C99 switches bring libstdc++'s header-only
# C99 wrappers back (its configure left them off against newlib 1.20); cxx_compat.hpp
# adds the C99 <cmath> functions newlib has but libstdc++ does not export.
# ppu_rules also passes -fmodulo-sched; it is left out on purpose. With GCC 13.2 the
# swing modulo scheduler moves rs6000 carry-flag sequences (subfic/subfe) apart across
# loop iterations, so a loop such as `kind[i]=i<10?0:1` read a stale carry and stored
# wrong values (seen in FlailerSoundState's event table).
set(_hp2_ps3_machdep "-mcpu=cell -mhard-float -ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_INIT "${_hp2_ps3_machdep} -I${PSL1GHT}/ppu/include")
set(CMAKE_CXX_FLAGS_INIT "${_hp2_ps3_machdep} -I${PSL1GHT}/ppu/include -D_GLIBCXX_USE_C99_STDIO=1 -D_GLIBCXX_USE_C99_STDLIB=1 -include ${CMAKE_CURRENT_LIST_DIR}/../src/host/ps3/cxx_compat.hpp")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-L${PSL1GHT}/ppu/lib -Wl,--gc-sections")

set(CMAKE_FIND_ROOT_PATH "${PS3DEV}/ppu" "${PS3DEV}/portlibs/ppu")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
