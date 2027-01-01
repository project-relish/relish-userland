#!/usr/bin/env python3
"""update-test.py: a whole iOS update on made-up files: ProjectRelish's ios-update.py compares, relish-osupdate (built for this computer) takes the files, the real
recovery program in the emulated processor puts them in place; then with the power cut after every single step, and undone again. Linux, as root (owners); gcc,
libssl-dev, and recovery-test.py's needs.   python3 tests/update-test.py [FOLDER-FOR-PICTURES]"""
import importlib.util, io, os, plistlib, shutil, stat, struct, subprocess, sys, tarfile, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[2]


def module(p, n):
    s = importlib.util.spec_from_file_location(n, p)
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


rt = module(HERE / 'recovery-test.py', 'rt')
up = module(TOP / 'ProjectRelish/scripts/ios/ios-update.py', 'up')
T = Path(tempfile.mkdtemp(prefix='osupdate.'))
P = T / 'phone'
D = up.DSC


def tar(p, files):
    p.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(p, 'w', format=tarfile.PAX_FORMAT) as t:
        made = set()
        for n, v in files.items():
            up_ = n.split('/')[:-1]
            for i in range(1, len(up_) + 1):
                d = '/'.join(up_[:i])
                if d not in made:
                    made.add(d)
                    m = tarfile.TarInfo('./' + d)
                    m.type, m.mode = tarfile.DIRTYPE, 0o755
                    t.addfile(m)
            m = tarfile.TarInfo('./' + n)
            m.mtime, m.mode = 1700000000, 0o755 if 'bin/' in n else 0o644
            if isinstance(v, tuple):
                m.type, m.linkname = (tarfile.SYMTYPE, v[1]) if v[0] == 'l' else (tarfile.LNKTYPE, './' + v[1])
                t.addfile(m)
            else:
                m.size = len(v)
                m.uid = 501 if n.startswith('Applications') else 0
                t.addfile(m, io.BytesIO(v))


PL = lambda **k: plistlib.dumps(k, fmt=plistlib.FMT_BINARY)
jobs = lambda *l, **more: PL(LaunchDaemons={'/x/' + x: dict({'Label': x}, **more.get(x, {})) for x in l})


def version(d, v, new):
    osr = {'System/Library/CoreServices/SystemVersion.plist': plistlib.dumps(dict(ProductVersion=v, ProductBuildVersion='B' + v)), 'usr/bin/same': b'same', 'usr/bin/tool': b'tool ' + v.encode(),
           'usr/lib/lib.dylib': b'lib' * 1000 + v.encode(), 'usr/lib/link.dylib': ('l', 'lib.dylib' if not new else 'other.dylib'), 'usr/lib/twin': ('h', 'usr/lib/lib.dylib'),
           'System/Library/xpc/launchd.plist': jobs('a', 'fairplayd', 'backboardd', *(['new'] if new else ['old']), backboardd={'EnvironmentVariables': {'V': v}}),
           'Applications/Kept.app/Kept': b'kept' + v.encode(), 'Applications/Gone.app/Gone': b'gone' + v.encode(), 'usr/bin/ours-same': b'apple',
           'private/var/db/thing': b'x' + v.encode(), 'private/var/staged_system_apps/Safari.app/Safari': b'saf' + v.encode()}
    osr.update({'usr/new/deep/file': b'new', 'Applications/Gone.app/Extra': b'e', 'usr/bin/was-folder': b'now a file'} if new else
               {'usr/bin/removed': b'bye', 'usr/bin/removed-ours': b'bye', 'usr/bin/was-folder/in': b'in'})
    tar(d / 'os-root.tar', osr)
    tar(d / 'overlay/os-root-lowered.tar', {'usr/bin/tool': b'lowered ' + v.encode()})
    tar(d / 'systemos-cryptex.tar', {D + '/dyld_shared_cache_arm64e': b'main' + v.encode(), D + '/dyld_shared_cache_arm64e.42': os.urandom(5000) if new else b'c' * 5000, 'usr/bin/only-cryptex': b'oc' + v.encode()})
    tar(d / 'appos-cryptex.tar', {'System/App/x': b'app' + v.encode()})
    for n in ('systemos-cryptex-lowered', 'driverkit-dsc-lowered', 'appos-cryptex-lowered', 'dsc-lowered-0'):
        tar(d / 'overlay' / (n + '.tar'), {})


