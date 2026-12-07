"""Run the game on the shared PS Vita into a quick race, with no one at the controls.
  python -I tools/vita/race.py [SECONDS] [--seed=N] [--no-autopilot] [--no-profile] [--wait=S]
The same route as tools/vita/v3k_race.py (Vita3K) and tools/ps3/race.py: the menus are driven
through the host's test switch test_hold.txt (one button for 0.4 s, then released), each step
waiting for the log's next application state: Start, Start, Cross, Cross, then Cross until the
race runs (race_state=3). With the autopilot (default) and a race seed (default 20261202) the AI
drives the same event each time. --wait=S first leaves the game alone for S seconds after launch
(the intro and the title screen). After SECONDS in the race (default 60) the log is copied to
build/vita/runs/race_last.log and its profile lines from the race are printed; the game keeps
running (tools/vita/console.py close). Section timing (profile.txt) is on unless --no-profile: it
costs about 7 ms a race frame, so compare frame times with --no-profile (gxm.stats avg_frame_ms).
Book the console with VitaWorks and nfs3 first (see console.py).
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import console  # noqa: E402

DATA = console.DATA
SEED = '20261202'
for a in sys.argv:
    if a.startswith('--seed='):
        SEED = a.split('=', 1)[1]
WAIT = 0
for a in sys.argv:
    if a.startswith('--wait='):
        WAIT = int(a.split('=', 1)[1])
args = [a for a in sys.argv[1:] if not a.startswith('--')]
SECONDS = int(args[0]) if args else 60


def say(*parts):
    print(time.strftime('%H:%M:%S'), *parts, flush=True)


def states(t):
    return re.findall(r'application\.state (.*)', t)


def main():
    a = console.agent()

    def text():
        try:
            return (a.get(DATA + '/nfshp2.log') or b'').decode('utf-8', 'replace')
        except Exception:
            return ''

    def put(name, content):
        a.put(content.encode(), DATA + '/' + name)

    def press(button):
        put('test_hold.txt', button)
        time.sleep(0.4)
        put('test_hold.txt', 'none')

    def step(button, done, tries=8, wait=5.0):
        for attempt in range(tries):
            press(button)
            deadline = time.time() + wait
            while time.time() < deadline:
                t = text()
                if done(t):
                    return t
                time.sleep(1.0)
            say('no change after', button, 'try', attempt + 1)
        raise SystemExit('menu did not react to ' + button)

    for name in ('test_hold.txt', 'autopilot.txt', 'race_seed.txt', 'profile.txt'):
        try:
            a.rm(DATA + '/' + name)
        except Exception:
            pass
    if '--no-autopilot' not in sys.argv:
        put('autopilot.txt', '1')
    put('race_seed.txt', SEED)
    if '--no-profile' not in sys.argv:
        put('profile.txt', '1')
    console.launch(a)
    launched = time.time()
    for _ in range(240):
        if len(states(text())) >= 3:
            break
        time.sleep(1.0)
    t = text()
    if len(states(t)) < 3:
        raise SystemExit('game did not reach the menus')
    say('menus reached:', states(t)[-1][:80])
    while time.time() < launched + WAIT:
        time.sleep(2.0)
    for button in ('start', 'start', 'cross', 'cross'):
        before = len(states(t))
        t = step(button, lambda x, b=before: len(states(x)) > b)
        say(button, '->', states(t)[-1][:90])
    for _ in range(12):
        if re.search(r'race_state=3', ''.join(states(t)[-3:])):
            break
        before = len(states(t))
        t = step('cross', lambda x, b=before: len(states(x)) > b or 'race_state=3' in ''.join(states(x)[-3:]), wait=10.0)
        say('cross ->', states(t)[-1][:90])
    else:
        raise SystemExit('race did not start')
    say('race running:', states(t)[-1][:120])
    start = len(t)
    time.sleep(SECONDS)
    t = text()
    os.makedirs(console.RUNS, exist_ok=True)
    open(os.path.join(console.RUNS, 'race_last.log'), 'w', encoding='utf-8').write(t)
    for line in t[start:].splitlines():
        if re.search(r'profile\.ms |gxm\.stats|memory when|watchdog|session\.(fatal|terminate)|race_state', line):
            print(line[:400])


if __name__ == '__main__':
    main()
