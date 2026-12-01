#!/bin/bash
# Give the PS3 PPU toolchain real threads (run as root in WSL, after
# tools/ps3/build_toolchain_wsl.sh):
#  1. build tools/ps3/pthread/ps3_pthread.c (POSIX threads over PSL1GHT's lv2 calls)
#     and install it as $PS3DEV/ppu/powerpc64-ps3-elf/lib/libpthread.a;
#  2. rebuild GCC 13.2 + newlib with --enable-threads=posix in a separate build
#     directory, so libstdc++ gets std::thread, std::mutex and std::condition_variable.
# Configure flags are the ones in ps3toolchain's scripts/002-gcc-newlib-PPU.sh, except
# the thread model. Log: /root/src/ps3-threads-build.log
set -eo pipefail
export PS3DEV=/usr/local/ps3dev
export PSL1GHT=$PS3DEV
export PATH=$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DEV/spu/bin:$PATH
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SRC=/root/src/ps3toolchain/build/gcc-13.2.0
LOG=/root/src/ps3-threads-build.log
exec > >(tee "$LOG") 2>&1
echo "threads build started $(date -u +%FT%TZ)"

# newlib 1.20 defines _POSIX_THREADS only for RTEMS, Xilinx and Cygwin, so on the PS3
# <pthread.h> and the pthread types are hidden; GCC then falls back to the "single"
# thread model even with --enable-threads. Enable them for the PPU in sys/features.h,
# both in the source tree (the rebuild reinstalls headers) and in the installed copy.
enable_posix_threads() {
    local file="$1"
    [ -f "$file" ] || return 0
    grep -q 'nfshp2: POSIX threads on the PS3 PPU' "$file" && return 0
    sed -i 's|^#ifdef __rtems__|/* nfshp2: POSIX threads on the PS3 PPU (tools/ps3/pthread/ps3_pthread.c) */\n#ifdef __PPU__\n#define _POSIX_THREADS 1\n#define _UNIX98_THREAD_MUTEX_ATTRIBUTES 1\n#endif\n\n#ifdef __rtems__|' "$file"
    echo "enabled _POSIX_THREADS in $file"
}
enable_posix_threads /root/src/ps3toolchain/build/newlib-1.20.0/newlib/libc/include/sys/features.h
enable_posix_threads "$PS3DEV/ppu/powerpc64-ps3-elf/include/sys/features.h"

# GCC's gthr-posix.h names sched_yield, which glibc's <pthread.h> brings in through
# <sched.h>; newlib's includes only <sys/sched.h>. Include <sched.h> as glibc does.
include_sched() {
    local file="$1"
    [ -f "$file" ] || return 0
    grep -q 'nfshp2: sched_yield' "$file" && return 0
    sed -i 's|^#include <sys/sched.h>|#include <sys/sched.h>\n#include <sched.h> /* nfshp2: sched_yield, as glibc provides it */|' "$file"
    echo "added <sched.h> to $file"
}
include_sched /root/src/ps3toolchain/build/newlib-1.20.0/newlib/libc/include/pthread.h
include_sched "$PS3DEV/ppu/powerpc64-ps3-elf/include/pthread.h"

install_pthread() {
    local work=/root/src/ps3-pthread
    mkdir -p "$work"
    powerpc64-ps3-elf-gcc -O2 -Wall -Wextra -I"$PS3DEV/ppu/include" \
        -c "$REPO/tools/ps3/pthread/ps3_pthread.c" -o "$work/ps3_pthread.o"
    powerpc64-ps3-elf-ar rcs "$work/libpthread.a" "$work/ps3_pthread.o"
    install -m 644 "$work/libpthread.a" "$PS3DEV/ppu/powerpc64-ps3-elf/lib/libpthread.a"
    echo "installed libpthread.a"
}

install_pthread

mkdir -p "$SRC/build-ppu-posix"
cd "$SRC/build-ppu-posix"
CFLAGS="-Wno-int-conversion" CXXFLAGS="-Wno-int-conversion" ../configure --prefix="$PS3DEV/ppu" --target="powerpc64-ps3-elf" \
    --disable-dependency-tracking \
    --disable-libcc1 \
    --disable-libstdcxx-pch \
    --disable-multilib \
    --disable-nls \
    --disable-shared \
    --disable-win32-registry \
    --enable-languages="c,c++" \
    --enable-long-double-128 \
    --enable-lto \
    --enable-threads=posix \
    --with-cpu="cell" \
    --with-newlib \
    --enable-newlib-multithread \
    --enable-newlib-hw-fp \
    --with-system-zlib
make -j "$(nproc)" all
make MULTIOSDIR=. install

# The reinstall leaves libpthread.a alone, but install it again in case newlib's
# install replaced the library directory contents.
install_pthread
echo "thread model: $(powerpc64-ps3-elf-g++ -v 2>&1 | grep 'Thread model')"
echo "threads build finished $(date -u +%FT%TZ)"
