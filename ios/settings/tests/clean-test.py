#!/usr/bin/env python3
"""relish-clean on a Mac against a made-up /private/var: links, open files, a full disk (a small APFS image), a wrong clock. python3 clean-test.py   (about 20 s)
Sizes are 1/256 of the real ones (MB=4096), so the store's limit is 1.6 MB and a long log is over 32 KB."""
import hashlib, os, subprocess, sys, tempfile, time, shutil
from pathlib import Path
here = Path(__file__).resolve().parent; src = here.parent / 'relish-clean.c'
T = Path(tempfile.mkdtemp(prefix='relish-clean-')).resolve(); K = 4096; bad = 0
def build(root, extra=()):
    exe = T / ('clean-' + root.name)
    subprocess.check_call(['xcrun', 'clang', '-w', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-DTESTING', '-DMB=4096LL', '-DOURS_KEPT=16384', '-DROOT="%s"' % root, *extra, '-o', str(exe), str(src)])
    return exe
def check(w, ok, x=''):
    global bad; bad += not ok; print('ok  ' if ok else 'FAIL', w, '' if ok else x)
now = time.time()
def put(p, size, age, text=None):
    p.parent.mkdir(parents=True, exist_ok=True); p.write_bytes(text if text is not None else os.urandom(size)); os.utime(p, (now - age, now - age)); return p
def tree(root):
    V = root / 'private/var'; D = V / 'db/diagnostics'
    for n, d in enumerate(('Persist', 'Special', 'Signpost')):
        for i in range(40): put(D / d / ('%016x.tracev3' % i), 5 * K, 86400 * 5 - i * 9000 - n)
    (D / 'HighVolume').mkdir()
    for d in ('timesync', 'Persist/sub'): put(D / d / 'x.timesync', K, 86400 * 90)
    put(D / 'Persist/sub/old.tracev3', K, 86400 * 90); put(D / 'version.plist', 100, 86400 * 90)
    C = V / 'mobile/Library/Logs/CrashReporter'
    for a in (1, 3, 6, 8, 40): put(C / ('App-%d.ips' % a), K, a * 86400)
    put(C / 'Retired/Old.ips.synced', K, 86400 * 30); put(C / 'notes.txt', K, 86400 * 300)
    (V / 'root/Library/Logs').mkdir(parents=True)
    for p in ('mobile/Documents/letter.txt', 'mobile/Documents/video.log', 'mobile/Media/DCIM/1.HEIC', 'local/signd/roots.pem', 'local/haptic-vibration-strength', 'local/fw/modem.log', 'local/capture.txt', 'local/boot-oslog.txt'):
        put(V / p, (120 if 'oslog' in p else 100) * K, 86400 * 400)
    return V
def run(exe, verb, **e):
    r = subprocess.run([str(exe), verb], capture_output=True, text=True, timeout=60, env={**os.environ, 'TEST_NOT_ROOT': '1', 'TEST_FREE': str(5000 * K), 'ASAN_OPTIONS': 'detect_leaks=0', **e})
    if r.stderr: print(r.stderr[:2500]); check('no complaint of the checkers', False)
    return r.stdout
def sums(V): return {str(p.relative_to(V)): hashlib.md5(p.read_bytes()).hexdigest() for p in V.rglob('*') if p.is_file() and not p.is_symlink()}
def store(V): return sum(p.stat().st_blocks * 512 for d in ('Persist', 'Special', 'Signpost') for p in (V / 'db/diagnostics' / d).glob('*.tracev3'))

R = T / 'a'; exe = build(R); V = tree(R); D = V / 'db/diagnostics'
# links: to a file, to a folder, a second name; a folder of the list that is a link
out = put(T / 'outside/Documents/mine.ips', 9 * K, 86400 * 99); big = put(T / 'outside/mine.log', 100 * K, 86400 * 99)
os.symlink(out, V / 'mobile/Library/Logs/CrashReporter/link.ips'); os.symlink(out.parent, V / 'root/Library/Logs/CrashReporter'); os.symlink(big, V / 'local/link.log'); os.symlink(V / 'mobile/Documents', D / 'Persist/zz.tracev3')
os.link(V / 'mobile/Documents/letter.txt', V / 'local/hard.log'); os.link(V / 'mobile/Documents/letter.txt', V / 'mobile/Library/Logs/CrashReporter/hard.ips'); os.mkdir(V / 'local/folder.log')
# open: the oldest system log, an old crash report, a log that is appended to, one that is not
held = [open(D / 'Persist/0000000000000000.tracev3', 'rb'), open(V / 'mobile/Library/Logs/CrashReporter/App-40.ips', 'rb')]
W = 'import os,sys,time\nf=os.open(sys.argv[1],os.O_WRONLY|os.O_CREAT|(os.O_APPEND if sys.argv[2]=="a" else 0))\ni=0\nend=time.time()+40\nwhile time.time()<end:\n os.write(f,b"line %07d of a log that goes on\\n"%i); i+=1\n if i>3000: time.sleep(0.001)\n'
app = subprocess.Popen([sys.executable, '-c', W, str(V / 'local/wland.out'), 'a']); raw = subprocess.Popen([sys.executable, '-c', W, str(V / 'local/raw.log'), 'w'])
put(V / 'local/adspd.out', 100 * K, 10); put(V / 'local/small.log', 3 * K, 86400 * 50); put(V / 'local/idle.log', 0, 9, b''.join(b'%06d\n' % i for i in range(20000))); put(V / 'local/signd/log', 60 * K, 5); put(V / 'tmp/sweetcam.log', 60 * K, 5); put(V / 'tmp/other.log', 60 * K, 5)
time.sleep(2)
before = sums(V); s = run(exe, 'status'); check('status changes nothing', {k: v for k, v in sums(V).items() if 'local/raw' not in k and 'wland.out' not in k} == {k: v for k, v in before.items() if 'local/raw' not in k and 'wland.out' not in k} and s.endswith('ok\n'), s)
check('status names big files that are not cleaned', 'big=' in s and '/var/local/boot-oslog.txt' in s and 'letter' not in s, s)
s = run(exe, 'auto'); after = sums(V)
check('the log store is down to its limit', store(V) <= 400 * K, store(V)); left = sorted(p.name for p in (D / 'Special').glob('*.tracev3')); check('the oldest went, the newest are there', left and left[-1] == '%016x.tracev3' % 39 and left == ['%016x.tracev3' % i for i in range(40 - len(left), 40)], left)
check('an open system log stays', (D / 'Persist/0000000000000000.tracev3').exists()); check('nothing in subfolders, timesync', (D / 'Persist/sub/old.tracev3').exists() and (D / 'timesync/x.timesync').exists() and (D / 'version.plist').exists())
C = V / 'mobile/Library/Logs/CrashReporter'; check('crash reports: 1, 3, 6 days stay, 8 goes, the open one stays', [(C / ('App-%d.ips' % a)).exists() for a in (1, 3, 6, 8, 40)] == [True, True, True, False, True]); check('retired one goes, a note stays', not (C / 'Retired/Old.ips.synced').exists() and (C / 'notes.txt').exists())
check('through no link', out.exists() and big.stat().st_size == 100 * K and (C / 'link.ips').is_symlink()); check('no second names', (V / 'local/hard.log').exists() and (C / 'hard.ips').exists())
mine = [k for k in before if k.startswith(('mobile/Documents', 'mobile/Media', 'local/signd/roots', 'local/haptic', 'local/fw', 'local/capture', 'local/adspd', 'local/small', 'tmp/other'))]; check('the user\'s files, the sound helper\'s log, small ones: the same (%d)' % len(mine), len(mine) >= 10 and all(after.get(k) == before[k] for k in mine))
time.sleep(0.5); b = (V / 'local/wland.out').read_bytes(); old = (V / 'local/wland.out.old').read_bytes()
check('appended to while emptied: starts over, no hole, goes on', b.startswith(b'line ') and b'\0' not in b and len(b) < 30 * K and app.poll() is None, (len(b), b[:20])); check('its end is kept, whole lines', old.startswith(b'line ') and old.endswith(b'\n') and 12000 < len(old) <= 16384, len(old))
a1 = int(old.split(b'\n')[-2].split()[1]); a2 = int(b.split(b'\n')[0].split()[1]); check('few lines lost in between (%d)' % (a2 - a1 - 1), 0 <= a2 - a1 - 1 < 200)
check('written to in another way: left alone', not (V / 'local/raw.log.old').exists() and b'\0' not in (V / 'local/raw.log').read_bytes()[:K] and (V / 'local/raw.log').stat().st_size > 33 * K)
o = (V / 'local/idle.log.old').read_bytes(); check('a log nobody writes to', (V / 'local/idle.log').stat().st_size == 0 and o.endswith(b'019999\n') and len(o.split(b'\n')[0]) == 6); check('the signer\'s and the camera\'s by name', (V / 'local/signd/log').stat().st_size == 0 and (V / 'tmp/sweetcam.log').stat().st_size == 0)
one = sums(V); run(exe, 'auto'); two = sums(V); check('a second time: nothing more', all(two.get(k) == v for k, v in one.items() if 'raw.log' not in k and 'wland.out' not in k))
s = run(exe, 'now'); check('by hand: more', store(V) <= 121 * K + 5 * K and 'freed=' in s and s.endswith('ok\n'), (store(V), s))
app.kill(); raw.kill(); [h.close() for h in held]
# what is open cannot be found out (not root): only what is a day old
R = T / 'b'; exe = build(R); V = tree(R); put(V / 'local/idle.log', 100 * K, 9); fresh = lambda: [p for d in ('Persist', 'Special', 'Signpost') for p in (V / 'db/diagnostics' / d).glob('*.tracev3') if now - p.stat().st_mtime < 86000]; young0 = len(fresh()); e = dict(os.environ); r = subprocess.run([str(exe), 'now'], capture_output=True, text=True, env={**e, 'TEST_FREE': str(5000 * K)}).stdout
young = fresh(); check('open files unknown: logs of ours untouched, only system logs over a day old', 'could not be read' in r and (V / 'local/idle.log').stat().st_size == 100 * K and 120 * K < store(V) < 600 * K and len(young) == young0, r)
# the clock: years ahead of the logs; far behind them
R = T / 'c'; exe = build(R); now -= 86400 * 800; V = tree(R); now = time.time(); run(exe, 'now'); C = V / 'mobile/Library/Logs/CrashReporter'; check('clock two years ahead: recent crash reports stay', [(C / ('App-%d.ips' % a)).exists() for a in (1, 3, 6)] == [True] * 3)
R = T / 'd'; exe = build(R); now += 86400 * 20000; V = tree(R); now = time.time(); n = len(list(V.rglob('*.ips'))); run(exe, 'now'); check('clock at 1970: nothing is thrown away', len(list(V.rglob('*.ips'))) == n and store(V) >= 600 * K)
# the warning: once a day, again when it gets worse, reset when there is room
R = T / 'e'; exe = build(R, ['-DNOTICE_TEST']); V = tree(R); s = [run(exe, 'auto', TEST_FREE=str(f * K)) for f in (1000, 1000, 400, 400, 3000, 1000)]; check('warnings', ['low:' in x for x in s] == [True, False, True, False, False, True], s)
r2 = subprocess.Popen([str(exe), 'now'], stdout=subprocess.PIPE, env={**os.environ, 'TEST_NOT_ROOT': '1', 'TEST_FREE': '1'}); r2.wait(); import fcntl; lk = open(V / 'local/relish-clean.lock'); fcntl.flock(lk, fcntl.LOCK_EX); check('one at a time', run(exe, 'now').startswith('error ')); lk.close()
# an empty phone
R = T / 'f'; exe = build(R); (R / 'private/var').mkdir(parents=True); check('nothing there', run(exe, 'now').endswith('ok\n'))
# a full disk
img = T / 'full.dmg'; m = T / 'full'; m.mkdir(); subprocess.check_call(['hdiutil', 'create', '-quiet', '-size', '120m', '-fs', 'APFS', '-volname', 'relishfull', str(img)]); subprocess.check_call(['hdiutil', 'attach', '-quiet', '-nobrowse', '-mountpoint', str(m), str(img)])
try:
    exe = build(m); V = tree(m); put(V / 'local/wland.out', 200 * K, 5); keep = sums(V); f = open(V / 'mobile/filler', 'wb', buffering=0)
    for size in (1 << 20, 65536, 4096, 512):
        try:
            while True: f.write(os.urandom(size))
        except OSError: pass
    try: f.close()
    except OSError: pass
    try: (V / 'x').write_bytes(b'1' * 65536); full = False
    except OSError: full = True
    e = {**os.environ, 'TEST_NOT_ROOT': '1'}; t0 = time.time(); r = subprocess.run([str(exe), 'now'], capture_output=True, text=True, env=e, timeout=60); check('full disk: cleaned (%.1f s)' % (time.time() - t0), full and r.stdout.endswith('ok\n') and not r.stderr and store(V) <= 126 * K and (V / 'local/wland.out').stat().st_size == 0, (full, r.stdout, r.stderr[:500], store(V)))
    now2 = sums(V); check('full disk: the user\'s files are the same', all(now2.get(k) == v for k, v in keep.items() if k.startswith(('mobile/Documents', 'mobile/Media'))))
    try: (V / 'y').write_bytes(b'1' * 65536); check('there is room again', True)
    except OSError as x: check('there is room again', False, x)
finally: subprocess.call(['hdiutil', 'detach', '-quiet', '-force', str(m)])
shutil.rmtree(T, ignore_errors=True)
print('%d FAILED' % bad if bad else 'ALL OK'); sys.exit(bad != 0)
