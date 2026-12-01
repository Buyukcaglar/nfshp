#!/bin/bash
# Compile probe: syntax-check every engine source file with the PS3 PPU compiler
# (ps3toolchain GCC, built by tools/ps3/build_toolchain_wsl.sh). Run inside WSL:
#   bash tools/ps3/probe_ps3.sh <source-list> <output-dir>
# The source list holds repository-relative .cpp paths, one per line.
set -u
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
LIST="$1"
OUT="$2"
CXX="${PS3DEV:-/usr/local/ps3dev}/ppu/bin/powerpc64-ps3-elf-g++"
PS3_CXXFLAGS="${PS3_CXXFLAGS:--D_GLIBCXX_USE_C99_STDIO=1 -D_GLIBCXX_USE_C99_STDLIB=1 -include $REPO/src/host/ps3/cxx_compat.hpp}"
# (Not _GLIBCXX_USE_C99_MATH_TR1: newlib 1.20 lacks the long double functions and double_t.)
export PS3_CXXFLAGS
mkdir -p "$OUT"
: > "$OUT/failed.txt"
probe() {
    local src="$1"
    local log="$OUT/$(echo "$src" | tr '/' '_').log"
    # gnu++17: newlib hides C99 functions (snprintf, trunc, hypot...) under strict ANSI.
    # libstdc++'s configure left its C99 wrappers off against newlib 1.20; they are
    # header-only, so PS3 builds switch them on (PS3_CXXFLAGS, also used by the build).
    if "$CXX" -std=gnu++17 $PS3_CXXFLAGS -fsyntax-only -Wall -Wextra -I"$REPO/src" -I"$REPO" -I"$REPO/indep/inc" \
        "$REPO/$src" > "$log" 2>&1; then
        echo "ok   $src"
    else
        echo "FAIL $src"
        echo "$src" >> "$OUT/failed.txt"
    fi
}
export -f probe
export REPO OUT CXX
tr -d '\r' < "$LIST" | xargs -P "$(nproc)" -I{} bash -c 'probe "$@"' _ {} > "$OUT/summary.txt"
echo "files: $(wc -l < "$OUT/summary.txt")  failed: $(wc -l < "$OUT/failed.txt")"
# The most common first errors across all failing files.
grep -h -m1 'error:' "$OUT"/*.log 2>/dev/null | sed -E 's/^[^ ]+ error: //' | sort | uniq -c | sort -rn | head -25
