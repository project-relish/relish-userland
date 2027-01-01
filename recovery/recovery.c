/*
 * Relish Recovery: the only program of the recovery system. It is /sbin/launchd on a RAM disk that iOS's kernel starts from when the boot menu's Recovery is
 * chosen (relish-xnu-sm8150 bsd/dev/sweet_recovery.c). No library, no file of Apple's: it talks to the kernel directly, draws on the panel through
 * /dev/recovery and gets keys and fingers from it. What it does and finds goes to the console too, so to the log iOS can read later (kern.sweet_log_prev).
 *
 * iOS's disk is mounted read-only, except while an update that iOS made ready is put in place (an HFS+ journal left open is carried out first, as iOS would). Built by mkrecovery.py. 2026-12-31. MIT.
 */
#include <stdint.h>
#include "font.h"

typedef uint64_t u64;
typedef uint32_t u32;
typedef uint8_t u8;
typedef int64_t i64;

/* ---------------------------------------------------------------- the kernel */
#define SYS_fork 2
#define SYS_read 3
#define SYS_write 4
#define SYS_open 5
#define SYS_close 6
#define SYS_wait4 7
#define SYS_exit 1
#define SYS_sync 36
#define SYS_kill 37
#define SYS_pipe 42
#define SYS_ioctl 54
#define SYS_reboot 55
#define SYS_execve 59
#define SYS_chroot 61
#define SYS_chdir 12
#define SYS_chmod 15
#define SYS_chown 16
#define SYS_rename 128
#define SYS_mkdir 136
#define SYS_rmdir 137
#define SYS_dup2 90
#define SYS_fcntl 92
#define SYS_pwrite 154
#define SYS_unmount 159
#define SYS_mount 167
#define SYS_sysctlbyname 274
#define SYS_lstat64 340
#define SYS_getdirentries64 344
#define SYS_statfs64 345

#ifndef TEST
/* the result, or -errno; X1: the second result (fork: 1 in the child; pipe: the other end) */
static i64 sys(int n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 *x1)
{
	register i64 r0 __asm__("x0") = a;
	register i64 r1 __asm__("x1") = b;
	register i64 r2 __asm__("x2") = c;
	register i64 r3 __asm__("x3") = d;
	register i64 r4 __asm__("x4") = e;
	register i64 r5 __asm__("x5") = f;
	register i64 r16 __asm__("x16") = n;
	i64 bad;
	__asm__ volatile("svc #0x80\n\tcset %[bad], cs" : "+r"(r0), "+r"(r1), [bad] "=&r"(bad) : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r16)
	    : "memory", "cc", "x17");
	if (x1) *x1 = r1;
	return bad ? -r0 : r0;
}
__asm__(".text\n.globl _start\n.p2align 2\n_start:\n\tmov x9, sp\n\tand x9, x9, #~15\n\tmov sp, x9\n\tbl _recovery_main\n1:\tb 1b\n");
void *memcpy(void *d, const void *s, unsigned long n) { u8 *a = d; const u8 *b = s; while (n--) { *a++ = *b++; __asm__ volatile("" ::: "memory"); } return d; }
void *memset(void *d, int c, unsigned long n) { u8 *a = d; while (n--) { *a++ = (u8)c; __asm__ volatile("" ::: "memory"); } return d; }
void bzero(void *d, unsigned long n);
void bzero(void *d, unsigned long n) { memset(d, 0, n); }
#else
i64 sys(int n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f, i64 *x1);
#endif
#define S(n, ...) S_(n, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define S_(n, a, b, c, d, e, f, ...) sys(SYS_##n, (i64)(a), (i64)(b), (i64)(c), (i64)(d), (i64)(e), (i64)(f), 0)

struct event { u32 type, a, down; int32_t x, y; };
struct info { u32 width, height, rowbytes, version; char board[32]; int32_t disk, apfs; u64 disk_bytes; };
struct apfs { int32_t error; char name[60]; };
#define IOC(dir, nr, size) ((dir) | (u32)(size) << 16 | 'R' << 8 | (nr))
#define RECOVERY_INFO IOC(0x40000000u, 1, sizeof(struct info))
#define RECOVERY_WAIT IOC(0x80000000u, 2, 4)
#define RECOVERY_APFS IOC(0x40000000u, 3, sizeof(struct apfs))
struct st { int32_t dev; uint16_t mode, nlink; u64 ino; u32 uid, gid; int32_t rdev; u32 pad; i64 times[8]; i64 size, blocks; int32_t blksize; u32 flags, gen; int32_t spare; i64 q[2]; };
struct fs { u32 bsize; int32_t iosize; u64 blocks, bfree, bavail, files, ffree; int32_t fsid[2]; u32 owner, type, flags, subtype; char fstype[16], on[1024], from[1024]; u32 more[8]; };
struct dirent { u64 ino, seek; uint16_t reclen, namlen; u8 type; char name[]; };
_Static_assert(sizeof(struct st) == 144 && sizeof(struct fs) == 2168, "the kernel's structures");
#define MNT_RDONLY 1
#define O_DIRECTORY 0x100000

