"""Compare the sim.check lines (main.cpp) of two runs racing the same HP2_RACE_SEED / race_seed.txt:
  python -B tools/simcheck_compare.py A.log B.log
Logs may be whole session logs (PC, PS3 nfshp2.log, headless) or extracted sim.check lines.
Lines are matched by world loop within each race (a race restarts at loop=0); prints the first
difference of each race, or that they agree."""
import re
import sys


def races(path):
    result, current = [], None
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.search(r'sim\.(check|car) (loop=(-?\d+) .*)$', line.strip())
        if not m:
            continue
        loop = int(m.group(3))
        if m.group(1) == 'check' and (loop == 0 or current is None):
            current = {}
            result.append(current)
        if current is None:
            continue
        slot = re.search(r'slot=(\d+)', m.group(2))
        # Car lines (HP2_SIM_CHECK_CARS) sort after their loop's check line.
        current[(loop, int(slot.group(1)) if slot else -1)] = m.group(2)
    return result


a, b = races(sys.argv[1]), races(sys.argv[2])
print(f'races: {len(a)} and {len(b)}')
for index, (ra, rb) in enumerate(zip(a, b)):
    common = sorted(set(ra) & set(rb))
    diff = next((loop for loop in common if ra[loop] != rb[loop]), None)
    if diff is None:
        print(f'race {index}: {len(common)} common lines agree (to loop {common[-1][0] if common else "-"})')
    else:
        print(f'race {index}: first difference at loop {diff[0]} ({len(common)} common lines)')
        for key in [k for k in common if k[0] == diff[0] and ra[k] != rb[k]][:6]:
            print('  A:', ra[key])
            print('  B:', rb[key])
