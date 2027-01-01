#!/usr/bin/env python3
"""mkrecovery.py OUT [--hfs FILE] [--macho FILE]: builds Relish Recovery (recovery.c) and packs it for the device tree (relish-shim tools/mkadt.py --recovery).

recovery.c -> an object (clang, on a Mac or Linux) -> a static arm64 program, linked and signed ad hoc here (no linker makes one for iOS everywhere) ->
/sbin/launchd on a small HFS+ RAM disk (ProjectRelish scripts/ios/mkhfs.py) -> OUT, without the empty parts:
  "SWRECOV1", u32 size, u32 pieces, (u32 offset, u32 length)..., the pieces. The kernel side: relish-xnu-sm8150 bsd/dev/sweet_recovery.c. MIT."""
import hashlib, os, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOP = HERE.parent.parent
BASE, SEG = 0x100000000, 0x4000
IDENT = b'org.relish.recovery\0'


def compile_c(out):
    cc = os.environ.get('CC') or ('xcrun clang' if sys.platform == 'darwin' else 'clang')
    subprocess.run(cc.split() + ['-target', 'arm64-apple-ios16.0', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
                                 '-fno-common', '-O2', '-Wall', '-Wextra', '-I', str(TOP / 'relish-shim/shim'), '-c', str(HERE / 'recovery.c'), '-o', out], check=True)


def link(obj):
    """one object into (text bytes at BASE, size of the zeroed data after it, entry)"""
    ncmds, o, secs, syms = struct.unpack_from('<I', obj, 16)[0], 32, [], None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', obj, o)
        if cmd == 0x19:
            for i in range(struct.unpack_from('<I', obj, o + 64)[0]):
                s = o + 72 + 80 * i
                name, seg = (obj[s + k:s + k + 16].split(b'\0')[0].decode() for k in (0, 16))
                addr, n, off, align, reloff, nrel, flags = struct.unpack_from('<QQIIIII', obj, s + 32)
                secs.append(dict(name=name, seg=seg, addr=addr, size=n, off=off, align=1 << align, reloff=reloff, nrel=nrel, zero=flags & 0xff == 1))
        elif cmd == 2:
            syms = struct.unpack_from('<4I', obj, o + 8)
        o += size
    at, keep = 0x1000, [s for s in secs if s['size'] and s['seg'] != '__LD' and s['name'] not in ('__compact_unwind', '__eh_frame')]
    for s in keep:
        if not s['zero']:
            if s['seg'] == '__DATA' and s['name'] not in ('__const',):
                sys.exit('mkrecovery: writable data that is not zero (%s) is not provided for' % s['name'])
            at = (at + s['align'] - 1) & -s['align']
            s['at'], at = BASE + at, at + s['size']
    text = (at + SEG - 1) & -SEG
    at = text
    for s in keep:
        if s['zero']:
            at = (at + s['align'] - 1) & -s['align']
            s['at'], at = BASE + at, at + s['size']
    data = (at - text + SEG - 1) & -SEG

    def moved(a, sect):
        s = secs[sect - 1]
        return s['at'] + a - s['addr']

    def symbol(i):
        strx, t, sect, _, value = struct.unpack_from('<IBBHQ', obj, syms[0] + 16 * i)
        name = obj[syms[2] + strx:].split(b'\0')[0].decode()
        if t & 0x0e != 0x0e:
            sys.exit('mkrecovery: %s is nowhere' % name)
        return name, moved(value, sect)

    img = bytearray(text)
    for s in keep:
        if s['zero']:
            continue
        p = s['at'] - BASE
        img[p:p + s['size']] = obj[s['off']:s['off'] + s['size']]
        add = 0
        for r in range(s['nrel']):
            a, w = struct.unpack_from('<iI', obj, s['reloff'] + 8 * r)
            idx, pc, ln, ext, kind = w & 0xffffff, w >> 24 & 1, w >> 25 & 3, w >> 27 & 1, w >> 28
            if kind == 10:                              # ADDEND of the next one
                add = idx - (1 << 24) if idx >> 23 else idx
                continue
            if not ext:
                sys.exit('mkrecovery: a relocation against a section')
            q, here = p + a, s['at'] + a
            to = symbol(idx)[1] + add
            add = 0
            i, = struct.unpack_from('<I', img, q)
            if kind == 0 and ln == 3 and not pc:
                struct.pack_into('<Q', img, q, to + struct.unpack_from('<Q', img, q)[0])
                continue
            if kind == 2:                               # BRANCH26
                i = i & 0xfc000000 | (to - here >> 2) & 0x3ffffff
            elif kind == 3:                             # PAGE21
                d = (to >> 12) - (here >> 12)
                i = i & 0x9f00001f | (d & 3) << 29 | (d >> 2 & 0x7ffff) << 5
            elif kind == 4:                             # PAGEOFF12
                sh = 0
                if i & 0x3b000000 == 0x39000000:
                    sh = i >> 30
                    if sh == 0 and i & 0x04800000 == 0x04800000:
                        sh = 4
                if (to & 0xfff) & ((1 << sh) - 1):
                    sys.exit('mkrecovery: a badly aligned address')
                i = i & 0xffc003ff | (to & 0xfff) >> sh << 10
            else:
                sys.exit('mkrecovery: relocation %d is not provided for' % kind)
            struct.pack_into('<I', img, q, i)
    start = next(v for n, v in (symbol(i) for i in range(syms[1]) if obj[syms[0] + 16 * i + 4] & 0x0e == 0x0e) if n == '_start')
    return img, data, start, [s for s in keep if not s['zero']]


