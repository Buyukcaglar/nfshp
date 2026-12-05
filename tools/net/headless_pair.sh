#!/bin/bash
# Network race between two headless hosts on one machine (run as root in WSL):
#   bash tools/net/headless_pair.sh [seconds=150] [x64|ppc64 for the client]
# The host walks the menus into a quick race (Start, Start, Cross...) with HP2_NET=host; the
# client finds it by broadcast and launches the host's race. Both press buttons during the race
# at different moments, so the race depends on the exchanged inputs. Logs in
# /root/build/netpair/{host,client}; their sim.check lines must agree.
set -eo pipefail
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
SECONDS_TO_RUN="${1:-150}"
CLIENT_ARCH="${2:-x64}"
ISO="${HP2_ISO:-$REPO/_references/ps2/Need for Speed - Hot Pursuit 2 (USA).iso}"
OUT=/root/build/netpair
rm -rf "$OUT"; mkdir -p "$OUT/host" "$OUT/client"
ninja -C /root/build/nfshp2-x64 NFSHP2Headless > /dev/null
HOST_BIN=/root/build/nfshp2-x64/NFSHP2Headless
CLIENT_RUN=$HOST_BIN
if [ "$CLIENT_ARCH" = ppc64 ]; then
    ninja -C /root/build/nfshp2-ppc64 NFSHP2Headless > /dev/null
    CLIENT_RUN="qemu-ppc64 /root/build/nfshp2-ppc64/NFSHP2Headless"
fi
# Menus: Start twice, then Cross until the race runs; then driving input.
HOST_SCRIPT="300=Start,420=Start"
for f in $(seq 540 120 2400); do HOST_SCRIPT="$HOST_SCRIPT,$f=Cross"; done
for f in $(seq 2500 37 9000); do HOST_SCRIPT="$HOST_SCRIPT,$f=Cross,$((f+12))=Left"; done
# HP2_PAIR_HOST_EXTRA: more host presses, e.g. "4000=Start" (pause; the next Cross resumes).
[ -n "$HP2_PAIR_HOST_EXTRA" ] && HOST_SCRIPT="$HOST_SCRIPT,$HP2_PAIR_HOST_EXTRA"
CLIENT_SCRIPT=""
for f in $(seq 1500 53 12000); do CLIENT_SCRIPT="$CLIENT_SCRIPT$f=Left,$((f+20))=Right,"; done
(cd "$OUT/client" && HP2_NET=join HP2_INPUT_SCRIPT_NET=1 HP2_INPUT_SCRIPT="$CLIENT_SCRIPT"     timeout 900 $CLIENT_RUN "$ISO" "$SECONDS_TO_RUN" headless.log save > stdout.txt 2>&1) &
CLIENT_PID=$!
sleep 1
(cd "$OUT/host" && HP2_NET=host HP2_INPUT_SCRIPT_NET=1 HP2_RACE_SEED=20261202 HP2_INPUT_SCRIPT="$HOST_SCRIPT"     timeout 900 $HOST_BIN "$ISO" "$SECONDS_TO_RUN" headless.log save > stdout.txt 2>&1) &
HOST_PID=$!
wait $HOST_PID || true
wait $CLIENT_PID || true
for side in host client; do
    echo "== $side"; grep -E "net\.|application.state" "$OUT/$side/headless.log" | head -40 | cut -c1-170
    grep -c "sim.check" "$OUT/$side/headless.log" || true
done
python3 -B "$REPO/tools/simcheck_compare.py" "$OUT/host/headless.log" "$OUT/client/headless.log"