/* ---------------------------------------------------------------- text */
static int rec, con;
static struct info in;

static int len(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int same(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

struct str { char s[512]; int n; };
static struct str *put(struct str *o, const char *s) { while (*s && o->n < (int)sizeof(o->s) - 1) o->s[o->n++] = *s++; o->s[o->n] = 0; return o; }
static struct str *num(struct str *o, i64 v)
{
	char b[24];
	int i = sizeof(b) - 1;
	u64 u = v < 0 ? (u64)-v : (u64)v;
	b[i] = 0;
	do b[--i] = (char)('0' + u % 10); while (u /= 10);
	if (v < 0) b[--i] = '-';
	return put(o, b + i);
}
static struct str *gb(struct str *o, u64 bytes) { u64 t = bytes / 100000000; num(o, (i64)(t / 10)); put(o, "."); num(o, (i64)(t % 10)); return put(o, " GB"); }
#define NEW(name) struct str name; name.n = 0; name.s[0] = 0

static void say(const char *s)
{
	NEW(o);
	put(put(put(&o, "RECOVERY: "), s), "\n");
	if (con >= 0) S(write, con, o.s, o.n);
}

/* ---------------------------------------------------------------- drawing: into our picture, then the changed rows to the panel */
#define MAXW 1440
#define MAXH 3216
static u32 pic[MAXW * MAXH];
static int W, H;
#define BG    0xff000000u
#define CARD  0xff24242bu
#define PICK  0xff9fd356u	/* the website's green, with its dark text */
#define DARK  0xff0f1a06u
#define WHITE 0xffffffffu
#define GREY  0xff9a9aa0u
#define GREEN 0xff30d158u
#define RED   0xffff453au

static void show(int y, int h)
{
	if (y < 0) { h += y; y = 0; }
	if (y + h > H) h = H - y;
	if (h <= 0 || rec < 0) return;
	if (in.rowbytes == (u32)W * 4)
		S(pwrite, rec, pic + (u64)y * W, (u64)h * W * 4, (u64)y * in.rowbytes);
	else for (int j = y; j < y + h; j++)
		S(pwrite, rec, pic + (u64)j * W, W * 4, (u64)j * in.rowbytes);
}
static void box(int x, int y, int w, int h, int r, u32 c)
{
	for (int j = 0; j < h; j++) {
		int in_ = 0, k = j < r ? r - j : j >= h - r ? j - (h - r) + 1 : 0;
		while (k && in_ < r && (r - in_) * (r - in_) + k * k > r * r) in_++;
		if (y + j < 0 || y + j >= H) continue;
		for (int i = x + in_; i < x + w - in_; i++)
			if (i >= 0 && i < W) pic[(y + j) * W + i] = c;
	}
}
static void text(int x, int y, int k, const char *s, u32 c)
{
	for (; *s; s++, x += 8 * k) {
		char ch = *s < 0x20 || *s > 0x7e ? '?' : *s;
		if (x + 8 * k > W) return;
		for (int j = 0; j < 16; j++) for (int i = 0; i < 8; i++)
			if (font8x16[ch - 0x20][j] & (0x80 >> i))
				box(x + i * k, y + j * k, k, k, 0, c);
	}
}
static void middle(int y, int k, const char *s, u32 c) { text((W - len(s) * 8 * k) / 2, y, k, s, c); }

/* ---------------------------------------------------------------- keys and fingers */
enum { NOTHING, UP, DOWN, POWER, TAP };
static int tapx, tapy;
static int act(int ms)	/* one thing the person did, within MS */
{
	static struct event q[16];
	static int n, at;
	static u32 held;
	if (at == n) {
		i64 r;
		at = n = 0;
		S(ioctl, rec, RECOVERY_WAIT, &ms);
		r = S(read, rec, q, sizeof(q));
		n = r > 0 ? (int)(r / (i64)sizeof(q[0])) : 0;
	}
	while (at < n) {
		struct event *e = &q[at++];
		if (e->type == 1) {
			if (e->a != 0 || e->down) continue;
			tapx = e->x; tapy = e->y;
			return TAP;
		}
		if (e->type != 0 || e->a > 2) continue;
		u32 was = held;
		held = e->down ? held | 1u << e->a : held & ~(1u << e->a);
		if (e->down && !(was & 1u << e->a)) return e->a == 0 ? POWER : e->a == 1 ? UP : DOWN;
	}
	return NOTHING;
}

/* ---------------------------------------------------------------- pages of text */
#define LINES 6000
#define COLS 120
static char line[LINES][COLS];
static u32 color[LINES];
static int lines, top, z = 3;	/* z: the size of the letters */
static const char *title;

static int cols(void) { int c = (W - 120) / (8 * z); return c < COLS - 1 ? c : COLS - 1; }
static int rows(void) { return (H - 560 - 140) / (18 * z); }
static void page(void)
{
	box(0, 0, W, H, 0, BG);
	middle(180, 5, title, WHITE);
	for (int i = 0; i < rows() && top + i < lines; i++)
		text(60, 320 + i * 18 * z, z, line[top + i], color[top + i]);
	middle(H - 150, 3, "Volume: scroll    Power: back", GREY);
	show(0, H);
}
static void add(const char *s, u32 c)	/* one line or more, broken where they are too long */
{
	int n = 0;
	if (lines == LINES) {
		for (int i = 0; i < LINES - 1000; i++) { memcpy(line[i], line[i + 1000], COLS); color[i] = color[i + 1000]; }
		lines -= 1000;
	}
	color[lines] = c;
	for (; *s && *s != '\n'; s++) {
		if (*s == '\r') continue;
		if (n == cols()) { line[lines][n] = 0; if (++lines == LINES) lines--; n = 0; color[lines] = c; }
		line[lines][n++] = *s == '\t' ? ' ' : *s;
	}
	line[lines++][n] = 0;
}
static void tell(const char *s, u32 c)	/* a result: on the page, at once, and in the log */
{
	say(s);
	add(s, c);
	top = lines > rows() ? lines - rows() : 0;
	page();
}
static void begin(const char *t, int size) { title = t; z = size; lines = top = 0; page(); }
static void look(void)	/* until the person has read it */
{
	for (;;) {
		int a = act(60000), last = lines > rows() ? lines - rows() : 0;
		if (a == TAP) a = tapy < H / 3 ? UP : tapy > H - 260 ? POWER : DOWN;
		if (a == POWER) return;
		if (a == UP) top = top > rows() - 2 ? top - rows() + 2 : 0;
		else if (a == DOWN) top = top + rows() - 2 < last ? top + rows() - 2 : last;
		else continue;
		page();
	}
}

/* ---------------------------------------------------------------- iOS's disk */
static char from[72], version[40];
static int hfs, mounted;
static struct str trouble;
static struct fs disk;

static i64 mount_it(const char *type, u32 mode, int flags)
{
	static u64 a[128];	/* hfs_mount_args and apfs_mount_args both begin with the device's name; the rest: zero is right */
	memset(a, 0, sizeof(a));
	a[0] = (u64)(uintptr_t)from;
	if (same(type, "apfs")) a[2] = mode;	/* mount_mode: 1 a volume by its device, 0 as a root */
	return S(mount, type, "/mnt", flags, a);
}
static void find_version(void)
{
	static char b[4096];
	static const char key[] = "<key>ProductVersion</key>";
	i64 f = S(open, "/mnt/System/Library/CoreServices/SystemVersion.plist", 0), n = f < 0 ? -1 : S(read, f, b, sizeof(b) - 1);
	if (f >= 0) S(close, f);
	version[0] = 0;
	for (i64 i = 0; i + 64 < n; i++) {
		int k = 0, v = 0;
		while (key[k] && b[i + k] == key[k]) k++;
		if (key[k]) continue;
		for (i += k; i < n && !(b[i] == 'g' && b[i + 1] == '>'); i++) ;	/* <string> */
		for (i += 2; i < n && b[i] != '<' && v < (int)sizeof(version) - 1; i++) version[v++] = b[i];
		version[v] = 0;
		return;
	}
}
static void open_disk(void)
{
	i64 e;
	trouble.n = 0;
	if (in.disk) { num(put(&trouble, "iOS's disk does not answer, error "), in.disk); say(trouble.s); return; }
	from[0] = 0;
	NEW(o);
	if (!in.apfs) {
		hfs = 1;
		put(&o, "/dev/ufsroot0");
		memcpy(from, o.s, (u64)o.n + 1);
		e = mount_it("hfs", 0, MNT_RDONLY);
		if (e < 0 && mount_it("hfs", 0, 0) == 0) {	/* iOS stopped without saying goodbye: its journal is carried out first, as at any start */
			S(unmount, "/mnt", 0);
			say("the journal of iOS's disk was carried out");
			e = mount_it("hfs", 0, MNT_RDONLY);
		}
	} else {
		struct apfs a;
		e = S(ioctl, rec, RECOVERY_APFS, &a);
		if (e == 0 && a.error) { put(num(put(put(&trouble, "APFS: "), a.name), a.error), ""); say(trouble.s); return; }
		if (e == 0) {
			put(put(&o, "/dev/"), a.name);
			memcpy(from, o.s, (u64)o.n + 1);
			e = mount_it("apfs", 1, MNT_RDONLY);
			if (e < 0) {
				NEW(w); num(put(&w, "apfs, mode 1: error "), -e); say(w.s);
				e = mount_it("apfs", 0, MNT_RDONLY);
			}
		}
	}
	if (e < 0) { put(num(put(&trouble, "iOS's disk cannot be opened, error "), -e), hfs ? " (HFS+)" : " (APFS)"); say(trouble.s); return; }
	mounted = 1;
	S(statfs64, "/mnt", &disk);
	find_version();
	NEW(w);
	put(put(put(put(&w, "iOS "), version[0] ? version : "?"), " on "), from);
	gb(put(&w, ", "), disk.blocks * disk.bsize); gb(put(&w, ", free "), disk.bavail * disk.bsize);
	say(w.s);
}

/* the checking program that iOS itself brings, looking only; it runs inside iOS's disk */
static int apple_check(void)
{
	static const char *const h[] = { "/System/Library/Filesystems/hfs.fs/fsck_hfs", "/sbin/fsck_hfs", "/System/Library/Filesystems/hfs.fs/Contents/Resources/fsck_hfs" };
	static const char *const a[] = { "/System/Library/Filesystems/apfs.fs/fsck_apfs", "/sbin/fsck_apfs", "/System/Library/Filesystems/apfs.fs/Contents/Resources/fsck_apfs" };
	const char *prog = 0;
	static struct st s;
	for (int i = 0; i < 3 && !prog; i++) {
		NEW(p);
		put(put(&p, "/mnt"), hfs ? h[i] : a[i]);
		if (S(lstat64, p.s, &s) == 0) prog = hfs ? h[i] : a[i];
	}
	if (!prog) { tell("This iOS has no checking program: left out", GREY); return 0; }
	NEW(raw);
	put(put(&raw, "/dev/r"), from + 5);
	i64 e = S(mount, "devfs", "/mnt/dev", 0, 0);
	i64 second = 0, r = sys(SYS_pipe, 0, 0, 0, 0, 0, 0, &second);
	if (r < 0) { tell("no pipe", RED); return 0; }
	i64 child = 0, pid = sys(SYS_fork, 0, 0, 0, 0, 0, 0, &child);
	if (pid >= 0 && child) {
		const char *argv[] = { prog, "-n", "-l", raw.s, 0 }, *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", 0 };
		S(dup2, second, 1); S(dup2, second, 2);
		S(close, r); S(close, second);
		i64 x = S(chroot, "/mnt");
		S(chdir, "/");
		if (x == 0) x = S(execve, prog, argv, envp);
		NEW(w); put(num(put(&w, "not started, error "), -x), "\n");
		S(write, 1, w.s, w.n);
		S(exit, 127);
	}
	S(close, second);
	static char b[1024], l[512];
	int n = 0;
	i64 got;
	while (pid >= 0 && (got = S(read, r, b, sizeof(b))) > 0)
		for (i64 i = 0; i < got; i++) {
			if (b[i] == '\n' || b[i] == '\r' || n == sizeof(l) - 1) {
				l[n] = 0;
				if (n) tell(l, GREY);
				n = 0;
				if (b[i] == '\n' || b[i] == '\r') continue;
			}
			l[n++] = b[i];
		}
	S(close, r);
	int status = 0;
	if (pid >= 0) S(wait4, pid, &status, 0, 0);
	if (e == 0) S(unmount, "/mnt/dev", 0x80000);
	NEW(w);
	if (pid < 0) { num(put(&w, "Not started, error "), -pid); tell(w.s, RED); return 0; }
	if (status & 0x7f) { num(put(&w, "The checking program could not run here (signal "), status & 0x7f); put(&w, ")"); tell(w.s, GREY); return 0; }
	status = status >> 8 & 0xff;
	if (status == 0) { tell("Structure: no fault found", GREEN); return 0; }
	if (status == 127) { tell("Structure: not checked", GREY); return 0; }
	num(put(&w, "Structure: the checking program ended with "), status); tell(w.s, RED);
	return 1;
}

/* every file read once: a place on the flash that cannot be read shows up here */
#define DEEP 48
static u8 buf[1 << 20], ents[DEEP][8192];
static char path[2048];
static u64 did, files, bad, packed, seen[1 << 16];
static int stopped, shown;
static int32_t dev0;

static void bar(void)
{
	u64 used = (disk.blocks - disk.bfree) * disk.bsize;
	int pc = used ? (int)(did * 100 / used) : 0, w = W - 240;
	if (pc > 100) pc = 100;
	if (pc == shown) return;
	shown = pc;
	box(120, H - 420, w, 24, 12, CARD);
	if (pc > 1) box(120, H - 420, w * pc / 100, 24, pc > 2 ? 12 : 0, PICK);
	NEW(o); put(num(&o, pc), " %   Power: stop");
	box(0, H - 370, W, 48, 0, BG);
	middle(H - 370, 3, o.s, GREY);
	show(H - 420, 100);
}
static void unreadable(i64 e)
{
	if (++bad > 40) return;
	NEW(o); num(put(&o, "cannot be read, error "), -e); put(put(&o, ": "), path + 4);
	tell(o.s, RED);
	shown = -1;
}
/* a file iOS stored compressed (decmpfs): this kernel has no program to unpack those and says EINVAL. Not a fault of the disk */
static int is_packed(const struct st *s, i64 e) { return e == -22 && s->flags & 0x20; }
static void walk(int n, int depth)
{
	i64 d = S(open, path, O_DIRECTORY), base = 0, got;
	if (d < 0) { unreadable(d); return; }
	while (!stopped && (got = S(getdirentries64, d, ents[depth], sizeof(ents[0]), &base)) > 0)
		for (i64 at = 0; at < got && !stopped; ) {
			struct dirent *e = (struct dirent *)(void *)(ents[depth] + at);
			struct st s;
			int m = n;
			i64 r;
			if (e->reclen == 0) break;
			at += e->reclen;
			if (e->ino == 0 || same(e->name, ".") || same(e->name, "..") || n + e->namlen + 2 > (int)sizeof(path)) continue;
			path[m++] = '/';
			memcpy(path + m, e->name, e->namlen);
			m += e->namlen;
			path[m] = 0;
			if ((r = S(lstat64, path, &s)) < 0) unreadable(r);
			else if (s.dev != dev0) ;			/* something else is mounted there */
			else if ((s.mode & 0170000) == 0040000) { if (depth + 1 < DEEP) walk(m, depth + 1); }
			else if ((s.mode & 0170000) == 0100000) {
				u64 *k = &seen[(s.ino * 0x9e3779b97f4a7c15ull) >> 48];
				if (s.nlink > 1 && *k == s.ino) goto next;	/* another name of a file already read */
				if (s.nlink > 1) *k = s.ino;
				i64 f = S(open, path, 0x20000000);		/* O_NOFOLLOW_ANY: not through a link */
				if (f < 0) f = S(open, path, 0);
				if (f < 0) { if (is_packed(&s, f)) packed++; else unreadable(f); goto next; }
				S(fcntl, f, 48, 1);				/* F_NOCACHE: from the flash */
				while (!stopped && (r = S(read, f, buf, sizeof(buf))) > 0) {
					did += (u64)r;
					bar();
					if (act(0) == POWER) stopped = 1;
				}
				if (r < 0 && is_packed(&s, r)) packed++;
				else if (r < 0 && !stopped) unreadable(r);
				S(close, f);
				files++;
			}
next:
			path[n] = 0;
		}
	S(close, d);
}
static void check(void)
{
	begin("Check the iOS disk", 3);
	if (!mounted) { tell(trouble.s, RED); look(); return; }
	NEW(o);
	put(put(put(put(&o, "iOS "), version[0] ? version : "?"), ", "), hfs ? "HFS+" : "APFS"); gb(put(&o, ", "), disk.blocks * disk.bsize); gb(put(&o, ", free "), disk.bavail * disk.bsize);
	tell(o.s, WHITE);
	tell("", WHITE);
	tell("1. The structure, with iOS's own checking program", WHITE);
	int faults = apple_check();
	tell("", WHITE);
	tell("2. Every file is read once", WHITE);
	static struct st s;
	S(lstat64, "/mnt", &s);
	dev0 = s.dev;
	did = files = bad = packed = 0;
	stopped = 0; shown = -1;
	memset(seen, 0, sizeof(seen));
	memcpy(path, "/mnt", 5);
	walk(4, 0);
	NEW(w);
	num(&w, (i64)files); gb(put(&w, " files, "), did); num(put(&w, " read, "), (i64)bad); put(&w, stopped ? " cannot be read (stopped)" : " cannot be read");
	tell(w.s, bad ? RED : GREEN);
	if (packed) { NEW(k); put(num(&k, (i64)packed), " stored compressed by iOS: left out, not a fault"); tell(k.s, GREY); }
	tell("", WHITE);
	tell(bad || faults ? "There are faults: see above." : stopped ? "Stopped." : "The disk is fine.", bad || faults ? RED : WHITE);
	look();
}

/* ---------------------------------------------------------------- what iOS said last */
static char prev[262144 + 16];
static void last_log(void)
{
	u64 n = sizeof(prev) - 1;
	begin("Before this start", 2);
	i64 e = S(sysctlbyname, "kern.sweet_log_prev", 19, prev, &n, 0, 0);
	if (e < 0) { NEW(o); num(put(&o, "no log, error "), -e); tell(o.s, RED); look(); return; }
	prev[n] = 0;
	for (char *p = prev; *p; ) {
		char *q = p;
		while (*q && *q != '\n') q++;
		char was = *q;
		*q = 0;
		int hot = 0;
		for (char *c = p; *c; c++) if ((c[0] == 'p' && c[1] == 'a' && c[2] == 'n' && c[3] == 'i' && c[4] == 'c')) hot = 1;
		add(p, hot ? RED : GREY);
		if (!was) break;
		p = q + 1;
	}
	top = lines > rows() ? lines - rows() : 0;
	page();
	look();
}

static void leave(int how, const char *w)
{
	box(0, 0, W, H, 0, BG);
	middle(H / 2 - 40, 5, w, WHITE);
	show(0, H);
	say(w);
	if (mounted) S(unmount, "/mnt", 0);
	S(sync);
	i64 e = S(reboot, how, 0);
	NEW(o); num(put(&o, "that did not work, error "), -e);
	begin("Relish Recovery", 3); tell(o.s, RED); look();
	mounted = 0; open_disk();
}

/* ---------------------------------------------------------------- an update of iOS (relish-userland/ios/osupdate made everything ready while iOS ran)
 * Only names change here. For the change number n: the new file waits as new/n, the old one goes to old/n. So what is left to do can always be read off the
 * disk, and a phone that stops in the middle goes on (or back) at the next start. */
#define UPD "/mnt/private/var/relish-update"
static char plan[64 << 20];
static char state[32];
static u64 plan_len;

static i64 slurp(const char *p, char *b, u64 room)
{
	i64 f = S(open, p, 0), n = 0, r;
	if (f < 0) return f;
	while ((u64)n < room - 1 && (r = S(read, f, b + n, room - 1 - (u64)n)) > 0) n += r;
	S(close, f);
	b[n] = 0;
	return n;
}
static void find_state(void)
{
	state[0] = 0;
	if (!mounted || slurp(UPD "/state", state, sizeof(state)) <= 0) return;
	for (char *p = state; *p; p++) if (*p == '\n') *p = 0;
	NEW(o); put(put(&o, "an update is there: "), state); say(o.s);
}
static i64 set_state(const char *w)
{
	i64 f = S(open, UPD "/state.new", 0x601, 0600), e;
	NEW(o); put(put(&o, w), "\n");
	if (f < 0) return f;
	e = S(write, f, o.s, o.n);
	if (e == o.n) e = S(fcntl, f, 51, 0);			/* F_FULLFSYNC */
	S(close, f);
	if (e >= 0) e = S(rename, UPD "/state.new", UPD "/state");
	S(sync);
	if (e >= 0) memcpy(state, o.s, (u64)o.n), state[o.n - 1] = 0;
	say(o.s);
	return e;
}
/* the next start comes here again by itself, until the update is whole */
static void come_back(int v) { S(sysctlbyname, "kern.sweet_next_start", 21, 0, 0, &v, 4); }

static i64 again(int flags)	/* iOS's disk once more, to write (0) or to read */
{
	i64 e = S(unmount, "/mnt", 0);
	if (e < 0) return e;
	mounted = 0;
	e = hfs ? mount_it("hfs", 0, flags) : mount_it("apfs", 1, flags);
	if (e < 0 && !hfs) e = mount_it("apfs", 0, flags);
	mounted = e >= 0;
	return e;
}
struct change { char kind; u32 n, mode, uid, gid; char *path; };
static u32 number(char **p, u32 base) { u32 v = 0; while (**p == ' ') (*p)++; while (**p >= '0' && **p < '0' + (char)base) v = v * base + (u32)(*(*p)++ - '0'); return v; }
static int there(const char *p) { static struct st s; return S(lstat64, p, &s) == 0; }

/* the line at *at of the plan; it stays as it was */
static int change_at(u64 at, struct change *c)
{
	char *p = plan + at, *t = p;
	while (*t && *t != '\t' && *t != '\n') t++;
	c->kind = *p++;
	c->path = t + 1;
	c->n = c->mode = c->uid = c->gid = 0;
	if (*t != '\t') return 0;
	if (c->kind == 'D') { c->mode = number(&p, 8); c->uid = number(&p, 10); c->gid = number(&p, 10); }
	else c->n = number(&p, 10);
	return 1;
}
static char full[2200], fresh[80], old[80];
static void names_of(struct change *c)
{
	int n = 5;
	memcpy(full, "/mnt/", 5);
	for (char *p = c->path; *p && *p != '\t' && *p != '\n' && n < (int)sizeof(full) - 1; ) full[n++] = *p++;
	full[n] = 0;
	NEW(a); num(put(&a, UPD "/new/"), c->n); memcpy(fresh, a.s, (u64)a.n + 1);
	NEW(b); num(put(&b, UPD "/old/"), c->n); memcpy(old, b.s, (u64)b.n + 1);
}
static i64 forth(struct change *c)
{
	i64 e = 0;
	if (c->kind == 'D') {
		e = S(mkdir, full, c->mode);
		if (e == -17) return 0;
		if (e == 0) e = S(chown, full, c->uid, c->gid);
		if (e == 0) e = S(chmod, full, c->mode);
		return e;
	}
	if (c->kind == 'R') return !there(old) && there(full) ? S(rename, full, old) : 0;
	if (!there(fresh)) return there(full) ? 0 : -2;		/* done before */
	if (!there(old) && there(full)) e = S(rename, full, old);
	return e < 0 ? e : S(rename, fresh, full);
}
static i64 back(struct change *c)
{
	i64 e = 0;
	if (c->kind == 'D') { S(rmdir, full); return 0; }	/* goes only if it is empty, as it was made */
	if (c->kind != 'R' && !there(fresh) && there(full)) e = S(rename, full, fresh);
	return e >= 0 && there(old) ? S(rename, old, full) : e;
}
static i64 go(int undo, u64 count)	/* every change, in the plan's order or from its end */
{
	u64 at = undo ? plan_len : 0, done = 0;
	i64 e = 0;
	shown = -1;
	for (;;) {
		struct change c;
		if (undo) {
			if (at == 0) break;
			for (at--; at > 0 && plan[at - 1] != '\n'; at--) ;
		} else if (at >= plan_len) break;
		if (change_at(at, &c)) {
			names_of(&c);
			e = undo ? back(&c) : forth(&c);
			if (e < 0) {
				NEW(o); num(put(&o, undo ? "cannot be put back, error " : "cannot be changed, error "), -e); put(put(&o, ": "), full + 4);
				tell(o.s, RED);
				if (!undo) return e;
				bad++;
			}
			done++;
			int pc = count ? (int)(done * 100 / count) : 100;
			if (pc != shown) {
				shown = pc;
				box(120, H - 420, W - 240, 24, 12, CARD);
				if (pc > 2) box(120, H - 420, (W - 240) * pc / 100, 24, 12, PICK);
				show(H - 420, 24);
			}
		}
		if (!undo) { while (at < plan_len && plan[at] != '\n') at++; at++; }
	}
	return undo && bad ? -5 : 0;
}
static i64 read_plan(u64 *count)
{
	i64 n = slurp(UPD "/plan", plan, sizeof(plan));
	*count = 0;
	if (n <= 0) return n < 0 ? n : -22;
	if (n >= (i64)sizeof(plan) - 1) return -27;
	/* the last line: END count */
	i64 at = n - 1;
	while (at > 0 && plan[at - 1] != '\n') at--;
	if (plan[at] != 'E' || plan[at + 1] != 'N' || plan[at + 2] != 'D') return -22;
	char *p = plan + at + 3;
	*count = number(&p, 10);
	plan_len = (u64)at;
	u64 lines_ = 0;
	for (u64 i = 0; i < plan_len; i++) lines_ += plan[i] == '\n';
	return lines_ == *count && *count ? 0 : -22;
}
static void update(int undo)
{
	u64 count;
	begin(undo ? "Undo the update" : "Update iOS", 3);
	bad = 0;
	tell("Leave the phone on its charger. If it stops, it goes on by itself at the next start.", WHITE);
	i64 e = read_plan(&count);
	NEW(o);
	if (e < 0) { num(put(&o, "The plan cannot be read, error "), -e); tell(o.s, RED); look(); return; }
	if (!undo && same(state, "ready"))		/* nothing is touched unless every new file is here */
		for (u64 at = 0; at < plan_len; at++) {
			struct change c;
			if (change_at(at, &c) && c.kind != 'D' && c.kind != 'R') {
				names_of(&c);
				if (!there(fresh)) { put(put(&o, "Not everything is here: "), full + 4); tell(o.s, RED); tell("Nothing was changed.", WHITE); look(); return; }
			}
			while (at < plan_len && plan[at] != '\n') at++;
		}
	if ((e = again(0)) < 0) { num(put(&o, "iOS's disk cannot be written, error "), -e); tell(o.s, RED); if (!mounted) open_disk(); look(); return; }
	num(&o, (i64)count); put(&o, " changes"); tell(o.s, GREY);
	come_back(1);
	if ((e = set_state(undo ? "undoing" : "applying")) >= 0) e = go(undo, count);
	else tell("The disk cannot be written.", RED);
	if (e < 0 && !undo && same(state, "applying")) {
		tell("Everything goes back as it was.", WHITE);
		set_state("undoing");
		undo = 1;
		e = go(1, count) < 0 ? -5 : -1;
	}
	S(sync);
	if (same(state, "undoing") && e != -5) set_state("ready");
	else if (same(state, "applying")) set_state("done");
	if (same(state, "ready") || same(state, "done")) come_back(0);
	e = again(MNT_RDONLY);
	if (e < 0) open_disk();
	find_version();
	NEW(w);
	if (same(state, "done")) { put(put(put(&w, "iOS "), version), " is in place. Your apps and data were not touched."); tell(w.s, GREEN); tell("Go back and choose Restart.", WHITE); }
	else if (same(state, "ready")) { put(put(put(&w, "iOS "), version), " is as it was."); tell(w.s, undo ? GREEN : WHITE); }
	else tell("This is not finished: choose it again.", RED);
	look();
}

/* ---------------------------------------------------------------- the first page */
enum { CHECK, LOG, RESTART, OFF, UPDATE, UNDO, YES, NO };
static const char *item(int i)
{
	static const char *const t[] = { "Check the iOS disk", "Log before this start", "Restart", "Power off", 0, 0, "Yes", "No" };
	if (i == UPDATE) return same(state, "applying") ? "Finish the update" : "Update iOS";
	if (i == UNDO) return same(state, "undoing") ? "Finish undoing" : "Undo the update";
	return t[i];
}
static int menu[6], items;
static const char *question, *detail;
static void choices(void)
{
	items = 0;
	question = detail = 0;
	if (same(state, "ready") || same(state, "applying")) menu[items++] = UPDATE;
	for (int i = CHECK; i <= OFF; i++) menu[items++] = i;
	if (same(state, "done") || same(state, "applying") || same(state, "undoing")) menu[items++] = UNDO;
}
#define BY (H * 5 / 12 - (items > 4 ? (items - 4) * 60 : 0))
#define BH 190
#define GAP 50
static void first(int sel)
{
	box(0, 0, W, H, 0, BG);
	middle(360, 8, "Relish Recovery", WHITE);
	middle(520, 3, same(in.board, "hotdogg") ? "OnePlus 7T Pro 5G McLaren" : same(in.board, "hotdog") ? "OnePlus 7T Pro" : "OnePlus 7 Pro", GREY);
	NEW(o); NEW(p);
	if (question) { put(&o, question); put(&p, detail); }
	else if (mounted) {
		put(put(put(put(&o, "iOS "), version[0] ? version : "(version unknown)"), " on "), hfs ? "HFS+" : "APFS");
		gb(put(gb(&p, disk.bavail * disk.bsize), " free of "), disk.blocks * disk.bsize);
	} else put(&o, trouble.s);
	middle(760, mounted ? 5 : 2, o.s, mounted ? WHITE : RED);
	middle(870, 3, p.s, GREY);
	for (int i = 0; i < items; i++) {
		int y = BY + i * (BH + GAP);
		box(120, y, W - 240, BH, 48, i == sel ? PICK : CARD);
		middle(y + (BH - 64) / 2, 4, item(menu[i]), i == sel ? DARK : WHITE);
	}
	middle(H - 300, 3, "Touch, or volume and power keys", GREY);
	middle(H - 230, 2, "The check only reads", GREY);
	show(0, H);
}
static int choose(int sel)
{
	for (first(sel);;) {
		int a = act(60000);
		if (a == UP || a == DOWN) { sel = (sel + (a == UP ? items - 1 : 1)) % items; first(sel); }
		else if (a == POWER) return menu[sel];
		else if (a == TAP && tapx >= 120 && tapx < W - 120 && tapy >= BY && (tapy - BY) % (BH + GAP) < BH && (tapy - BY) / (BH + GAP) < items) {
			sel = (tapy - BY) / (BH + GAP);
			first(sel);
			return menu[sel];
		}
	}
}
static int sure(const char *q, const char *d)
{
	question = q; detail = d;
	menu[0] = NO; menu[1] = YES; items = 2;
	return choose(0) == YES;
}

void recovery_main(void);
void recovery_main(void)
{
	con = (int)S(open, "/dev/console", 1);
	rec = (int)S(open, "/dev/recovery", 2);
	i64 e = S(ioctl, rec, RECOVERY_INFO, &in);
	say("started");
	if (rec < 0 || e < 0 || in.width > MAXW || in.height > MAXH || in.width < 720 || in.height < 1400) {
		say("no panel to draw on");
		for (;;) S(wait4, -1, 0, 0, 0);
	}
	W = (int)in.width; H = (int)in.height;
	box(0, 0, W, H, 0, BG);
	middle(360, 8, "Relish Recovery", WHITE);
	middle(760, 3, "looking for iOS...", GREY);
	show(0, H);
	open_disk();
	find_state();
	if (same(state, "applying")) update(0);		/* it was cut off: no question, iOS cannot start like this */
	else if (same(state, "undoing")) update(1);
	for (;;) {
		choices();
		int c = choose(same(state, "done") ? RESTART : 0);
		say(item(c));
		if (c == CHECK) check();
		else if (c == LOG) last_log();
		else if (c == UPDATE) { if (same(state, "applying") || sure("Update iOS now?", "Apps and data stay")) update(0); }
		else if (c == UNDO) { if (same(state, "undoing") || sure("Undo the update?", "Apps and data stay")) update(1); }
		else leave(c == RESTART ? 0 : 8, c == RESTART ? "Restarting" : "Turning off");
	}
}
