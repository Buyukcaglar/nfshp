#!/bin/bash
# Build the PS3 game (CMake target NFSHP2PS3) and package it as an installable PKG,
# following PSL1GHT's ppu_rules recipe. Run as root in WSL after build_threads_wsl.sh:
#   wsl -u root -- bash /mnt/c/Projects/nfshp2/tools/ps3/build_ps3_wsl.sh [RelWithDebInfo|Release|Debug]
# Objects go to /root/build/nfshp2-ps3 (WSL disk, much faster than /mnt/c).
# Output: build/ps3/game/NFHP30001.pkg (title "Need for Speed: Hot Pursuit 2").
# HP2_PS3_LTO=ON in the environment builds with link-time optimization (no measurable gain, run 82).
set -eo pipefail
export PS3DEV=/usr/local/ps3dev
export PSL1GHT=$PS3DEV
export PATH=$PS3DEV/bin:$PS3DEV/ppu/bin:$PATH
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
CONFIG="${1:-RelWithDebInfo}"
WORK="${HP2_PS3_WORK:-/root/build/nfshp2-ps3}" # another checkout needs its own
OUT="$REPO/build/ps3/game"
APPID=NFHP30001
CONTENTID=UP0001-${APPID}_00-0000000000000000
TITLE="Need for Speed: Hot Pursuit 2"

cmake -S "$REPO" -B "$WORK" -G Ninja -DCMAKE_BUILD_TYPE="$CONFIG" \
    -DCMAKE_TOOLCHAIN_FILE="$REPO/cmake/ps3.toolchain.cmake" -DHP2_ENABLE_VULKAN=OFF     -DHP2_PS3_FUNCTION_TRACE="${HP2_PS3_TRACE:-OFF}" -DHP2_PS3_LTO="${HP2_PS3_LTO:-OFF}" > "$WORK.configure.log" 2>&1 \
    || { cat "$WORK.configure.log"; exit 1; }
ninja -C "$WORK" NFSHP2PS3

rm -rf "$OUT"
mkdir -p "$OUT/pkg/USRDIR"
cp "$WORK/NFSHP2PS3.elf" "$OUT/NFSHP2PS3.elf"
powerpc64-ps3-elf-strip "$WORK/NFSHP2PS3.elf" -o "$OUT/NFSHP2PS3.stripped.elf"
sprxlinker "$OUT/NFSHP2PS3.stripped.elf"
make_self_npdrm "$OUT/NFSHP2PS3.stripped.elf" "$OUT/pkg/USRDIR/EBOOT.BIN" "$CONTENTID" > /dev/null
cp "$REPO/src/resources/ps3/ICON0.PNG" "$OUT/pkg/ICON0.PNG"
sfo --title "$TITLE" --appid "$APPID" -f "$REPO/src/resources/ps3/sfo.xml" "$OUT/pkg/PARAM.SFO"
pkg --contentid "$CONTENTID" "$OUT/pkg/" "$OUT/$APPID.pkg" > /dev/null
package_finalize "$OUT/$APPID.pkg"
ls -l "$OUT/$APPID.pkg"
