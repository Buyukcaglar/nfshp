#!/bin/bash
# Build the headless host for big-endian PowerPC Linux and run it under qemu-ppc64 against
# the disc image: a stand-in for the PS3 with full debugging. Run as root in WSL:
#   bash tools/ppc64/run_headless.sh [seconds=60] [gdb]
# With "gdb", the run stops on a crash and prints a backtrace.
# Needs: apt install g++-powerpc64-linux-gnu qemu-user gdb-multiarch cmake ninja-build
set -eo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SECONDS_TO_RUN="${1:-60}"
WORK=/root/build/nfshp2-ppc64
OUT=/root/build/nfshp2-ppc64-run
ISO="${HP2_ISO:-$REPO/_references/ps2/Need for Speed - Hot Pursuit 2 (USA).iso}"

cmake -S "$REPO" -B "$WORK" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_TOOLCHAIN_FILE="$REPO/cmake/ppc64-linux.toolchain.cmake" -DHP2_ENABLE_VULKAN=OFF > "$WORK.configure.log" 2>&1 \
    || { cat "$WORK.configure.log"; exit 1; }
ninja -C "$WORK" NFSHP2Headless
mkdir -p "$OUT"
cd "$OUT"
if [ "$2" = "gdb" ]; then
    qemu-ppc64 -g 12345 "$WORK/NFSHP2Headless" "$ISO" "$SECONDS_TO_RUN" "$OUT/headless.log" "$OUT/save" &
    sleep 1
    gdb-multiarch -q -batch -ex "set pagination off" -ex "target remote :12345" -ex continue \
        -ex "bt 30" -ex "info registers pc lr" -ex "thread apply all bt 8" "$WORK/NFSHP2Headless" || true
    wait || true
else
    set +e
    timeout $((SECONDS_TO_RUN + 600)) qemu-ppc64 "$WORK/NFSHP2Headless" "$ISO" "$SECONDS_TO_RUN" "$OUT/headless.log" "$OUT/save"
    echo "exit=$?"
fi
tail -25 "$OUT/headless.log"
