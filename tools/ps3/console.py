"""Test the PS3 build on the owner's console through webMAN (FTP + HTTP). Modelled on NFSSE's tool.

  python -I tools/ps3/console.py status            is a game running? (webMAN /klic.ps3)
  python -I tools/ps3/console.py xmb OUT.bmp       XMB screenshot (deleted on the console afterwards)
  python -I tools/ps3/console.py upload            back up and replace USRDIR/EBOOT.BIN from build/ps3/game/pkg
  python -I tools/ps3/console.py select OUT.bmp    put the cursor on NFHP30001 and save an XMB screenshot to check
  python -I tools/ps3/console.py press             press Cross (only after checking the select screenshot)
  python -I tools/ps3/console.py pad BUTTON        in-game press on webMAN's virtual pad (cross, circle, start,
                                                   up, down, left, right...), only in a session the test launched
  python -I tools/ps3/console.py shot OUT.bmp [FLAGS]  in-game screenshot of the next frame (nfshp2_shot.trigger);
                                                   FLAGS: rsx_debug-style switches for that frame only
  python -I tools/ps3/console.py flags FLAGS       write rsx_debug.txt ("-": delete it); a running game reads it
                                                   every 300 frames (A/B tests within one race)
  python -I tools/ps3/console.py trace start|stop|dump  write perf_trace.trigger (the game reads it every 30
                                                   submissions; dump only after stop)
  python -I tools/ps3/console.py traces OUTDIR     fetch every nfshp2_perf_*.jsonl dump into OUTDIR and delete
                                                   each on the console once its end record has arrived
  python -I tools/ps3/console.py log OUT.txt       fetch nfshp2.log
  python -I tools/ps3/console.py get NAME OUT     fetch USRDIR/NAME (BMP dumps are deleted there)
  python -I tools/ps3/console.py quit              ask the running game to exit to the XMB
  python -I tools/ps3/console.py hold TEXT|-        hold buttons on game port 0 through test_hold.txt (e.g. "cross",
                                                   "r2 lx=0"; "-" releases); hold2 does the same for port 1
                                                   (test_hold2.txt: a second player for split-screen tests)
  python -I tools/ps3/console.py nodata on|off      test_nodata.txt: the next launch acts as if there were no disc image
  python -I tools/ps3/console.py cleanup           remove every trigger/debug file the tests use
  python -I tools/ps3/console.py restart           restart the console through webMAN (refused while a game runs)

Rules (owner, NFSSE era, still apply): announce each test in chat first; never drive or end a session the
test did not start (select/press refuse when a game runs); look at the XMB before pressing anything.
"""
import ftplib
import io
import os
import re
import sys
import time
import urllib.request

HOST = '192.168.1.200'
APP = '/dev_hdd0/game/NFHP30001'
USR = APP + '/USRDIR'
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
BACKUP = os.path.join(ROOT, 'build', 'ps3', 'console_backup')
TEST_FILES = ('nfshp2_shot.trigger', 'rsx_debug.txt', 'autopilot.txt', 'test_hold.txt', 'race_seed.txt', 'net.txt',
              'video_mode.txt', 'perf_trace.trigger', 'test_nodata.txt', 'test_hold2.txt',
              # left behind by earlier bring-up runs
              'nfshp2_trace.txt', 'nfshp2_tex0.bmp', 'nfshp2_tex1.bmp', 'nfshp2_tex2.bmp', 'nfshp2_tex3.bmp')


def ftp():
    for _ in range(5):
        try:
            f = ftplib.FTP()
            f.connect(HOST, 21, timeout=60)
            f.login('anonymous', 'anonymous@')
            return f
        except Exception:
            time.sleep(2)
    raise SystemExit('console FTP not reachable')


def http(path):
    with urllib.request.urlopen('http://%s%s' % (HOST, path), timeout=30) as r:
        return r.read()


def put(path, data):
    f = ftp()
    f.storbinary('STOR ' + path, io.BytesIO(data), blocksize=1 << 20)
    f.quit()


def get(path):
    f = ftp()
    b = io.BytesIO()
    try:
        f.retrbinary('RETR ' + path, b.write)
    except ftplib.error_perm:
        return None
    finally:
        f.quit()
    return b.getvalue()


def delete(path):
    f = ftp()
    try:
        f.delete(path)
    except ftplib.error_perm:
        pass
    f.quit()


def in_game():
    return b'Not in-game' not in http('/klic.ps3')


def xmb_screenshot(out):
    r = http('/xmb.ps3$screenshot_xmb').decode('utf-8', 'replace')
    m = re.search(r'(screenshot_[\d_]+\.bmp)', r)
    if not m:
        raise SystemExit('webMAN did not take a screenshot')
    time.sleep(3)
    p = '/dev_hdd0/' + m.group(1)
    d = get(p)
    delete(p)
    open(out, 'wb').write(d or b'')
    print('XMB screenshot:', out)


def upload():
    if in_game():
        raise SystemExit('a game is running; not replacing its EBOOT')
    os.makedirs(BACKUP, exist_ok=True)
    old = get(USR + '/EBOOT.BIN')
    if old:
        name = os.path.join(BACKUP, 'EBOOT.%s.BIN' % time.strftime('%Y%m%d-%H%M%S'))
        open(name, 'wb').write(old)
        print('backup:', name)
    new = open(os.path.join(ROOT, 'build', 'ps3', 'game', 'pkg', 'USRDIR', 'EBOOT.BIN'), 'rb').read()
    put(USR + '/EBOOT.BIN', new)
    print('uploaded EBOOT.BIN, %d bytes' % len(new))


