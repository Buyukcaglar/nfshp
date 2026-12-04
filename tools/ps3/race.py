"""Drive a launched HP2 session (started by this test) into a race and run timed A/B phases.

  python -I race.py OUTDIR PHASES [WINDOWS] [--shots] [--running]

PHASES: comma-separated flag sets, each held for WINDOWS profile windows (300 frames each);
"-" means no rsx_debug.txt; "@FLAGS" takes one screenshot with FLAGS for that frame only;
"!BUTTON" presses BUTTON on the virtual pad in this test's own session (e.g. !start pauses the race,
so the screenshots after it show one still scene); "~SECONDS" holds the current flags that long (e.g. to
let the autopilot finish the race); "^BUTTONS" holds pad buttons through USRDIR/test_hold.txt, "_" for
spaces (e.g. ^r2_circle_lx=0: throttle, handbrake, full left lock), "^" alone releases them; "!!pause"
holds Start until the log shows the pause (race_state=6), then releases it; "=FLAGS" writes
rsx_debug.txt ("=-" removes it) and waits until the game logs those flags (rsx.debug_flags), with no
profile windows; "!!restart" pauses, chooses Restart Race, confirms (Down, Cross, Left, Cross) and
waits for the restarted race (a new race_state=3); "%start", "%stop", "%dump" write perf_trace.trigger
and wait for the game's perf.trace / perf.dump log line (docs/PS3_PERFORMANCE_TRACE.md); the dumps are
fetched into OUTDIR before the game is asked to exit. Every wait stops if the game ends
(game.thread.end, session.fatal).
--shots: a screenshot with the phase's flags after each phase. Example: "-,M,-".
--autopilot: USRDIR/autopilot.txt before the race, so the AI drives the player's car.
--inrace: this test's race is already running (or paused): no boot wait and no menus. Prints
profile.ms / rsx.stats per phase, then asks the game to exit to the XMB and removes the test files.
"""
import importlib.util
import os
import re
import sys
import time

spec = importlib.util.spec_from_file_location('console', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'console.py'))
console = importlib.util.module_from_spec(spec)
spec.loader.exec_module(console)

OUT = sys.argv[1]
PHASES = sys.argv[2].split(',')
WINDOWS = int(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3].isdigit() else 3
os.makedirs(OUT, exist_ok=True)


def stamp():
    return time.strftime('%H:%M:%S')


def log_text():
    # webMAN's FTP can refuse a read while the game opens or writes the log (451): retry.
    for attempt in range(6):
        try:
            data = console.get(console.USR + '/nfshp2.log') or b''
            return data.decode('utf-8', 'replace')
        except Exception as error:
            if attempt == 5:
                raise
            print(stamp(), 'log read failed, retrying:', error, flush=True)
            time.sleep(3)


def states(text):
    return re.findall(r'application\.state (.*)', text)


def say(*args):
    print(stamp(), *args, flush=True)


def step(button, done):
    """Press button until done(text) holds (up to 10 tries, 9 s apart: webMAN's virtual pad
    sometimes ignores presses for a minute after a launch, runs 120 and 123)."""
    for attempt in range(10):
        console.pad(button)
        time.sleep(9)
        text = log_text()
        if done(text):
            return text
        say('no change after', button, 'try', attempt + 1)
    raise SystemExit('menu did not react to ' + button)


# 1. Boot: wait for this launch's log, then for the first menu state. The previous run's log
# stays on the console until the new game replaces it, and it no longer changes; the running
# game's log changes between two reads (it logs every file read and a line every few seconds),
# so this works whether the driver starts before or after the launch. --running: skip the check.
last_length = None
for _ in range(0 if '--inrace' in sys.argv else 60):
    text = log_text()
    live = '--running' in sys.argv or (last_length is not None and len(text) != last_length)
    last_length = len(text)
    if console.in_game() and live and len(states(text)) >= 3:
        break
    time.sleep(5)
else:
    if '--inrace' not in sys.argv:
        raise SystemExit('game did not reach the menus')
if '--inrace' in sys.argv:
    text = log_text()
    if not console.in_game() or not re.search(r'race_state=[36]', ''.join(states(text)[-2:])):
        raise SystemExit('no running or paused race in the log')
    say('in race:', states(text)[-1][:100])
else:
    say('menus reached:', states(text)[-1][:80])
if '--autopilot' in sys.argv:
    console.put(console.USR + '/autopilot.txt', b'1')
    say('autopilot on')
for arg in sys.argv:
    if arg.startswith('--seed='):  # USRDIR/race_seed.txt: the quick race's track and car from this seed
        console.put(console.USR + '/race_seed.txt', arg.split('=', 1)[1].encode())
        say('race seed', arg.split('=', 1)[1])

