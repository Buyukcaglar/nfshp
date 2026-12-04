#!/bin/bash
# Cross-platform determinism check, headless part (run as root in WSL):
#   bash tools/simcheck_wsl.sh x64|ppc64 NAME [seconds=150]
# Runs the attract-mode demo race (no input) with HP2_RACE_SEED and the virtual clock and
# writes the sim.check lines (main.cpp) to /root/build/simcheck/NAME.txt. Compare two runs,
# or a run with a PS3/PC log, with tools/simcheck_compare.py.
set -eo pipefail
REPO="$(cd "$(dirname "$0")/.." && pwd)"
ARCH="$1"; NAME="$2"; SECONDS_TO_RUN="${3:-150}"
ISO="${HP2_ISO:-$REPO/_references/ps2/Need for Speed - Hot Pursuit 2 (USA).iso}"
OUT=/root/build/simcheck/$NAME; rm -rf "$OUT"; mkdir -p "$OUT"; cd "$OUT"
if [ "$ARCH" = ppc64 ]; then
    ninja -C /root/build/nfshp2-ppc64 NFSHP2Headless > /dev/null
    RUN="qemu-ppc64 /root/build/nfshp2-ppc64/NFSHP2Headless"
else
    ninja -C /root/build/nfshp2-x64 NFSHP2Headless > /dev/null
    RUN=/root/build/nfshp2-x64/NFSHP2Headless
fi
HP2_SIM_CHECK_CARS=1 HP2_VIRTUAL_CLOCK=1 HP2_RACE_SEED=${HP2_RACE_SEED:-20261202} timeout 7200 $RUN "$ISO" "$SECONDS_TO_RUN" headless.log save || true
grep -E "sim.(check|car)" headless.log > "/root/build/simcheck/$NAME.txt" || true
echo "$NAME: $(wc -l < /root/build/simcheck/$NAME.txt) sim.check lines"