def select(out):
    if in_game():
        raise SystemExit('a game is running on the console; not touching it')
    http('/play.ps3' + APP)
    time.sleep(6)
    if in_game():
        raise SystemExit('a game started before the launch press; not touching it')
    xmb_screenshot(out)


PAD_BUTTONS = ('cross', 'circle', 'square', 'triangle', 'start', 'select', 'up', 'down', 'left', 'right',
               'l1', 'r1', 'l2', 'r2')


def pad(button):
    # Only for a session this test launched: the caller checks the log before driving it.
    if button not in PAD_BUTTONS:
        raise SystemExit('unknown button ' + str(button))
    if not in_game():
        raise SystemExit('no game is running; not pressing')
    http('/pad.ps3?' + button)
    print('pressed', button)


def press():
    if in_game():
        raise SystemExit('a game is running; not pressing')
    http('/pad.ps3?cross')
    print('pressed Cross')


def shot(out, flags='-'):
    delete(USR + '/nfshp2_shot.bmp')
    put(USR + '/nfshp2_shot.trigger', (flags or '-').encode())
    for _ in range(30):
        time.sleep(2)
        d = get(USR + '/nfshp2_shot.bmp')
        if d and len(d) > 54 and len(d) >= int.from_bytes(d[2:6], 'little'):
            open(out, 'wb').write(d)
            delete(USR + '/nfshp2_shot.bmp')
            print('game screenshot:', out)
            return
    delete(USR + '/nfshp2_shot.trigger')
    raise SystemExit('no screenshot written (is the game running with a picture?)')


def traces(out):
    f = ftp()
    try:
        names = [n.rsplit('/', 1)[-1] for n in f.nlst(USR)]
    finally:
        f.quit()
    names = sorted(n for n in names if n.startswith('nfshp2_perf_') and n.endswith('.jsonl'))
    os.makedirs(out, exist_ok=True)
    for n in names:
        d = get(USR + '/' + n) or b''
        target = os.path.join(out, n)
        if os.path.exists(target):
            raise SystemExit('not overwriting ' + target)
        open(target, 'wb').write(d)
        complete = b'"type":"end"' in d[-4096:]
        if complete:
            delete(USR + '/' + n)
        print('%s: %d bytes%s' % (target, len(d), '' if complete else ' (no end record: left on the console)'))
    if not names:
        print('no trace dumps on the console')


def cleanup():
    for n in TEST_FILES:
        delete(USR + '/' + n)
    print('removed', ', '.join(TEST_FILES))


if __name__ == '__main__':
    cmd, arg = sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else None)
    if cmd == 'status':
        print('in game' if in_game() else 'on the XMB')
    elif cmd == 'xmb':
        xmb_screenshot(arg)
    elif cmd == 'upload':
        upload()
    elif cmd == 'select':
        select(arg)
    elif cmd == 'pad':
        pad(arg)
    elif cmd == 'press':
        press()
    elif cmd == 'shot':
        shot(arg, sys.argv[3] if len(sys.argv) > 3 else '-')
    elif cmd == 'flags':
        if not arg or arg == '-':
            delete(USR + '/rsx_debug.txt')
        else:
            put(USR + '/rsx_debug.txt', arg.encode())
        print('rsx_debug.txt:', arg or '-')
    elif cmd == 'trace':
        if arg not in ('start', 'stop', 'dump'):
            raise SystemExit('trace start, stop or dump')
        put(USR + '/perf_trace.trigger', arg.encode())
        print('perf_trace.trigger:', arg)
    elif cmd == 'traces':
        traces(arg)
    elif cmd == 'log':
        open(arg, 'wb').write(get(USR + '/nfshp2.log') or b'')
        print('log:', arg)
    elif cmd == 'get':  # get NAME OUT: a file from USRDIR, deleted there afterwards when it is a dump
        d = get(USR + '/' + arg)
        if d is None:
            raise SystemExit('no ' + arg)
        open(sys.argv[3], 'wb').write(d)
        if arg.endswith('.bmp'):
            delete(USR + '/' + arg)
        print('%s: %d bytes' % (arg, len(d)))
    elif cmd == 'quit':
        http('/xmb.ps3$exit')
        print('asked the game to exit')
    elif cmd == 'restart':
        if in_game():
            raise SystemExit('a game is running; not restarting')
        try:
            http('/restart.ps3')
        except Exception as error:  # the console may drop the connection as it goes down
            print('restart request:', error)
        print('asked the console to restart')
    elif cmd in ('hold', 'hold2'):
        name = USR + ('/test_hold.txt' if cmd == 'hold' else '/test_hold2.txt')
        if not arg or arg == '-':
            delete(name)
        else:
            put(name, ' '.join(sys.argv[2:]).encode())
        print(cmd, arg or '-')
    elif cmd == 'nodata':
        if arg == 'on':
            put(USR + '/test_nodata.txt', b'1')
        else:
            delete(USR + '/test_nodata.txt')
        print('test_nodata.txt:', arg)
    elif cmd == 'cleanup':
        cleanup()
    else:
        raise SystemExit(__doc__)
