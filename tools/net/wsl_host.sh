#!/bin/bash
# Host side of tools/net/pc_pair.ps1 (run in WSL as root): scripted headless host, seed 20261202.
OUT=/root/build/pcpair; rm -rf $OUT; mkdir -p $OUT; cd $OUT
ISO="/mnt/c/Projects/nfshp2/_references/ps2/Need for Speed - Hot Pursuit 2 (USA).iso"
# HP2_HOST_DELAY: frames before the menu presses start (time for a player to join from a menu).
D=${HP2_HOST_DELAY:-0}
S="$((D+300))=Start,$((D+420))=Start"; for f in $(seq 540 120 2400); do S="$S,$((D+f))=Cross"; done
for f in $(seq 2500 37 9000); do S="$S,$((D+f))=Cross,$((D+f+12))=Left"; done
HP2_NET=host HP2_INPUT_SCRIPT_NET=1 HP2_RACE_SEED=20261202 HP2_INPUT_SCRIPT="$S" timeout 600 /root/build/nfshp2-x64/NFSHP2Headless "$ISO" "${1:-180}" headless.log save > stdout.txt 2>&1
echo "host exit $?"; grep -E "net\.(peer|ready|race|lost|status)" headless.log | head -8 | cut -c1-150; grep -c sim.check headless.log
