"""Read a PS Vita core dump (ux0:data/psp2core-*.psp2dmp) of NFSHP2Vita.

  python -I tools/vita/coredump.py DUMP [ELF] [--stack N]

DUMP is the gzip-compressed ELF core file the system writes when an application faults
(also when the host's stall watchdog faults on purpose: stall_dump.txt). ELF is the
unstripped NFSHP2Vita from the build that ran (default: the VitaSDK build folder below).

For each thread: its name, state, PC and LR mapped to functions and source lines, then a
rough backtrace: the words on its stack (N KB, default 16) that point into our code, in
stack order. Addresses are moved from where the module was loaded (MODULE_INFO) to the
ELF's own addresses before addr2line sees them.
"""
import gzip
import os
import struct
import subprocess
import sys

VITASDK = os.environ.get('VITASDK', 'C:/projects/NFSSE-Dev/build/toolchain/vitasdk')
DEFAULT_ELF = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'build', 'vita', 'cmake', 'NFSHP2Vita')
ELF_BASE = 0x81000000  # the text segment's address in the unrelocated ELF
MODULE_NAME = b'NFSHP2Vita'

THREAD_INFO, THREAD_REG_INFO, MODULE_INFO = 4099, 4100, 4101


def load(path):
    data = open(path, 'rb').read()
    if data[:2] == b'\x1f\x8b':
        data = gzip.decompress(data)
    if data[:4] != b'\x7fELF':
        raise SystemExit('not an ELF core file: ' + path)
    return data


def notes_and_segments(core):
    phoff = struct.unpack_from('<I', core, 0x1c)[0]
    phnum = struct.unpack_from('<H', core, 0x2c)[0]
    notes, segments = {}, []
    for i in range(phnum):
        kind, off, vaddr, _, filesz, _, _, _ = struct.unpack_from('<8I', core, phoff + 32 * i)
        if kind == 4:
            p = off
            while p < off + filesz:
                nsz, dsz, typ = struct.unpack_from('<3I', core, p)
                dp = p + 12 + ((nsz + 3) & ~3)
                notes[typ] = core[dp:dp + dsz]
                p = dp + ((dsz + 3) & ~3)
        elif kind == 1 and filesz:
            segments.append((vaddr, off, filesz))
    return notes, segments


def module_base(modules):
    """Our module's first segment address: the first page-aligned word in the user code range
    after its name."""
    at = modules.find(MODULE_NAME)
    if at < 0:
        return None
    start = (at + len(MODULE_NAME) + 3) & ~3
    for p in range(start, min(at + 0x100, len(modules) - 4), 4):
        word = struct.unpack_from('<I', modules, p)[0]
        if 0x81000000 <= word < 0x82000000 and (word & 0xfff) == 0:
            return word
    return None


def read(core, segments, address, size):
    for vaddr, off, filesz in segments:
        if vaddr <= address and address + size <= vaddr + filesz:
            return core[off + address - vaddr: off + address - vaddr + size]
    return None


def symbolize(elf, addresses):
    if not addresses:
        return {}
    tool = os.path.join(VITASDK, 'bin', 'arm-vita-eabi-addr2line')
    out = subprocess.run([tool, '-f', '-C', '-e', elf] + ['0x%x' % a for a in addresses],
                         capture_output=True, text=True).stdout.splitlines()
    result = {}
    for i, a in enumerate(addresses):
        func = out[2 * i] if 2 * i < len(out) else '?'
        line = out[2 * i + 1] if 2 * i + 1 < len(out) else '?'
        result[a] = '%s  %s' % (func, os.path.basename(line) if line != '??:?' else '')
    return result


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    stack_kb = 16
    if '--stack' in sys.argv:
        stack_kb = int(sys.argv[sys.argv.index('--stack') + 1])
        args = [a for a in args if a != str(stack_kb)]
    if not args:
        raise SystemExit(__doc__)
    core = load(args[0])
    elf = args[1] if len(args) > 1 else DEFAULT_ELF
    notes, segments = notes_and_segments(core)
    base = module_base(notes.get(MODULE_INFO, b''))
    if base is None:
        raise SystemExit('module %s not found in the dump' % MODULE_NAME.decode())
    shift = base - ELF_BASE
    lo, hi = base, base + 0x800000  # the text segment is smaller than 8 MB
    print('module %s loaded at 0x%08x (shift 0x%x)' % (MODULE_NAME.decode(), base, shift))

    info = notes.get(THREAD_INFO, b'')
    names = {}
    count = struct.unpack_from('<I', info, 4)[0] if len(info) >= 8 else 0
    stride = (len(info) - 8) // count if count else 0
    for i in range(count):
        t = info[8 + stride * i: 8 + stride * (i + 1)]
        uid = struct.unpack_from('<I', t, 4)[0]
        names[uid] = (t[8:40].split(b'\0')[0].decode('latin1'), struct.unpack_from('<H', t, 0x30)[0],
                      struct.unpack_from('<I', t, 0x74)[0])

    regs = notes.get(THREAD_REG_INFO, b'')
    count = struct.unpack_from('<I', regs, 4)[0] if len(regs) >= 8 else 0
    stride = (len(regs) - 8) // count if count else 0
    threads = []
    for i in range(count):
        r = regs[8 + stride * i: 8 + stride * (i + 1)]
        g = struct.unpack_from('<17I', r, 4)
        threads.append((g[0], g[14], g[15], g[16]))

    wanted = set()
    stacks = {}
    for tid, sp, lr, pc in threads:
        for a in (pc, lr):
            if lo <= a < hi:
                wanted.add((a & ~1) - shift)
        words = []
        mem = read(core, segments, sp & ~3, stack_kb * 1024)
        if mem is None:  # the stack's end may be nearer than N KB
            for size in (8192, 4096, 1024, 256):
                mem = read(core, segments, sp & ~3, size)
                if mem:
                    break
        if mem:
            for (w,) in struct.iter_unpack('<I', mem[:len(mem) & ~3]):
                if lo <= w < hi and (w & 1):  # Thumb return addresses are odd
                    words.append((w & ~1) - shift - 2)
        stacks[tid] = words
        wanted.update(words)
    syms = symbolize(elf, sorted(wanted))

    for tid, sp, lr, pc in threads:
        name, status, stop = names.get(tid, ('?', 0, 0))
        print('\n== thread %s uid=0x%08x status=0x%x stop=0x%x sp=0x%08x' % (name, tid, status, stop, sp))
        for label, a in (('pc', pc), ('lr', lr)):
            mapped = (a & ~1) - shift
            where = syms.get(mapped, '(system: 0x%08x)' % a) if lo <= a < hi else '(system: 0x%08x)' % a
            print('  %s %s' % (label, where))
        seen = set()
        shown = 0
        for w in stacks[tid]:
            if w in seen:
                continue
            seen.add(w)
            print('    ~ %s' % syms.get(w, '0x%x' % w))
            shown += 1
            if shown >= 24:
                break


if __name__ == '__main__':
    main()
