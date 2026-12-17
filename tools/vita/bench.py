"""Frame time of one `race.py --bench` run over a fixed range of race frames, or two compared.

With the even_step test switch every step covers 2/60 s, so a seeded race simulates and draws
the same frames in every run and their times compare directly; without it a faster build takes
shorter steps and reaches other scenes, and runs of one build differ by several ms.

  python -I tools/vita/bench.py RUN.log [BASE.log] [first=120] [last=1500]
"""
import re
import sys


def load(path):
    text = open(path, encoding='utf-8', errors='replace').read()
    marks = {}
    for m in re.finditer(r'^\s*(\d+) sim\.check loop=(\d+) (.*)$', text, re.M):
        loop = int(m.group(2))
        if loop == 0:
            marks = {}  # a later race of the same session
        marks[loop] = (int(m.group(1)), m.group(3))
    return marks


def main():
    paths = [a for a in sys.argv[1:] if not a.isdigit()]
    numbers = [int(a) for a in sys.argv[1:] if a.isdigit()]
    first, last = (numbers + [120, 1500][len(numbers):])[:2]
    runs = [load(p) for p in paths]
    last = min([last] + [max(r) for r in runs])
    for path, marks in zip(paths, runs):
        loops = [n for n in sorted(marks) if first <= n <= last]
        per = [(marks[b][0] - marks[a][0]) / (b - a) for a, b in zip(loops, loops[1:])]
        mean = (marks[loops[-1]][0] - marks[loops[0]][0]) / (loops[-1] - loops[0])
        print('%-14s frames %d..%d  %.2f ms  %.1f fps  each 60: %s' % (path.replace('\\', '/').split('/')[-1], loops[0], loops[-1],
            mean, 1000 / mean, ' '.join('%.0f' % p for p in per)))
    if len(runs) == 2:
        different = [n for n in sorted(runs[0]) if n in runs[1] and runs[0][n][1] != runs[1][n][1]]
        print('simulation:', 'identical' if not different else 'differs from frame %d' % different[0])


if __name__ == '__main__':
    main()
