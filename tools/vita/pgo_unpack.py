"""Unpacks a PS Vita PGO training profile (ux0:data/nfshp2/pgo.bin, src/host/vita/vita_pgo.cpp)
into the .gcda files the PGO "use" build reads: each record names the path the compiler chose
in the build directory. Usage: pgo_unpack.py pgo.bin [build directory it must be inside]."""
import os
import struct
import sys

# libgcov's own dump (not __gcov_info_to_gcda, the freestanding serializer the game uses) writes
# an object summary right after the header: runs and sum_max, the largest arc counter of the
# whole program. Without it GCC has no scale for hot and cold code (a build with such a profile
# ran 5 times slower), so it is added here: one run, the largest counter of all files.
TAG_ARCS = 0x01A10000
TAG_OBJECT_SUMMARY = 0xA1000000
HEADER = 16  # magic, version, stamp, checksum


def records(body):
    at = HEADER
    while at + 8 <= len(body):
        tag, length = struct.unpack_from('<Ii', body, at)
        at += 8
        size = 0 if length < 0 else length  # negative: that many bytes of counters, all zero
        yield tag, length, body[at:at + size]
        at += size


def largest_arc(body):
    largest = 0
    for tag, length, data in records(body):
        if tag == TAG_ARCS and length > 0:
            for (value,) in struct.iter_unpack('<q', data):
                largest = max(largest, value)
    return largest


def with_summary(body, sum_max):
    if any(tag == TAG_OBJECT_SUMMARY for tag, _, _ in records(body)):
        return body
    summary = struct.pack('<IiII', TAG_OBJECT_SUMMARY, 8, 1, min(sum_max, 0xFFFFFFFF))
    return body[:HEADER] + summary + body[HEADER:]


def main():
    data = open(sys.argv[1], 'rb').read()
    root = os.path.normcase(os.path.abspath(sys.argv[2])) if len(sys.argv) > 2 else None
    at, count, total = 0, 0, 0
    files = []
    while at < len(data):
        (name_length,) = struct.unpack_from('<I', data, at)
        at += 4
        name = data[at:at + name_length].decode('utf-8')
        at += name_length
        (length,) = struct.unpack_from('<I', data, at)
        at += 4
        body = data[at:at + length]
        at += length
        if len(body) != length:
            sys.exit(f'truncated record for {name}')
        path = os.path.abspath(name)
        if root and not os.path.normcase(path).startswith(root + os.sep):
            sys.exit(f'record outside the build directory: {name}')
        files.append((path, body))
    sum_max = max((largest_arc(body) for _, body in files), default=0)
    for path, body in files:
        body = with_summary(body, sum_max)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as out:
            out.write(body)
        count += 1
        total += len(body)
    print(f'{count} gcda files, {total} bytes, sum_max {sum_max}')


if __name__ == '__main__':
    main()