# 2. Menus: start, start, cross, cross, then cross until the race runs.
for button in (() if '--inrace' in sys.argv else ('start', 'start', 'cross', 'cross')):
    before = len(states(text))
    text = step(button, lambda t, b=before: len(states(t)) > b)
    say(button, '->', states(text)[-1][:90])
for _ in range(12):
    if '--inrace' in sys.argv or re.search(r'race_state=3', ''.join(states(text)[-3:])):
        break
    before = len(states(text))
    text = step('cross', lambda t, b=before: len(states(t)) > b or 'race_state=3' in ''.join(states(t)[-3:]))
    say('cross ->', states(text)[-1][:90])
else:
    raise SystemExit('race did not start')
say('race running:', states(text)[-1][:120])

# 3. Phases.
def windows(text):
    return text.count('profile.ms ')


def game_ended(text):
    return 'game.thread.end' in text or 'session.fatal' in text


def take_shot(path, flags):
    """In-game screenshot; a missing one is reported, not fatal."""
    try:
        console.shot(path, flags)
    except SystemExit as error:
        say('no screenshot:', error)


results = []
SHOTS = '--shots' in sys.argv
try:
    for index, phase in enumerate(PHASES):
        if phase.startswith('~'):
            say('holding', phase[1:], 's')
            until = time.time() + int(phase[1:])
            while time.time() < until:
                time.sleep(min(15.0, max(0.2, until - time.time())))
                if until - time.time() > 0.5 and game_ended(log_text()):
                    raise SystemExit('the game ended during the hold')
            continue
        if phase.startswith('='):
            flags = phase[1:]
            # The console's FTP server sometimes stops answering for a while under load (run 73:
            # a 60 s timeout ended the driver mid-race): try again before giving up.
            for attempt in range(4):
                try:
                    if flags in ('', '-'):
                        console.delete(console.USR + '/rsx_debug.txt')
                    else:
                        console.put(console.USR + '/rsx_debug.txt', flags.encode())
                    break
                except (OSError, EOFError) as error:
                    say('flags upload failed (%s), attempt %d' % (type(error).__name__, attempt + 1))
                    if game_ended(log_text()):
                        raise SystemExit('the game ended while setting flags')
                    time.sleep(5)
            else:
                raise SystemExit('cannot upload flags ' + flags)
            want = '' if flags in ('', '-') else flags
            for _ in range(40):
                time.sleep(3)
                text = log_text()
                applied = re.findall(r'rsx\.debug_flags frame=\d+ flags=(\S*)', text)
                if applied and applied[-1] == want:
                    break
                if game_ended(text):
                    raise SystemExit('the game ended while setting flags')
            else:
                raise SystemExit('the game did not apply flags ' + flags)
            say('flags applied:', flags or '-')
            continue
        if phase in ('%start', '%stop', '%dump'):
            marker = 'perf.dump' if phase == '%dump' else 'perf.trace'
            before = log_text().count(marker)
            for attempt in range(4):  # webMAN's FTP can stall for a while under load (run 115)
                try:
                    console.put(console.USR + '/perf_trace.trigger', phase[1:].encode())
                    break
                except (OSError, EOFError) as error:
                    say('trace trigger upload failed (%s), attempt %d' % (type(error).__name__, attempt + 1))
                    if game_ended(log_text()):
                        raise SystemExit('the game ended while sending trace ' + phase[1:])
                    time.sleep(5)
            else:
                raise SystemExit('cannot send trace ' + phase[1:])
            for _ in range(40):
                time.sleep(2)
                text = log_text()
                if text.count(marker) > before:
                    break
                if game_ended(text):
                    raise SystemExit('the game ended before trace ' + phase[1:])
            else:
                raise SystemExit('the game did not take trace ' + phase[1:])
            say('trace', phase[1:], '->', [l for l in text.splitlines() if marker in l][-1].strip()[-110:])
            continue
        if phase == '!!restart':
            text = log_text()
            pauses = len(re.findall(r'race_state=6', text))
            runs = len(re.findall(r'race_state=3', text))
            console.put(console.USR + '/test_hold.txt', b'start')
            for _ in range(40):
                time.sleep(3)
                text = log_text()
                if len(re.findall(r'race_state=6', text)) > pauses:
                    break
            else:
                console.delete(console.USR + '/test_hold.txt')
                raise SystemExit('the race did not pause for the restart')
            console.delete(console.USR + '/test_hold.txt')
            time.sleep(3)
            for button, wait in (('down', 2), ('cross', 3), ('left', 2), ('cross', 3)):
                console.pad(button)
                time.sleep(wait)
            for _ in range(40):
                time.sleep(3)
                text = log_text()
                if len(re.findall(r'race_state=3', text)) > runs:
                    break
                if game_ended(text):
                    raise SystemExit('the game ended during the restart')
            else:
                raise SystemExit('the race did not restart')
            say('restarted:', states(text)[-1][:100])
            continue
        if phase == '!!pause':
            before = len(re.findall(r'race_state=6', log_text()))
            console.put(console.USR + '/test_hold.txt', b'start')
            for _ in range(40):
                time.sleep(3)
                text = log_text()
                if len(re.findall(r'race_state=6', text)) > before:
                    break
                if game_ended(text):
                    raise SystemExit('the game ended before the pause')
            else:
                console.delete(console.USR + '/test_hold.txt')
                raise SystemExit('the race did not pause')
            console.delete(console.USR + '/test_hold.txt')
            say('paused:', states(text)[-1][:100])
            time.sleep(4)
            continue
        if phase.startswith('^'):
            if phase == '^':
                console.delete(console.USR + '/test_hold.txt')
            else:
                console.put(console.USR + '/test_hold.txt', phase[1:].replace('_', ' ').encode())
            say('hold', phase[1:].replace('_', ' ') or '(released)')
            time.sleep(2)
            continue
        if phase.startswith('!'):
            console.pad(phase[1:])
            say('pressed', phase[1:])
            time.sleep(4)
            continue
        if phase.startswith('@'):
            # Screenshot only, with these flags for the one frame (e.g. @W: level-of-detail view).
            take_shot(os.path.join(OUT, 'shot%d_%s.bmp' % (index, phase[1:] or '-')), phase[1:] or '-')
            continue
        console.put(console.USR + '/rsx_debug.txt', phase.encode()) if phase != '-' else \
            console.delete(console.USR + '/rsx_debug.txt')
        say('phase', phase)
        # The game reads rsx_debug.txt every 300 frames: skip the window in which it switched.
        start = windows(log_text())
        while True:
            text = log_text()
            if windows(text) >= start + 1 + WINDOWS:
                break
            if game_ended(text):
                raise SystemExit('the game ended during phase ' + phase)
            time.sleep(15)
        text = log_text()
        lines = [l for l in text.splitlines() if 'profile.ms ' in l][start + 1:start + 1 + WINDOWS]
        results.append((phase, lines))
        for l in lines:
            say('  ', l.strip()[:600])
        # GPU timing, fragment programs and the HUD's frame rate in the measured windows.
        all_lines = text.splitlines()
        marks = [i for i, l in enumerate(all_lines) if 'profile.ms ' in l]
        first, last = marks[start], marks[min(start + WINDOWS, len(marks) - 1)]
        for l in all_lines[first:last + 1]:
            if 'rsx.gputime' in l or 'rsx.gpucost' in l or 'render.timing_window' in l:
                say('  ', l.strip()[:700])
            elif ' rsx.stats ' in l:
                fields = re.findall(r' ((?:frame_ms|gpu_wait_ms|fragment_draws|particle_draws|zcull|shown|vblanks)=\S+)', l)
                say('   rsx.stats', ' '.join(fields))
        if SHOTS:
            take_shot(os.path.join(OUT, 'shot%d_%s.bmp' % (index, phase)), phase)
