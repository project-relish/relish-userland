#!/usr/bin/env python3
"""recovery-test.py: runs the very program that goes on the phone (mkrecovery.py --macho) in an emulated processor, with a pretend kernel under it: a folder as iOS's
disk, a panel that is saved as pictures, keys and fingers from a list. Needs: pip install unicorn pillow, clang.   python3 tests/recovery-test.py [FOLDER-FOR-PICTURES]"""
import os, shutil, struct, subprocess, sys, tempfile
from pathlib import Path
from PIL import Image
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_INTR
from unicorn import arm64_const as A

HERE = Path(__file__).resolve().parent
W, H, BASE = 1440, 3120, 0x100000000
KEY = lambda k: [(0, k, 1, 0, 0), (0, k, 0, 0, 0)]
TAP = lambda x, y: [(1, 0, 1, x, y), (1, 0, 0, x, y)]


class End(Exception):
    pass


class Phone:
    def __init__(self, macho, disk, events, apfs=0, mount_errno=(), unreadable=(), disk_errno=0, stop_in_read=False, packed=()):
        self.disk, self.events, self.apfs, self.unreadable = disk, list(events), apfs, unreadable
        self.mount_errno, self.disk_errno, self.stop_in_read = list(mount_errno), disk_errno, stop_in_read
        self.packed, self.writable, self.mark, self.budget = packed, False, 0, None
        self.panel, self.pictures, self.log, self.calls, self.fds, self.wait, self.left = bytearray(W * H * 4), [], '', [], {}, 0, None
        self.dirs, self.nfd = {}, 3
        b = macho.read_bytes()
        self.u = u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        o = 32
        for _ in range(struct.unpack_from('<I', b, 16)[0]):
            cmd, size = struct.unpack_from('<II', b, o)
            if cmd == 0x19:
                va, vs, fo, fs = struct.unpack_from('<QQQQ', b, o + 24)
                if va:
                    u.mem_map(va, vs)
                    u.mem_write(va, b[fo:fo + fs])
            elif cmd == 5:
                pc, = struct.unpack_from('<Q', b, o + 16 + 32 * 8)
            o += size
        u.mem_map(0x200000000, 1 << 20)
        u.reg_write(A.UC_ARM64_REG_SP, 0x200000000 + (1 << 20) - 0x108)     # not aligned, as the kernel may leave it
        u.reg_write(A.UC_ARM64_REG_CPACR_EL1, 3 << 20)
        u.hook_add(UC_HOOK_INTR, self.svc)
        self.pc = pc

    def run(self):
        try:
            self.u.emu_start(self.pc, 0)
        except End:
            pass
        return self

    def cut(self):
        if self.budget is not None:
            if self.budget == 0:
                raise End
            self.budget -= 1

    def s(self, a):
        r = b''
        while b'\0' not in r:
            r += bytes(self.u.mem_read(a + len(r), 64))
        return r.split(b'\0')[0].decode()

    def snap(self):
        im = Image.frombytes('RGB', (W, H), bytes(self.panel), 'raw', 'BGRX')
        self.pictures.append(im)

    def real(self, p):
        return self.disk + p[4:] if p == '/mnt' or p.startswith('/mnt/') else None

    def svc(self, u, no, _):
        x = [u.reg_read(A.UC_ARM64_REG_X0 + i) for i in range(6)]
        n = u.reg_read(A.UC_ARM64_REG_X16)
        assert no == 2, 'exception %d at %#x' % (no, u.reg_read(A.UC_ARM64_REG_PC))
        r = self.call(n, x)
        bad = r < 0
        u.reg_write(A.UC_ARM64_REG_X0, -r if bad else r)
        f = u.reg_read(A.UC_ARM64_REG_NZCV)
        u.reg_write(A.UC_ARM64_REG_NZCV, f | 1 << 29 if bad else f & ~(1 << 29))

    def call(self, n, x):
        u = self.u
        fd = x[0] - (1 << 64) if x[0] >> 63 else x[0]
        if n == 5:
            p = self.s(x[0])
            self.calls.append('open ' + p)
            if p in ('/dev/console', '/dev/recovery'):
                self.nfd += 1
                self.fds[self.nfd] = p
                return self.nfd
            q = self.real(p)
            if x[1] & 0x200:
                if not self.writable or not os.path.isdir(os.path.dirname(q)):
                    return -30
                self.cut()
                self.nfd += 1
                self.fds[self.nfd] = [p, 0, open(q, 'wb')]
                return self.nfd
            if q is None or not os.path.lexists(q):
                return -2
            if p in self.unreadable and os.path.isdir(q):
                return -5
            if x[1] & 0x20000000 and os.path.islink(q):
                return -62
            self.nfd += 1
            self.fds[self.nfd] = [p, 0, open(q, 'rb') if os.path.isfile(q) else None]
            return self.nfd
        if n == 6:
            f = self.fds.pop(fd, None)
            if isinstance(f, list) and f[2]:
                f[2].close()
            return 0
        if n == 3:
            f = self.fds[fd]
            if f == '/dev/recovery':
                if self.wait:
                    self.snap()
                    if not self.events:
                        raise End
                if self.wait == 0 and not self.stop_in_read:
                    return 0
                e = b''.join(struct.pack('<IIIii', *k) for k in self.events[:2])
                del self.events[:2]
                u.mem_write(x[1], e)
                return len(e)
            if f[0] in self.packed:
                return -22
            if f[0] in self.unreadable:
                return -5
            d = f[2].read(x[2])
            if d:
                u.mem_write(x[1], d)
            return len(d)
        if n == 4:
            if self.fds.get(fd) == '/dev/console':
                self.log += bytes(u.mem_read(x[1], x[2])).decode()
            elif isinstance(self.fds.get(fd), list) and self.fds[fd][2].writable():
                self.fds[fd][2].write(u.mem_read(x[1], x[2]))
            return x[2]
        if n == 154:
            assert x[2] % 4 == 0 and x[3] + x[2] <= len(self.panel), 'outside the panel'
            self.panel[x[3]:x[3] + x[2]] = u.mem_read(x[1], x[2])
            return x[2]
        if n == 54:
            c = x[1] & 0xff
            size = x[1] >> 16 & 0x1fff
            if c == 1:
                assert size == 64
                u.mem_write(x[2], struct.pack('<4I32siiQ', W, H, W * 4, 1, b'hotdogg', self.disk_errno, self.apfs, 80 << 30))
            elif c == 2:
                self.wait, = struct.unpack('<I', u.mem_read(x[2], 4))
            elif c == 3:
                assert size == 64
                u.mem_write(x[2], struct.pack('<i60s', 0, b'disk1s1'))
            return 0
        if n == 167:
            t, on = self.s(x[0]), self.s(x[1])
            a = struct.unpack('<QQQ', u.mem_read(x[3], 24)) if x[3] else (0, 0, 0)
            self.calls.append('mount %s %s flags %d from %s mode %d' % (t, on, x[2], self.s(a[0]) if a[0] else '-', a[2]))
            if on == '/mnt' and self.mount_errno:
                e = self.mount_errno.pop(0)
                if e:
                    return -e
            if on == '/mnt':
                self.writable = not x[2] & 1
            return 0
        if n in (128, 136, 137, 15, 16):
            q = self.real(self.s(x[0]))
            if not self.writable:
                return -30
            self.cut()
            try:
                if n == 128:
                    os.rename(q, self.real(self.s(x[1])))
                elif n == 136:
                    os.mkdir(q)
                elif n == 137:
                    os.rmdir(q)
                elif n == 15:
                    os.chmod(q, x[1] & 0o7777)
                else:
                    os.lchown(q, x[1] & 0xffffffff, x[2] & 0xffffffff)
            except OSError as e:
                return -e.errno
            return 0
        if n in (159, 36, 90, 92, 12, 61):
            self.calls.append('call %d' % n)
            return 0
        if n == 340:
            q = self.real(self.s(x[0]))
            if q is None or not os.path.lexists(q):
                return -2
            t = os.lstat(q)
            u.mem_write(x[1], struct.pack('<iHHQIIiI', 7, t.st_mode, t.st_nlink, t.st_ino, 0, 0, 0, 0) + bytes(64) + struct.pack('<qqiI', t.st_size, t.st_blocks, 4096, 0x20 if self.s(x[0]) in self.packed else 0) + bytes(24))
            return 0
        if n == 345:
            u.mem_write(x[1], struct.pack('<IiQQQQQ', 4096, 4096, 80 << 18, 60 << 18, 50 << 18, 0, 0) + bytes(2168 - 48))
            return 0
        if n == 344:
            f = self.fds[fd]
            if f[2] is None and f[1] == 0:
                f[1] = [('.', 1), ('..', 1)] + sorted((k, 1) for k in os.listdir(self.real(f[0])))
            out = b''
            while f[1]:
                m = f[1][0][0].encode()
                l = (21 + len(m) + 1 + 7) & ~7
                if len(out) + l > min(x[2], 1024):
                    break
                f[1].pop(0)
                out += (struct.pack('<QQHHB', 99, 0, l, len(m), 0) + m + b'\0').ljust(l, b'\0')
            u.mem_write(x[1], out)
            f[1] = f[1] or []
            return len(out)
        if n == 274 and self.s(x[0]) == 'kern.sweet_next_start':
            self.mark, = struct.unpack('<i', u.mem_read(x[4], 4))
            return 0
        if n == 274:
            t = b''.join(b'line %d of the log before\n' % i for i in range(9000)) + b'panic(cpu 3 caller 0x1): something\nlast\n' + b'x' * 300 + b'\n'
            t = t[-262144:]
            size, = struct.unpack('<Q', u.mem_read(x[3], 8))
            assert size >= len(t)
            u.mem_write(x[2], t)
            u.mem_write(x[3], struct.pack('<Q', len(t)))
            return 0
        if n == 42:
            u.reg_write(A.UC_ARM64_REG_X1, 91)
            self.fds[90] = ['pipe', 0, open(os.path.join(self.disk, 'fsck-says'), 'rb')]
            return 90
        if n == 2:
            u.reg_write(A.UC_ARM64_REG_X1, 0)
            return 4242
        if n == 7:
            if x[1]:
                u.mem_write(x[1], struct.pack('<I', 0))
            return 4242
        if n == 55:
            self.left = x[0]
            self.snap()
            raise End
        raise AssertionError('system call %d' % n)


