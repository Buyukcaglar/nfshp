#!/bin/bash
# Headless client in WSL joining a network race host by address (run as root):
#   bash tools/net/wsl_join.sh HOST_IP [seconds=400]
# Steers left and right through the race; log in /root/build/netjoin/headless.log.
OUT=/root/build/netjoin; rm -rf $OUT; mkdir -p $OUT; cd $OUT
ISO="/mnt/c/Projects/nfshp2/_references/ps2/Need for Speed - Hot Pursuit 2 (USA).iso"
S=""; for f in $(seq 1500 53 40000); do S="$S$f=Left,$((f+20))=Right,"; done
HP2_NET="join:$1" HP2_INPUT_SCRIPT_NET=1 HP2_INPUT_SCRIPT="$S" timeout 900 /root/build/nfshp2-x64/NFSHP2Headless "$ISO" "${2:-400}" headless.log save > stdout.txt 2>&1
echo "client exit $?"; grep -E "net\.(welcome|race|lost|quit)" headless.log | head -6 | cut -c1-150; grep -c sim.check headless.log
