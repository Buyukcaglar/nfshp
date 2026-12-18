"""Drive the shared PS Vita for nfshp2 tests, through VitaWorks' vwagent (vwa.py).

  python -I tools/vita/console.py COMMAND [args]

  status                 agent state: foreground app, running apps, battery
  eboot [EBOOT]          close the game, upload eboot.bin to ux0:app/NFHP20001 over the agent's
                         FTP (port 1338, verified by hash) and keep the matching unstripped ELF in
                         build/vita/elf/ (the newest is used by `dump`)
  launch                 remove the old log, unlock if needed, launch the game
  close                  close the game
  log [N]                fetch the session log to build/vita/runs/last.log, print the last N lines
  shot NAME              screenshot to build/vita/runs/NAME.png (prints the foreground app too:
                         a capture while the home screen is reported can be stale)
  switch NAME [TEXT|off] write or remove a test switch in ux0:data/nfshp2:
                         autopilot, race_seed, test_hold, stall_dump, movie_threads (see src/host/vita/vita_main.cpp)
  dump                   fetch the newest core dump and show its threads (tools/vita/coredump.py)
  cleanup                remove every test switch

The console is shared: book it with VitaWorks and nfs3 first and announce when it is free.
Never touch other titles' folders (NFS300001, NFSSE0001, ux0:data/NFS3, ux0:data/NFSSE).
"""
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.environ.get('VWA_DIR', 'C:/projects/VitaWorks/vwagent/host'))
import vwa  # noqa: E402

TITLE = 'NFHP20001'
APP = '/ux0:app/NFHP20001'
DATA = '/ux0:data/nfshp2'
BUILD = os.environ.get('HP2_VITA_BUILD', os.path.join(ROOT, 'build', 'vita', 'cmake'))
RUNS = os.path.join(ROOT, 'build', 'vita', 'runs')
ELFS = os.path.join(ROOT, 'build', 'vita', 'elf')
SWITCHES = {'bench': 'bench.txt', 'compile_shaders': 'compile_shaders.txt', 'autopilot': 'autopilot.txt', 'race_seed': 'race_seed.txt', 'test_hold': 'test_hold.txt',
            'stall_dump': 'stall_dump.txt', 'movie_threads': 'movie_threads.txt', 'serial_jobs': 'serial_jobs.txt',
            'cpu_strips': 'cpu_strips.txt', 'serial_render': 'serial_render.txt',
            'bounds_check': 'bounds_check.txt', 'sample': 'sample.txt',
            'profile': 'profile.txt', 'test': 'test.txt',
            'audio_default_priority': 'audio_default_priority.txt',
            'audio_dump': 'audio_dump.txt',
            'audio_gain': 'audio_gain.txt'}


def agent():
    return vwa.Agent()


def status(a):
    s = a.state()
    print('foreground=%s apps=%s battery=%s%% boot=%s' % (s.get('foreground'), [x.get('titleid', x) for x in s.get('apps', [])],
                                                     s.get('battery'), s.get('boot_id')))


def eboot(a, path=None):
    path = path or os.path.join(BUILD, 'eboot.bin')
    # The game holds its eboot open: close it (always: a hung game may be missing from
    # `running`), wait until it is gone, and retry while the system still releases the file
    # (550 "Cannot create file").
    a.close(TITLE)
    for _ in range(20):
        if TITLE not in (a.running() or ''):
            break
        time.sleep(1)
    for attempt in range(6):
        try:
            a.upload(path, APP + '/eboot.bin')
            break
        except Exception as error:
            if attempt == 5 or '550' not in str(error):
                raise
            time.sleep(3)
    os.makedirs(ELFS, exist_ok=True)
    elf = os.path.join(os.path.dirname(path), 'NFSHP2Vita')
    if os.path.exists(elf):
        keep = os.path.join(ELFS, time.strftime('%Y%m%d-%H%M%S') + '.elf')
        shutil.copyfile(elf, keep)
        print('elf kept:', keep)
    print('eboot uploaded and verified:', path)