def look(top):
    """what a tree is: everything but the inode numbers, which only say what belongs together"""
    t, ino = {}, {}
    for r, ds, fs in os.walk(top):
        for n in ds + fs:
            p = os.path.join(r, n)
            k = os.path.relpath(p, top)
            if k.startswith('private/var/relish-update'):
                continue
            s = os.lstat(p)
            if stat.S_ISDIR(s.st_mode):
                t[k] = ('d', s.st_mode)
            elif stat.S_ISLNK(s.st_mode):
                t[k] = ('l', os.readlink(p))
            else:
                t[k] = ('f', s.st_mode, s.st_uid, open(p, 'rb').read(), ino.setdefault(s.st_ino, k) if s.st_nlink > 1 else '')
    # the group's name: its first name
    groups = {}
    for k, v in t.items():
        if v[0] == 'f' and v[4]:
            groups.setdefault(v[4], []).append(k)
    return {k: v[:4] + (min(groups[v[4]]) if v[0] == 'f' and v[4] and len(groups[v[4]]) > 1 else '',) if v[0] == 'f' else v for k, v in t.items()}


def build(t):
    made = {}
    for n in sorted(t, key=lambda n: (t[n].kind != 'd', n)):
        x, p = t[n], P / n
        if x.kind == 'd':
            p.mkdir(parents=True, exist_ok=True)
        elif x.kind == 'l':
            p.parent.mkdir(parents=True, exist_ok=True)
            os.symlink(x.to, p)
        elif id(x) in made:
            os.link(made[id(x)], p)
        else:
            p.write_bytes(x.read())
            os.chmod(p, x.mode)
            os.chown(p, x.uid, x.gid)
            made[id(x)] = p


