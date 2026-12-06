"""Run the Vita build in Vita3K into a quick race, with no one at the keyboard.

  python -I tools/vita/v3k_race.py [SECONDS] [--seed=N] [--no-autopilot] [--keep]

Installs nothing: run tools/vita/run_vita3k.ps1 (or Vita3K with the VPK) once after a build,
or pass --install to install build/vita/NFSHP2Vita.vpk first. The menus are driven through
the host's test switches in Vita3K's ux0 (test_hold.txt: one button for 0.4 s, then released),
step by step, each step waiting for the log's next screen, as tools/ps3/race.py does on the
PS3: Start, Start, Cross, Cross, then Cross until the race runs (race_state=3). With the
autopilot (default) and a race seed (default 20261202) the AI drives the same event each time.
After SECONDS in the race (default 60) the emulator is closed; the log is copied to
build/vita/runs/v3k_last.log and its profile lines from the race are printed.
"""
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
VITA3K = os.environ.get('VITA3K', r'C:\Program Files\Vita3K\Vita3K.exe')
UX0 = os.path.join(os.environ['APPDATA'], 'Vita3K', 'Vita3K', 'ux0')
DATA = os.path.join(UX0, 'data', 'nfshp2')
LOG = os.path.join(DATA, 'nfshp2.log')
RUNS = os.path.join(ROOT, 'build', 'vita', 'runs')

args = [a for a in sys.argv[1:] if not a.startswith('--')]
SECONDS = int(args[0]) if args else 60
SEED = '20261202'
for a in sys.argv:
    if a.startswith('--seed='):
        SEED = a.split('=', 1)[1]


def stamp():
    return time.strftime('%H:%M:%S')


def say(*parts):
    print(stamp(), *parts, flush=True)


def text():
    try:
        return open(LOG, 'rb').read().decode('utf-8', 'replace')
    except OSError:
        return ''


def states(t):
    return re.findall(r'application\.state (.*)', t)


def write(name, content):
    with open(os.path.join(DATA, name), 'w') as f:
        f.write(content)


def remove(name):
    try:
        os.remove(os.path.join(DATA, name))
    except OSError:
        pass


def press(button):
    write('test_hold.txt', button)
    time.sleep(0.4)
    write('test_hold.txt', 'none')


def step(button, done, tries=8, wait=4.0):
    for attempt in range(tries):
        press(button)
        deadline = time.time() + wait
        while time.time() < deadline:
            t = text()
            if done(t):
                return t
            time.sleep(0.25)
        say('no change after', button, 'try', attempt + 1)
    raise SystemExit('menu did not react to ' + button)


def main():
    os.makedirs(RUNS, exist_ok=True)
    for name in ('test_hold.txt', 'autopilot.txt', 'race_seed.txt', 'stall_dump.txt', 'nfshp2.log', 'nfshp2_error.txt'):
        remove(name)
    if '--install' in sys.argv:
        subprocess.run([VITA3K, '--frontend', 'sdl', os.path.join(ROOT, 'build', 'vita', 'NFSHP2Vita.vpk')],
                       cwd=os.path.dirname(VITA3K), timeout=600, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    emu_log = open(os.path.join(RUNS, 'v3k_emulator.log'), 'w')
    proc = subprocess.Popen([VITA3K, '--frontend', 'sdl', '-r', 'NFHP20001'], cwd=os.path.dirname(VITA3K),
                            stdout=emu_log, stderr=subprocess.STDOUT)
    try:
        # 1. Boot: the title screen (a few application states).
        for _ in range(120):
            if len(states(text())) >= 3 or proc.poll() is not None:
                break
            time.sleep(0.5)
        t = text()
        if proc.poll() is not None or len(states(t)) < 3:
            raise SystemExit('game did not reach the menus')
        say('menus reached:', states(t)[-1][:80])
        if '--no-autopilot' not in sys.argv:
            write('autopilot.txt', '1')
        write('race_seed.txt', SEED)
        time.sleep(1.5)  # the host reads its switches every 30 frames
        # 2. Menus.
        for button in ('start', 'start', 'cross', 'cross'):
            before = len(states(t))
            t = step(button, lambda x, b=before: len(states(x)) > b)
            say(button, '->', states(t)[-1][:90])
        for _ in range(12):
            if re.search(r'race_state=3', ''.join(states(t)[-3:])):
                break
            before = len(states(t))
            t = step('cross', lambda x, b=before: len(states(x)) > b or 'race_state=3' in ''.join(states(x)[-3:]),
                     wait=8.0)
            say('cross ->', states(t)[-1][:90])
        else:
            raise SystemExit('race did not start')
        say('race running:', states(t)[-1][:120])
        start = len(t)
        end = time.time() + SECONDS
        while time.time() < end and proc.poll() is None:
            time.sleep(1)
        t = text()
        for line in t[start:].splitlines():
            if re.search(r'profile\.ms |gxm\.stats|memory when|watchdog|session\.(fatal|terminate)|race_state', line):
                print(line[:260])
    finally:
        if '--keep' not in sys.argv and proc.poll() is None:
            proc.kill()
            proc.wait()
        emu_log.close()
        for name in ('test_hold.txt', 'autopilot.txt', 'race_seed.txt'):
            remove(name)
        shutil.copyfile(LOG, os.path.join(RUNS, 'v3k_last.log')) if os.path.exists(LOG) else None
        say('game still running at the end:', proc.poll() is None, '| log:', os.path.join(RUNS, 'v3k_last.log'))


if __name__ == '__main__':
    main()