def launch(a):
    try:
        a.rm(DATA + '/nfshp2.log')
    except Exception:
        pass
    a.unlock()
    print(a.launch(TITLE))


def fetch_log(a):
    os.makedirs(RUNS, exist_ok=True)
    local = os.path.join(RUNS, 'last.log')
    data = a.get(DATA + '/nfshp2.log')
    open(local, 'wb').write(data or b'')
    return local, (data or b'').decode('utf-8', 'replace').splitlines()


def shot(a, name):
    os.makedirs(RUNS, exist_ok=True)
    local = os.path.join(RUNS, name + '.png')
    info = a.screenshot_png(local)
    print(local, 'foreground=%s' % info.get('foreground'))


def switch(a, name, text=None, quiet=False):
    remote = DATA + '/' + SWITCHES[name]
    if text == 'off':
        try:
            a.rm(remote)
        except Exception:
            pass
        if not quiet:
            print(name, 'off')
    else:
        a.put((text or name).encode(), remote)
        print(name, 'on:', text or name)


def dump(a):
    names = sorted(e['name'] for e in a.ls('/ux0:data') if e['name'].startswith('psp2core-') and 'eboot.bin' in e['name'])
    if not names:
        print('no core dumps')
        return
    os.makedirs(RUNS, exist_ok=True)
    local = os.path.join(RUNS, names[-1])
    a.download('/ux0:data/' + names[-1], local)
    elfs = sorted(os.listdir(ELFS)) if os.path.isdir(ELFS) else []
    elf = os.path.join(ELFS, elfs[-1]) if elfs else os.path.join(BUILD, 'NFSHP2Vita')
    print('dump', names[-1], 'elf', elf)
    subprocess.run([sys.executable, '-I', os.path.join(ROOT, 'tools', 'vita', 'coredump.py'), local, elf])


def shaders(a):
    """The console's compiled shaders into src/render/gxm/shaders, which the package bundles.
    Run the game with the compile_shaders switch first, from an empty cache: names carry the
    hash of their source, and an old one would be fetched too."""
    local = os.path.join(ROOT, 'src', 'render', 'gxm', 'shaders')
    os.makedirs(local, exist_ok=True)
    for old in os.listdir(local):
        if old.endswith('.gxp'):
            os.remove(os.path.join(local, old))
    names = [e['name'] for e in a.ls(DATA + '/shaders') if e['name'].endswith('.gxp')]
    for name in names:
        a.download(DATA + '/shaders/' + name, os.path.join(local, name))
    print(len(names), 'shaders in', local)


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    cmd, args = sys.argv[1], sys.argv[2:]
    a = agent()
    if cmd in ('eboot', 'launch', 'close'):
        # Refused while another session holds the console's lease (vwagent `own`).
        with a.control('nfshp2'):
            command(a, cmd, args)
    else:
        command(a, cmd, args)


def command(a, cmd, args):
    if cmd == 'status':
        status(a)
    elif cmd == 'eboot':
        eboot(a, args[0] if args else None)
    elif cmd == 'launch':
        launch(a)
    elif cmd == 'close':
        print(a.close(TITLE))
    elif cmd == 'log':
        local, lines = fetch_log(a)
        for line in lines[-int(args[0] if args else 20):]:
            print(line[:220])
        print('(%d lines, %s)' % (len(lines), local))
    elif cmd == 'shot':
        shot(a, args[0] if args else time.strftime('shot-%H%M%S'))
    elif cmd == 'switch':
        switch(a, args[0], ' '.join(args[1:]) or None)
    elif cmd == 'dump':
        dump(a)
    elif cmd == 'shaders':
        shaders(a)
    elif cmd == 'cleanup':
        for name in SWITCHES:
            switch(a, name, 'off')
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