def main():
    pics = Path(sys.argv[1]) if len(sys.argv) > 1 else None
    version(T / 'old', '27.2', False)
    version(T / 'new', '27.3.1', True)
    src = TOP / 'relish-userland/ios/osupdate/relish-osupdate.c'
    tool = T / 'osupdate'
    subprocess.run(['gcc', '-w', '-DROOT="%s"' % P, '-o', str(tool), str(src), '-lcrypto'], check=True)
    old, new = up.root_of(T / 'old'), up.root_of(T / 'new')
    # our patches stand for themselves here: the clock and one program
    up.clock_file = lambda t: up.OS + '/' + D + '/dyld_shared_cache_arm64e.42'
    up.clock = lambda x: x.like(x.read() + b' clock')
    up.PATCHES.clear()
    up.PATCHES['usr/bin/tool'] = lambda x: x.like(x.read() + b' patched')
    build(old)
    c42 = P / up.OS / D / 'dyld_shared_cache_arm64e.42'
    with open(c42, 'ab') as f:
        f.write(b' clock')
    with open(P / 'usr/bin/tool', 'ab') as f:
        f.write(b' patched')
    (P / 'usr/bin/ours-same').write_bytes(b'ours')
    (P / 'usr/bin/removed-ours').write_bytes(b'ours')
    (P / 'usr/bin/mine-only').write_bytes(b'mine')
    shutil.rmtree(P / 'Applications/Gone.app')
    (P / 'Applications/Mine.app').mkdir()
    (P / 'Applications/Mine.app/Mine').write_bytes(b'my app')
    (P / 'private/var/mobile').mkdir(parents=True)
    (P / 'private/var/mobile/photo').write_bytes(b'my photo')
    os.symlink('private/var', P / 'var')
    (P / 'System/Library/xpc/launchd.plist').write_bytes(jobs('a', 'backboardd', 'old', 'com.sweet.wland', backboardd={'EnvironmentVariables': {'V': '27.2', 'Ours': '1'}}))
    before = look(P)

    run = lambda *a, data=None, bad=False: subprocess.run([str(tool), *a], input=data, capture_output=True, check=not bad)
    listed = up.phone_list(run('list').stdout)
    assert not any(n.startswith('private/var') for n in listed) and listed['Applications/Mine.app/Mine'][7]
    # as on the phone, where the root is / itself
    subprocess.run(['gcc', '-w', '-static', '-o', str(P / 'private/var/osupdate'), str(src), '-lcrypto'], check=True)
    r = subprocess.run(['chroot', str(P), '/private/var/osupdate', 'list'], capture_output=True, check=True)
    assert {k: v[:5] + v[7:] for k, v in up.phone_list(r.stdout).items()} == {k: v[:5] + v[7:] for k, v in listed.items()} and len(listed) > 20
    os.unlink(P / 'private/var/osupdate')
    fetch = lambda n: (P / n).read_bytes()
    make = lambda new, new_dir, again=(): up.with_links(new, listed, dict(old=old, fetch=fetch, theirs=set(), mine=set(), again=list(again), old_dir=T / 'old', new_dir=new_dir))
    # the same version over itself: nothing to do; --again: those files, with all their names
    plan, conflicts = make(old, T / 'old')
    assert not plan.lines and not conflicts, (plan.lines, conflicts)
    plan, conflicts = make(old, T / 'old', ['usr/lib'])
    assert not conflicts and sorted(l.split('\t')[1] for l in plan.lines) == ['usr/lib/lib.dylib', 'usr/lib/link.dylib', 'usr/lib/twin'], plan.lines
    # a conflict is said, not solved
    (P / 'usr/lib/lib.dylib').write_bytes(b'?')
    clash = up.with_links(new, up.phone_list(run('list').stdout), dict(old=old, fetch=fetch, theirs=set(), mine=set(), again=[], old_dir=T / 'old', new_dir=T / 'new'))[1]
    assert {n for n, _ in clash} == {'usr/lib/lib.dylib', 'usr/lib/twin', 'usr/bin/was-folder'}, clash
    (P / 'usr/lib/lib.dylib').write_bytes(old['usr/lib/lib.dylib'].read())
    plan, conflicts = make(new, T / 'new')
    # a folder whose place a file takes is a conflict too; here it is told to be the new version's
    assert [n for n, _ in conflicts] == ['usr/bin/was-folder'], conflicts
    del new['usr/bin/was-folder']
    plan, conflicts = make(new, T / 'new')
    assert not conflicts
    text = up.text_of(plan)
    print('plan: %d changes, %s' % (len(plan.lines), plan.count))

    # sending: broken off, damaged, then right
    need = [int(x) for x in run('begin', data=text).stdout.split()]
    assert sorted(need) == sorted(plan.send)
    b = io.BytesIO()
    up.stream(plan, need, b)
    b = b.getvalue()
    assert run('receive', data=b[:len(b) // 2], bad=True).returncode and run('ready', bad=True).returncode
    need2 = [int(x) for x in run('begin', data=text).stdout.split()]
    assert 0 < len(need2) < len(need)
    k = struct.pack('<IQ', need2[0], plan.send[need2[0]].size)
    assert b'did not arrive right' in run('receive', data=k + b'\0' * plan.send[need2[0]].size, bad=True).stderr
    b = io.BytesIO()
    up.stream(plan, need2, b)
    run('receive', data=b.getvalue())
    run('ready')
    assert run('status').stdout == b'ready\n' and look(P) == before, 'something in use was touched'
    for bad_line in (b'F 0 644 0 0 0 1 x\t/etc/x\nEND 1\n', b'R 0\tprivate/var/mobile\nEND 1\n', b'R 0\ta/../b\nEND 1\n', b'R 0\ta\nEND 2\n', b'R 9\ta\nEND 1\n'):
        assert run('begin', data=bad_line, bad=True).returncode, bad_line
    assert run('status').stdout == b'ready\n'

    # in recovery
    subprocess.run([sys.executable, str(HERE.parent / 'mkrecovery.py'), str(T / 'r.bin'), '--macho', str(T / 'r')], check=True, stdout=subprocess.DEVNULL)
    K = rt.KEY
    save = T / 'save'
    shutil.copytree(P, save, symlinks=True, copy_function=lambda a, b: shutil.copy2(a, b, follow_symlinks=False))
    subprocess.run(['rm', '-rf', str(save)], check=True)
    subprocess.run(['cp', '-a', str(P), str(save)], check=True)

    def reset(frm=save):
        subprocess.run(['rm', '-rf', str(P)], check=True)
        subprocess.run(['cp', '-a', str(frm), str(P)], check=True)

    def recovery(events, budget=None):
        ph = rt.Phone(T / 'r', str(P), events, apfs=1)
        ph.budget = budget
        ph.run()
        return ph
    ph = recovery(K(0) + K(2) + K(0) + K(0))        # Update iOS, Yes, back
    assert 'iOS 27.3.1 is in place' in ph.log and ph.mark == 0 and run('status').stdout == b'done\n', ph.log
    if pics:
        pics.mkdir(exist_ok=True)
        for i, p in enumerate(ph.pictures):
            p.resize((480, 1040)).save(pics / ('update-%d.png' % i))
    after = look(P)
    want = {k: v for k, v in before.items()}
    for n, x in new.items():                        # what a phone that got it all must be
        if n.startswith('Applications/Gone.app') or n == 'usr/bin/ours-same':
            continue
        if x.kind == 'f' and n != 'System/Library/xpc/launchd.plist':
            d = x.read() + (b' patched' if n == 'usr/bin/tool' else b' clock' if n.endswith('.42') else b'')
            assert after[n][0] == 'f' and after[n][3] == d and after[n][1] & 0o7777 == x.mode and after[n][2] == x.uid, n
        elif x.kind == 'l':
            assert after[n] == ('l', x.to), n
    assert 'usr/bin/removed' not in after and after['usr/bin/removed-ours'][3] == b'ours' and after['usr/bin/ours-same'][3] == b'ours' and after['usr/bin/mine-only'][3] == b'mine'
    assert after['usr/lib/lib.dylib'][4] == after['usr/lib/twin'][4] == 'usr/lib/lib.dylib' and after['private/var/mobile/photo'] == before['private/var/mobile/photo']
    assert after[D + '/dyld_shared_cache_arm64e.42'][4] == after[up.OS + '/' + D + '/dyld_shared_cache_arm64e.42'][4] != ''
    j = plistlib.loads(after['System/Library/xpc/launchd.plist'][3])['LaunchDaemons']
    assert set(j) == {'/x/a', '/x/backboardd', '/x/new', '/x/com.sweet.wland'} and j['/x/backboardd']['EnvironmentVariables'] == {'V': '27.3.1', 'Ours': '1'}, j
    assert not any('Gone.app' in n for n in after)
    print('ok   in place: every file as it must be, ours and the data kept')
    done = T / 'done'
    subprocess.run(['cp', '-a', str(P), str(done)], check=True)

    ph = recovery(K(2) + K(2) + K(0) + K(2) + K(0) + K(0))        # Undo
    assert run('status').stdout == b'ready\n' and look(P) == before and ph.mark == 0, ph.log
    print('ok   undone: as before')
    # the power goes after every step, on the way there and on the way back; the next start finishes it
    for frm, events, end, tree in ((save, K(0) + K(2) + K(0), b'done\n', after), (done, K(2) + K(2) + K(0) + K(2) + K(0), b'ready\n', before)):
        steps = cuts = 0
        while True:
            reset(frm)
            ph = recovery(events, steps)
            if ph.budget and ph.budget > 0 or run('status').stdout == end:
                break
            mid = run('status').stdout.strip()
            if mid in (b'applying', b'undoing'):
                assert ph.mark == 1, 'the next start would be a half iOS'
                ph = recovery([])                   # starts again, nobody touches anything
                cuts += 1
                assert run('status').stdout == end and ph.mark == 0 and look(P) == tree, (steps, ph.log)
            else:
                assert look(P) == look(frm), steps
            steps += 1
        print('ok   power cut after each of %d steps (%d in the middle): the next start finishes' % (steps, cuts))
    # cut on the way there, then undone instead
    reset(save)
    recovery(K(0) + K(2) + K(0), 12)
    # something goes wrong in the middle: it goes back by itself
    reset(save)
    os.unlink(P / 'usr/bin/same')
    n = next(l.split()[1] for l in plan.lines if l.endswith('\tusr/lib/lib.dylib'))
    real = rt.Phone.real
    ph = rt.Phone(T / 'r', str(P), K(0) + K(2) + K(0) + K(0), apfs=1)
    call = ph.call

    def broken(nr, x):
        if nr == 128 and ph.s(x[0]).endswith('/new/' + n):
            return -5
        return call(nr, x)
    ph.call = broken
    ph.run()
    was = dict(before)
    del was['usr/bin/same']
    assert 'goes back as it was' in ph.log and run('status').stdout == b'ready\n' and look(P) == was, ph.log
    print('ok   an error in the middle: everything back')
    reset(done)
    assert run('cancel', bad=True).returncode
    run('finish')
    assert not (P / 'private/var/relish-update').exists() and look(P) == after and run('status').stdout == b'none\n'
    shutil.rmtree(T)
    print('ALL OK')


main()
