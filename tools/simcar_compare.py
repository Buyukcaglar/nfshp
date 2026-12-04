"""First sim.car line (seeded test runs, main.cpp) that differs between two logs.

  python -I tools/simcar_compare.py A.log B.log
"""
import re
import sys


def cars(path):
    out = {}
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.search(r'sim\.car loop=(\d+) slot=(\d+) (.*)', line)
        if m:
            out.setdefault((int(m.group(1)), int(m.group(2))), m.group(3).strip())
    return out


a, b = cars(sys.argv[1]), cars(sys.argv[2])
common = sorted(set(a) & set(b))
print('%d common car lines' % len(common))
for key in common:
    if a[key] != b[key]:
        print('first difference: loop %d slot %d' % key)
        print('  A:', a[key])
        print('  B:', b[key])
        loop = key[0]
        others = [k[1] for k in common if k[0] == loop and a[k] != b[k]]
        print('  slots differing at that loop:', others)
        break
else:
    print('all agree')