def signature(image, text):
    h = b''.join(hashlib.sha256(image[o:o + 4096]).digest() for o in range(0, len(image), 4096))
    cd = struct.pack('>9I4BI', 0xfade0c02, 88 + len(IDENT) + len(h), 0x20400, 2, 88 + len(IDENT), 88, 0, len(h) // 32, len(image), 32, 2, 0, 12, 0)
    cd += struct.pack('>IIIQQQQ', 0, 0, 0, 0, 0, text, 1) + IDENT + h
    return struct.pack('>5I', 0xfade0cc0, 20 + len(cd), 1, 0, 20) + cd


def program(obj):
    img, data, start, _ = link(obj)
    text = len(img)

    def seg(name, va, vs, fo, fs, prot, sects=b'', n=0):
        return struct.pack('<II16sQQQQIIII', 0x19, 72 + len(sects), name, va, vs, fo, fs, prot, prot, n, 0) + sects
    code = struct.pack('<16s16sQQIIIIIIII', b'__text', b'__TEXT', BASE + 0x1000, text - 0x1000, 0x1000, 4, 0, 0, 0x80000400, 0, 0, 0)
    siz = len(signature(bytes(text), text))
    link_va = BASE + text + data
    state = [0] * 32 + [start]
    cmds = [seg(b'__PAGEZERO', 0, BASE, 0, 0, 0), seg(b'__TEXT', BASE, text, 0, text, 5, code, 1)]
    if data:
        cmds.append(seg(b'__DATA', BASE + text, data, 0, 0, 3))
    cmds += [seg(b'__LINKEDIT', link_va, (siz + SEG - 1) & -SEG, text, siz, 1),
             struct.pack('<4I33QII', 5, 16 + 4 * 68, 6, 68, *state, 0, 0), struct.pack('<4I', 0x1d, 16, text, siz)]
    lc = b''.join(cmds)
    img[:32 + len(lc)] = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 2, len(cmds), len(lc), 1, 0) + lc
    return bytes(img) + signature(bytes(img), text)


def pack(disk):
    pieces, i = [], 0
    n = len(disk)
    while i < n:
        if disk[i:i + 512].count(0) == len(disk[i:i + 512]):
            i += 512
            continue
        j = i
        while j < n and disk[j:j + 512].count(0) != len(disk[j:j + 512]):
            j += 512
        pieces.append((i, disk[i:j]))
        i = j
    return b'SWRECOV1' + struct.pack('<II', n, len(pieces)) + b''.join(struct.pack('<II', a, len(d)) for a, d in pieces) + b''.join(d for _, d in pieces)


def main(a):
    opt = {}
    while len(a) >= 2 and a[-2].startswith('--'):
        opt[a[-2]] = a[-1]
        a = a[:-2]
    if len(a) != 1 or set(opt) - {'--hfs', '--macho'}:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        compile_c(str(t / 'r.o'))
        prog = program((t / 'r.o').read_bytes())
        root = t / 'root'
        for d in ('sbin', 'dev', 'mnt', 'private/var'):
            (root / d).mkdir(parents=True)
        (root / 'sbin/launchd').write_bytes(prog)
        (root / 'sbin/launchd').chmod(0o755)
        subprocess.run([sys.executable, str(TOP / 'ProjectRelish/scripts/ios/mkhfs.py'), str(root), '32m', str(t / 'disk'), '--name', 'RelishRecovery', '--no-journal'], check=True)
        disk = (t / 'disk').read_bytes()
    assert len(disk) % 0x4000 == 0
    out = pack(disk)
    Path(a[0]).write_bytes(out)
    for k, v in (('--hfs', disk), ('--macho', prog)):
        if k in opt:
            Path(opt[k]).write_bytes(v)
    print('recovery: program %d KB, RAM disk %d MB, in the boot image %d KB' % (len(prog) >> 10, len(disk) >> 20, len(out) >> 10))


if __name__ == '__main__':
    main(sys.argv[1:])
