#!/usr/bin/env python3
"""Signs a thin arm64 Mach-O with machosign and checks every page and blob hash, signs an unsigned copy, then feeds it damaged files. On Linux or a Mac:
  cc -g -fsanitize=address,undefined -o /tmp/signtest signtest.c ../machosign.c -lcrypto     (a Mac needs no -lcrypto)
  python3 machosign-test.py /tmp/signtest PROGRAM      PROGRAM: thin, signed; `GOOS=darwin GOARCH=arm64 go build` makes one
MIT."""
import hashlib, os, plistlib, random, struct, subprocess, sys, tempfile
tool, src = sys.argv[1:3]
u32 = lambda d, o: struct.unpack_from('<I', d, o)[0]
u64 = lambda d, o: struct.unpack_from('<Q', d, o)[0]
B = lambda d, o: struct.unpack_from('>I', d, o)[0]
W = tempfile.mkdtemp(prefix='machosign.')
env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0')

def lcs(d):
    o = 32
    for _ in range(u32(d, 16)):
        yield u32(d, o), o
        o += u32(d, o + 4)

def linkedit(d): return [o for c, o in lcs(d) if c == 0x19 and d[o + 8:o + 18] == b'__LINKEDIT'][0]

def verify(f):
    d = open(f, 'rb').read()
    s, = [o for c, o in lcs(d) if c == 0x1d]
    off, size, le = u32(d, s + 8), u32(d, s + 12), linkedit(d)
    assert off + size == len(d) and u64(d, le + 40) + u64(d, le + 48) == len(d) and u64(d, le + 32) >= u64(d, le + 48)
    sb, bl = d[off:], {}
    for i in range(B(sb, 8)):
        o = B(sb, 16 + 8 * i)
        bl[B(sb, 12 + 8 * i)] = sb[o:o + B(sb, o + 4)]
    cd = bl[0]
    ho, n, lim = B(cd, 16), B(cd, 28), B(cd, 32)
    assert lim == off
    for i in range(n): assert hashlib.sha256(d[i * 4096:min((i + 1) * 4096, lim)]).digest() == cd[ho + 32 * i:ho + 32 * i + 32], i
    for t in (2, 5, 7):
        if t in bl: assert hashlib.sha256(bl[t]).digest() == cd[ho - 32 * t:ho - 32 * t + 32], t
    return n

def run(i, o, ents): return subprocess.run([tool, i, o, 'org.test', *([ents] if ents else [])], capture_output=True, text=True, env=env, timeout=60)

ents, a, un, b = (os.path.join(W, x) for x in ('ents.plist', 'a', 'unsigned', 'b'))
plistlib.dump({'application-identifier': 'T.a&b', 'get-task-allow': True, 'n': -129, 'l': ['x', ''], 'd': {'z': False, 'a': []}}, open(ents, 'wb'))
r = run(src, a, ents); assert r.returncode == 0, r.stdout + r.stderr
print('signed anew:', verify(a), 'pages right')
d = bytearray(open(src, 'rb').read())
s, = [o for c, o in lcs(d) if c == 0x1d]
off, end, le = u32(d, s + 8), 32 + u32(d, 20), linkedit(d)
if s + 16 == end:
    struct.pack_into('<Q', d, le + 48, off - u64(d, le + 40)); struct.pack_into('<II', d, 16, u32(d, 16) - 1, u32(d, 20) - 16); d[s:end] = bytes(16)
    open(un, 'wb').write(d[:off])
    r = run(un, b, None); assert r.returncode == 0, r.stdout + r.stderr
    print('from unsigned:', verify(b), 'pages right')
random.seed(5); base = open(src, 'rb').read(); x = open(ents, 'rb').read(); ok = 0
for k in range(500):
    m, y = bytearray(base), bytearray(x)
    if k % 7 == 0: m = m[:random.randrange(len(m))]
    for _ in range(random.randrange(1, 6)):
        o = random.choice([random.randrange(3000), random.randrange(64)])
        if o + 4 < len(m): struct.pack_into('<I', m, o, random.choice([0, 1, 0xffffffff, 0x7fffffff, random.getrandbits(32), random.randrange(5000)]))
    if k % 2:
        for _ in range(3): y[random.randrange(len(y))] = random.choice(b'<>/&a \x00k')
    open(un, 'wb').write(m); open(ents, 'wb').write(y)
    r = run(un, b, ents); ok += r.returncode == 0
    assert r.returncode in (0, 1) and 'Sanitizer' not in r.stderr and 'runtime error' not in r.stderr, r.stderr
print('500 damaged files: no faults (%d could still be signed)' % ok)
