#!/usr/bin/env python3
"""relish-update (built for Linux with ROOT in a temporary folder) against the real relish-server. Needs gcc and OpenSSL's headers:
   python3 update-test.py PATH/TO/relish-server"""
import importlib.machinery, importlib.util, os, socket, subprocess, sys, tempfile, threading, time
from pathlib import Path
here = Path(__file__).resolve().parent
src = next(p for p in (here / 'relish-update.c', here.parent / 'relish-update.c') if p.exists())
T = Path(tempfile.mkdtemp()); R = T / 'root'
exe = T / 'relish-update'
subprocess.check_call(['gcc', '-DTESTING', '-DROOT="%s"' % R, '-D_GNU_SOURCE', '-w', '-g', '-fsanitize=address,undefined', '-o', exe, src] + ([] if sys.platform == 'darwin' else ['-lcrypto']))
for d in ('var/local/bin', 'private/var/tmp', 'private/var/mobile/Library', 'dev', 'System/Library/Extensions/NativeAdrenoMetal.bundle'):
    (R / d).mkdir(parents=True)
E = R / 'System/Library/Extensions'
(E / 'NativeAdrenoMetal.bundle/NativeAdrenoMetal').write_bytes(b'old')
(E / 'NativeAdrenoMetal.bundle/gone-in-the-new').write_bytes(b'old')
helpers = ('wland', 'adspd', 'slpid', 'btbridge', 'sweet-displayd', 'sweet-gnssfeed')
for h in helpers: (R / 'var/local/bin' / h).write_bytes(b'old ' + h.encode())
dev = R / 'dev/sweetbootb'
dev.write_bytes(b'ANDROID!' + b'\x55' * (8 << 20))
dev.write_bytes(dev.read_bytes()[:8 << 20])

os.environ['RELISH_SERVER_HOME'] = str(T / 'home'); (T / 'home').mkdir()
sys.dont_write_bytecode = True
l = importlib.machinery.SourceFileLoader('rs', sys.argv[1])
rs = importlib.util.module_from_spec(importlib.util.spec_from_loader('rs', l)); l.exec_module(rs)
rs.say = lambda *a: None
s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
for d in ('img', 'ipas', 'NativeAdrenoMetal.bundle/sub'): (T / d).mkdir(parents=True)
def image(name, model, size, at=5000):
    b = bytearray(os.urandom(size)); b[:8] = b'ANDROID!'; b[8:4096] = bytes(4088); b[8:12] = (4096).to_bytes(4, 'little'); b[36:44] = (4096).to_bytes(4, 'little') + (2).to_bytes(4, 'little')
    w = b'this boot image was built for ' + model + b'\0'; b[at:at + len(w)] = w
    (T / 'img' / name).write_bytes(b); return bytes(b)
good = image('hotdogg-boot_b-ios-macos-relish105.img', b'hotdogg', (3 << 20) + 777, (1 << 20) - 140)
image('hotdogg-boot_b-ios-other.img', b'guacamole', 1 << 20)
image('hotdogg-boot_b-ios-big.img', b'hotdogg', 9 << 20)
b = T / 'NativeAdrenoMetal.bundle'
new = {'NativeAdrenoMetal': os.urandom(200000), 'librelish_nmb.dylib': os.urandom(65536), 'sub/x.txt': b'hello', 'empty': b''}
for n, d in new.items(): (b / n).write_bytes(d)
(b / 'NativeAdrenoMetal').chmod(0o755)
(T / 'ipas/My Game (1.2).ipa').write_bytes(b'PK' + os.urandom(3000000))
(T / 'home/server.conf').write_text('[server]\nport=%d\nname=Test Mac\nimages=%s\ndriver=%s\nipas=%s\n' % (port, T / 'img', b, T / 'ipas'))
code = rs.new_code(); key = rs.key_of(code)
rs.Phones().save({'phone': {'id': rs.id_of(key), 'key': rs.base64.b64encode(key).decode(), 'since': 0}})
srv = rs.Server(rs.Settings(), '127.0.0.1'); threading.Thread(target=srv.serve_forever, daemon=True).start()
bad = 0
def check(w, ok, x=''):
    global bad; bad += not ok; print('ok  ' if ok else 'FAIL', w, '' if ok else x)
def run(*a, model='hotdogg'):
    r = subprocess.run([exe, *a], capture_output=True, text=True, env={**os.environ, 'TEST_MODEL': model, 'ASAN_OPTIONS': 'detect_leaks=0'})
    if r.stderr: print(r.stderr[:3000])
    return r.stdout.splitlines()
