#!/usr/bin/env bash
# Build the open PS3 toolchain (ps3dev/ps3toolchain: GCC 13.2 PPU, SPU compiler, PSL1GHT)
# inside WSL. Run as root in the Ubuntu-24.04 distribution:
#
#   wsl -d Ubuntu-24.04 -u root -- bash /mnt/c/Projects/nfshp2/tools/ps3/build_toolchain_wsl.sh
#
# Installs to /usr/local/ps3dev. Steps 003/007 (gdb) and 009 (ps3libraries) are left out;
# they are not needed to build the game. The toolchain commit is pinned so that every
# machine gets the same compiler.
set -eo pipefail

TOOLCHAIN_REPO=https://github.com/ps3dev/ps3toolchain
TOOLCHAIN_COMMIT=de85d7d5d11dc0a99d823ece3d440eea46c34d0f
SRC=/root/src/ps3toolchain
LOG=/root/src/ps3toolchain-build.log

export PS3DEV=/usr/local/ps3dev
export PSL1GHT=$PS3DEV
export PATH=$PATH:$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DEV/spu/bin

mkdir -p /root/src "$PS3DEV"
if [ ! -d "$SRC/.git" ]; then
    git clone -q "$TOOLCHAIN_REPO" "$SRC"
fi
git -C "$SRC" fetch -q origin
git -C "$SRC" checkout -q "$TOOLCHAIN_COMMIT"

cd "$SRC"
echo "toolchain build started $(date -u +%FT%TZ) at commit $TOOLCHAIN_COMMIT" | tee "$LOG"
./toolchain.sh 1 2 4 5 6 8 >> "$LOG" 2>&1
echo "toolchain build finished $(date -u +%FT%TZ)" | tee -a "$LOG"
"$PS3DEV/ppu/bin/ppu-g++" --version | head -1 | tee -a "$LOG"
