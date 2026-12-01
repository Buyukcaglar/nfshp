#!/bin/bash
# Map PS3 crash addresses from nfshp2.log ("crash" / "crash.stack" lines) to source lines,
# using the unstripped ELF of the last build_ps3_wsl.sh run:
#   wsl -u root -- bash tools/ps3/addr2line_wsl.sh 0x1234 0x5678 ...
REPO="$(cd "$(dirname "$0")/../.." && pwd)"
/usr/local/ps3dev/ppu/bin/powerpc64-ps3-elf-addr2line -f -C -i -p -e "$REPO/build/ps3/game/NFSHP2PS3.elf" "$@"