def last(*a, **k): return run(*a, **k)[-1]
at = '127.0.0.1:%d' % port
check('unpaired: says so', 'paired=0' in run('status') and last('driver').startswith('error Pair with'))
check('a wrong code', last('pair', at, rs.new_code()).startswith('error The code is not right'))
check('a code too short, an address with a shell in it', last('pair', at, 'ABC').startswith('error The code has') and last('pair', 'a;reboot', code).startswith('error The address'))
check('no server there', last('pair', '127.0.0.1:1', code).startswith('error The server does not answer'))
check('pairs, code in lower case', run('pair', at, code.lower().replace('-', ' ')) == ['server=Test Mac', 'ok'])
check('its key is root\'s only', (R / 'var/local/relish-server.conf').stat().st_mode & 0o77 == 0)
r = run('status')
check('status', 'paired=1' in r and any(x.startswith('boot=relish105\tiOS,macOS') for x in r) and any(x.startswith('driver=') for x in r) and r[-1] == 'ok')
check('IPA list', run('ipas') == ['ipa=My Game (1.2).ipa\t3000002', 'ok'])
before = dev.read_bytes()
check('an image for another phone', 'error' in last('boot', 'other') and dev.read_bytes() == before)
check('an image too big for boot_b', 'too big' in last('boot', 'big') and dev.read_bytes() == before)
check('hotdogg\'s image on a hotdog', 'error' in last('boot', 'relish105', model='hotdog') and dev.read_bytes() == before)
check('names with ways out', all(last('boot', n).startswith('error') for n in ('../x', '-x', '.x', 'a\nwhat=ipas')))
r = run('boot', 'relish105'); a = dev.read_bytes()
check('the image is written whole, the rest of boot_b is left', r[-1] == 'ok' and a[:len(good)] == good and a[len(good) + 4096:] == before[len(good) + 4096:], r[-1])
check('progress on the way', any(x.startswith('progress') and 'Checking' in x for x in r))
r = run('driver')
new_ok = all((E / 'NativeAdrenoMetal.bundle' / n).read_bytes() == d for n, d in new.items())
check('the driver is changed as a whole', r[-1] == 'ok' and new_ok and not (E / 'NativeAdrenoMetal.bundle/gone-in-the-new').exists() and (E / '.relish-old/NativeAdrenoMetal.bundle/NativeAdrenoMetal').read_bytes() == b'old', r)
check('modes', (E / 'NativeAdrenoMetal.bundle/NativeAdrenoMetal').stat().st_mode & 0o777 == 0o755 and (E / 'NativeAdrenoMetal.bundle/sub/x.txt').stat().st_mode & 0o777 == 0o644)
tag = (R / 'var/local/relish-driver.tag').read_text().strip()
check('it knows which driver it has', any(x.startswith('driver=') and x.split('\t')[1] == tag for x in run('status')) and 'havedriver=' + tag in run('status'))
check('and again', last('driver') == 'ok')
check('no helpers yet', last('helpers').startswith('error The server does not have'))
def fake(argv):
    out = argv[-1]
    return ['/bin/sh', '-c', 'echo "== build"; mkdir -p "%s"; for h in %s; do echo "new $h" > "%s/$h"; chmod 755 "%s/$h"; done' % (out, ' '.join(helpers), out, out)] if 'helpers' in argv[1] else ['/bin/sh', '-c', 'echo "== kernel"; sleep 0.3; echo "x.c:1: error: broken"; exit 1']
srv.relish.fake_build = fake
r = run('build', 'helpers')
check('helpers are built', r[-1] == 'ok' and 'result=helpers' in r, r)
check('and put in place, the old ones beside them', last('helpers') == 'ok' and all((R / 'var/local/bin' / h).read_text() == 'new %s\n' % h and (R / 'var/local/bin' / (h + '.prev')).read_text() == 'old ' + h for h in helpers))
check('a build that fails', last('build', 'boot', 'iOS,macOS', '0') == 'error The build failed: x.c:1: error: broken')
check('an IPA into the inbox', last('ipa', 'My Game (1.2).ipa') == 'ok' and (R / 'private/var/mobile/Library/Relish/Inbox/My Game (1.2).ipa').stat().st_size == 3000002)

# a man in the middle: changes one byte of whatever passes
def meddler(where):
    m = socket.socket(); m.bind(('127.0.0.1', 0)); m.listen(5)
    def serve():
        while True:
            c, _ = m.accept(); u = socket.create_connection(('127.0.0.1', port))
            c.settimeout(5); q = b''
            while b'\r\n\r\n' not in q: q += c.recv(65536)
            n = int(q.split(b'Content-Length: ')[1].split(b'\r')[0]); h = q.index(b'\r\n\r\n') + 4
            while len(q) < h + n: q += c.recv(65536)
            u.sendall(q); d = b''
            while True:
                x = u.recv(65536)
                if not x: break
                d += x
            i = d.index(b'\r\n\r\n') + 4
            if where == 'cut': d = d[:len(d) // 2]
            elif where == 'body': d = d[:i + 10] + bytes([d[i + 10] ^ 1]) + d[i + 11:]
            elif where == 'junk': d = os.urandom(5000)
            c.sendall(d); c.close(); u.close()
    threading.Thread(target=serve, daemon=True).start(); return m.getsockname()[1]
conf = R / 'var/local/relish-server.conf'; mine = conf.read_text(); before = dev.read_bytes()
for w in ('cut', 'body', 'junk'):
    conf.write_text(mine.replace(':%d' % port, ':%d' % meddler(w)))
    check('changed on the way (%s): nothing is touched' % w, last('status').startswith('error') and last('boot', 'relish105').startswith('error') and last('driver').startswith('error') and dev.read_bytes() == before and new_ok)
conf.write_text(mine)
check('nothing left behind', not list((R / 'private/var/tmp').iterdir()) and not (E / '.relish-new').exists() and not (R / 'var/local/bin/.relish-new').exists())
check('forget', run('forget') == ['ok'] and 'paired=0' in run('status'))
print('ALL OK' if not bad else '%d FAILED' % bad); sys.exit(bad != 0)
