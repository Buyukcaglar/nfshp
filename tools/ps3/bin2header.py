#!/usr/bin/env python3
"""Embed a binary file as a 16-byte aligned C array: bin2header.py <input> <output.h> <symbol>.

Used by the PS3 build for the RSX shader programs that cgcomp produces (.vpo / .fpo); the
rsxVertexProgram / rsxFragmentProgram headers at their start are read in place."""
import sys


def main() -> int:
    source, output, symbol = sys.argv[1:4]
    with open(source, "rb") as handle:
        data = handle.read()
    lines = [", ".join(f"0x{byte:02x}" for byte in data[i:i + 16]) for i in range(0, len(data), 16)]
    with open(output, "w", encoding="ascii", newline="\n") as handle:
        handle.write(f"// Generated from {source.replace(chr(92), '/').split('/')[-1]} by tools/ps3/bin2header.py.\n")
        handle.write("#pragma once\n")
        handle.write(f"alignas(16) static const unsigned char {symbol}[] = {{\n    ")
        handle.write(",\n    ".join(lines))
        handle.write("\n};\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