finally:
    open(os.path.join(OUT, 'nfshp2.log'), 'w', encoding='utf-8').write(log_text())
    wd = console.get(console.USR + '/nfshp2_watchdog.txt')
    if wd:
        open(os.path.join(OUT, 'watchdog.txt'), 'wb').write(wd)
    try:
        console.traces(OUT)
    except Exception as error:
        say('trace fetch failed:', error)
    if console.in_game():
        # The console is shared with other sessions: end the game only if it is ours,
        # i.e. HP2's own log is still growing.
        before = len(log_text())
        time.sleep(6)
        if len(log_text()) > before:
            console.http('/xmb.ps3$exit')
            say('asked the game to exit')
        else:
            say('a game is running but HP2\'s log is not growing: not touching it')
    for _ in range(12):
        time.sleep(5)
        if not console.in_game():
            break
    console.cleanup()
    say('console', 'in game' if console.in_game() else 'on the XMB')

# 4. Summary per phase: mean of each section.
for phase, lines in results:
    sums, n = {}, 0
    for l in lines:
        n += 1
        for k, v in re.findall(r' (\w+)=([\d.]+)', l):
            sums[k] = sums.get(k, 0.0) + float(v)
    print('phase %-3s' % phase, ' '.join('%s=%.1f' % (k, v / n) for k, v in sums.items() if k != 'frames'))