def main():
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else None
    t = Path(tempfile.mkdtemp())
    subprocess.run([sys.executable, str(HERE.parent / 'mkrecovery.py'), str(t / 'r.bin'), '--macho', str(t / 'r'), '--hfs', str(t / 'hfs')], check=True)
    b = (t / 'r.bin').read_bytes()                       # as the kernel unpacks it
    size, n = struct.unpack_from('<II', b, 8)
    d, at = bytearray(size), 16 + 8 * n
    for i in range(n):
        o, l = struct.unpack_from('<II', b, 16 + 8 * i)
        d[o:o + l] = b[at:at + l]
        at += l
    assert at == len(b) and bytes(d) == (t / 'hfs').read_bytes(), 'packing'
    ios = t / 'ios'
    for p, c in (('System/Library/CoreServices/SystemVersion.plist', b'<plist><dict><key>ProductBuildVersion</key>\n<string>24B119</string>\n<key>ProductVersion</key>\n\t<string>27.2</string></dict></plist>' + b' ' * 200),
                 ('System/Library/Filesystems/hfs.fs/fsck_hfs', b'x'), ('System/Library/Filesystems/apfs.fs/fsck_apfs', b'x'), ('sbin/launchd', os.urandom(3 << 20)),
                 ('private/var/mobile/note', b'hello'), ('dev/null', b''), ('fsck-says', b'** Checking\n** The volume appears to be OK.\n')):
        (ios / p).parent.mkdir(parents=True, exist_ok=True)
        (ios / p).write_bytes(c)
    for i in range(60):
        (ios / 'private/var' / ('file %d with a rather long name to fill the buffers' % i)).write_bytes(b'z' * i)
    os.link(ios / 'sbin/launchd', ios / 'sbin/again')
    os.symlink('/etc/none', ios / 'link')
    disk = str(ios)

    def case(name, ph, *want):
        ph.run()
        for w in want:
            assert w in ph.log + '\n'.join(ph.calls), '%s: no "%s" in\n%s\n%s' % (name, w, ph.log, '\n'.join(ph.calls[-20:]))
        if out:
            out.mkdir(parents=True, exist_ok=True)
            for i, p in enumerate(ph.pictures):
                p.resize((W // 3, H // 3)).save(out / ('%s-%d.png' % (name, i)))
        print('ok  ', name, '(%d pictures)' % len(ph.pictures))
        return ph
    m = t / 'r'
    files = sum(len([f for f in fs if not os.path.islink(os.path.join(r, f))]) for r, _, fs in os.walk(disk)) - 1
    p = case('check-hfs', Phone(m, disk, KEY(0) + KEY(0) + KEY(1)), 'iOS 27.2 on /dev/ufsroot0', 'mount hfs /mnt flags 1 from /dev/ufsroot0', 'Structure: no fault found', '%d files, 0.0 GB read, 0 cannot' % files, 'The disk is fine')
    assert len(p.pictures) == 4
    case('check-apfs', Phone(m, disk, TAP(700, 1400), apfs=1, mount_errno=[22]), 'mode 1', 'mode 0', 'from /dev/disk1s1', 'fsck', 'The disk is fine')
    case('unreadable', Phone(m, disk, KEY(0), unreadable=('/mnt/sbin/launchd', '/mnt/sbin/again', '/mnt/private/var/mobile')), 'cannot be read, error 5: /sbin/', '/private/var/mobile', '2 cannot be read', 'There are faults')
    case('packed', Phone(m, disk, KEY(0), packed=('/mnt/private/var/mobile/note',)), '0 cannot be read', '1 stored compressed', 'The disk is fine')
    case('stopped', Phone(m, disk, KEY(0) + KEY(0), stop_in_read=True), 'Stopped')
    case('log', Phone(m, disk, KEY(2) + KEY(0) + KEY(1) + KEY(1) + KEY(2) + KEY(0)), 'Log before this start')
    p = case('restart', Phone(m, disk, TAP(700, 1300 + 480 + 20)), 'Restarting', 'call 159', 'call 36')
    assert p.left == 0
    p = case('off', Phone(m, disk, KEY(1) + KEY(0)), 'Turning off')
    assert p.left == 8
    case('no-disk', Phone(m, disk, KEY(0), disk_errno=6), "iOS's disk does not answer, error 6")
    case('mount-fails', Phone(m, disk, KEY(0), mount_errno=[22, 30, 0]), 'cannot be opened, error 22 (HFS+)')
    case('dirty', Phone(m, disk, KEY(0), mount_errno=[30]), 'was carried out', 'mount hfs /mnt flags 0', 'The disk is fine')
    shutil.rmtree(t)
    print('ALL OK')


if __name__ == '__main__':
    main()
