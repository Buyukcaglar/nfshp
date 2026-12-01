#!/bin/bash
# Build the PS3 C++17 runtime test (tools/ps3/threadtest) into an installable PKG,
# following PSL1GHT's ppu_rules recipe. Run as root in WSL after build_threads_wsl.sh.
# Output: build/ps3/threadtest/NFHP00099.pkg (title "nfshp2 runtime test").
set -eo pipefail
export PS3DEV=/usr/local/ps3dev
export PSL1GHT=$PS3DEV
export PATH=$PS3DEV/bin:$PS3DEV/ppu/bin:$PATH
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$REPO/build/ps3/threadtest"
APPID=NFHP00099
CONTENTID=UP0001-${APPID}_00-0000000000000000
mkdir -p "$OUT/pkg/USRDIR"

MACHDEP="-mhard-float -fmodulo-sched -ffunction-sections -fdata-sections"
powerpc64-ps3-elf-g++ -std=gnu++17 -O2 -Wall -Wextra -mcpu=cell $MACHDEP \
    -I"$PS3DEV/ppu/include" "$REPO/tools/ps3/threadtest/threadtest.cpp" \
    -L"$PS3DEV/ppu/lib" -Wl,--gc-sections \
    -Wl,--whole-archive -lpthread -Wl,--no-whole-archive -lrt -llv2 -lm \
    -o "$OUT/threadtest.elf"
powerpc64-ps3-elf-strip "$OUT/threadtest.elf" -o "$OUT/threadtest.stripped.elf"
sprxlinker "$OUT/threadtest.stripped.elf"
make_self_npdrm "$OUT/threadtest.stripped.elf" "$OUT/pkg/USRDIR/EBOOT.BIN" "$CONTENTID" > /dev/null
cp "$PS3DEV/bin/ICON0.PNG" "$OUT/pkg/ICON0.PNG"
sfo --title "nfshp2 runtime test" --appid "$APPID" -f "$PS3DEV/bin/sfo.xml" "$OUT/pkg/PARAM.SFO"
pkg --contentid "$CONTENTID" "$OUT/pkg/" "$OUT/$APPID.pkg" > /dev/null
package_finalize "$OUT/$APPID.pkg"
ls -l "$OUT/$APPID.pkg"
