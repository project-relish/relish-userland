/*
 * relish-osupdate: the part of an iOS update that runs in iOS itself, as root. Another iOS's files are put ready beside the running one, checked; nothing in
 * use is touched. The change itself is made by Relish Recovery (relish-userland/recovery), which only renames: new file in, old file kept in old/.
 * The computer's part: ProjectRelish/scripts/ios/ios-update.py.
 *
 *   list      every file outside /private/var: kind mode uid gid size inode links sha256 <tab> path [<tab> link target]
 *   begin     the plan from stdin; prints the numbers of the files it still needs (a broken-off transfer goes on where it was)
 *   receive   the files from stdin: u32 number, u64 size, bytes; ends with number 0xffffffff. Each is checked against the plan's sha256
 *   ready     everything is here: makes the links, and recovery may start
 *   status    none, receiving, ready, applying, done
 *   finish    after an update that works: the old files go
 *   cancel    before an update: the waiting files go
 *
 * The plan, a line each, paths without the first /:
 *   F n mode uid gid mtime size sha256 <tab> path    a file (sent)          H n m <tab> path              another name of file m
 *   S n <tab> path <tab> target                      a symbolic link        R n <tab> path                goes away
 *   D mode uid gid <tab> path                        a folder that is new   END count
 * MIT.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#define CC_SHA256_CTX SHA256_CTX
#define CC_SHA256_Init SHA256_Init
#define CC_SHA256_Update SHA256_Update
#define CC_SHA256_Final SHA256_Final
#define F_FULLFSYNC F_GETFD
#endif
#ifndef ROOT
#define ROOT ""
#endif
#define U ROOT "/private/var/relish-update"
#define PIECE (1 << 20)

static unsigned char buf[PIECE];

static void __attribute__((noreturn))
die(const char *what, const char *name)
{
	fprintf(stderr, "relish-osupdate: %s%s%s%s%s\n", what, name ? " " : "", name ? name : "", errno ? ": " : "", errno ? strerror(errno) : "");
	exit(1);
}

static void
hex(const unsigned char *d, char *o)
{
	for (int i = 0; i < 32; i++)
		snprintf(o + 2 * i, 3, "%02x", d[i]);
}

/* ---- list ---- */
static struct { uint64_t ino; char h[65]; } *known;	/* files with several names are read once */
#define KNOWN (1u << 17)
static dev_t disk;
static unsigned long seen;

static const char *
hashed(const char *p, const struct stat *st, char *o)
{
	uint32_t at = 0;
	if (st->st_nlink > 1) {
		at = (uint32_t)((uint64_t)st->st_ino * 0x9e3779b97f4a7c15ull >> 47) % KNOWN;
		for (int i = 0; i < 64 && known[at].ino && known[at].ino != st->st_ino; i++)
			at = (at + 1) % KNOWN;
		if (known[at].ino == st->st_ino)
			return known[at].h;
	}
	int f = open(p, O_RDONLY | O_NOFOLLOW);
	ssize_t n = -1;
	CC_SHA256_CTX c;
	unsigned char d[32];
	CC_SHA256_Init(&c);
	if (f >= 0) {
		while ((n = read(f, buf, sizeof(buf))) > 0)
			CC_SHA256_Update(&c, buf, (uint32_t)n);
		close(f);
	}
	if (n < 0)
		return "!";			/* cannot be read (or stored compressed) */
	CC_SHA256_Final(d, &c);
	hex(d, o);
	if (st->st_nlink > 1 && !known[at].ino) {
		known[at].ino = st->st_ino;
		memcpy(known[at].h, o, 65);
	}
	return o;
}

static void
list(char *p, size_t n)
{
	DIR *d = opendir(n ? p : "/");
	if (!d)
		die("cannot look into", n ? p : "/");	/* a list with a hole would read as files that were taken away */
	for (struct dirent *e; (errno = 0, e = readdir(d)); ) {
		struct stat st;
		char h[65], to[1100];
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || n + strlen(e->d_name) + 2 > 4096 || strpbrk(e->d_name, "\t\n"))
			continue;
		size_t m = n + (size_t)snprintf(p + n, 4096 - n, "/%s", e->d_name);
		const char *path = p + strlen(ROOT) + 1;
		if (lstat(p, &st) || st.st_dev != disk || !strcmp(path, "private/var") || !strcmp(path, "dev"))
			;
		else if (S_ISDIR(st.st_mode)) {
			printf("d %o %u %u 0 %llu %u -\t%s\n", st.st_mode & 07777, st.st_uid, st.st_gid, (unsigned long long)st.st_ino, (unsigned)st.st_nlink, path);
			list(p, m);
		} else if (S_ISLNK(st.st_mode)) {
			ssize_t k = readlink(p, to, sizeof(to) - 1);
			to[k < 0 ? 0 : k] = 0;
			printf("l %o %u %u 0 %llu %u -\t%s\t%s\n", st.st_mode & 07777, st.st_uid, st.st_gid, (unsigned long long)st.st_ino, (unsigned)st.st_nlink, path, to);
		} else if (S_ISREG(st.st_mode)) {
			printf("f %o %u %u %lld %llu %u %s\t%s\n", st.st_mode & 07777, st.st_uid, st.st_gid, (long long)st.st_size, (unsigned long long)st.st_ino,
			    (unsigned)st.st_nlink, hashed(p, &st, h), path);
			if (++seen % 20000 == 0)
				fprintf(stderr, "%lu files\n", seen);
		}
		p[n] = 0;
	}
	if (errno)
		die("cannot read the folder", p);
	closedir(d);
}

/* ---- the waiting folder ---- */
static char state_now[32];

static const char *
state(void)
{
	FILE *f = fopen(U "/state", "r");
	if (!f)
		return "none";
	if (!fgets(state_now, sizeof(state_now), f))
		state_now[0] = 0;
	fclose(f);
	state_now[strcspn(state_now, "\n")] = 0;
	return state_now[0] ? state_now : "receiving";
}

static void
put_file(const char *name, const char *data, size_t n)
{
	char t[256];
	snprintf(t, sizeof(t), "%s.new", name);
	int f = open(t, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (f < 0)
		die("cannot write", t);
	for (size_t at = 0; at < n; ) {
		ssize_t k = write(f, data + at, n - at);
		if (k <= 0)
			die("cannot write", t);
		at += (size_t)k;
	}
	if (fcntl(f, F_FULLFSYNC) < 0)
		fsync(f);
	if (close(f) || rename(t, name))
		die("cannot write", name);
}

static void
set_state(const char *s)
{
	char l[40];
	put_file(U "/state", l, (size_t)snprintf(l, sizeof(l), "%s\n", s));
}

static void
wipe(char *p, size_t n)
{
	struct stat st;
	if (lstat(p, &st))
		return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(p);
		for (struct dirent *e; d && (e = readdir(d)); )
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && n + strlen(e->d_name) + 2 < 4096) {
				wipe(p, n + (size_t)snprintf(p + n, 4096 - n, "/%s", e->d_name));
				p[n] = 0;
				rewinddir(d);
			}
		if (d)
			closedir(d);
		if (rmdir(p))
			die("cannot remove", p);
	} else if (unlink(p))
		die("cannot remove", p);
}

static void
wipe_all(const char *what)
{
	char p[4200];
	snprintf(p, sizeof(p), "%s", what);
	wipe(p, strlen(p));
}

struct op { char kind; unsigned n, m, mode, uid, gid; long long mtime, size; char hash[65]; char *path, *to; };
static struct op *op, **by;		/* by[n]: the op with that number */
static size_t ops, top;

static char *
slurp(FILE *f, size_t *n)
{
	size_t cap = 1 << 20, at = 0, k;
	char *b = malloc(cap);
	while (b && (k = fread(b + at, 1, cap - at - 1, f)) > 0)
		if ((at += k) + 1 == cap)
			b = realloc(b, cap *= 2);
	if (!b)
		die("no memory", NULL);
	b[at] = 0;
	*n = at;
	return b;
}

static void
parse(char *b)
{
	size_t lines = 0, whole = 0;
	for (char *p = b; *p; p++)
		lines += *p == '\n';
	op = calloc(lines + 1, sizeof(*op));
	by = calloc(lines + 1, sizeof(*by));
	if (!op || !by)
		die("no memory", NULL);
	for (char *l = b, *next; *l; l = next) {
		struct op *o = &op[ops];
		next = l + strcspn(l, "\n");
		if (*next)
			*next++ = 0;
		o->path = strchr(l, '\t');
		if (!strncmp(l, "END ", 4)) {
			whole = strtoul(l + 4, NULL, 10);
			if (*next || whole != ops)
				break;
			return;
		}
		if (!o->path)
			break;
		*o->path++ = 0;
		if ((o->to = strchr(o->path, '\t')))
			*o->to++ = 0;
		o->kind = *l;
		int ok = 0;
		switch (*l) {
		case 'F': ok = sscanf(l, "F %u %o %u %u %lld %lld %64s", &o->n, &o->mode, &o->uid, &o->gid, &o->mtime, &o->size, o->hash) == 7; break;
		case 'H': ok = sscanf(l, "H %u %u", &o->n, &o->m) == 2; break;
		case 'S': ok = sscanf(l, "S %u", &o->n) == 1 && o->to; break;
		case 'R': ok = sscanf(l, "R %u", &o->n) == 1; break;
		case 'D': ok = sscanf(l, "D %o %u %u", &o->mode, &o->uid, &o->gid) == 3; break;
		}
		/* never outside the system, whatever the plan says */
		if (!ok || !o->path[0] || o->path[0] == '/' || !strncmp(o->path, "private/var/", 12) || !strcmp(o->path, "private/var") || !strcmp(o->path, "private") ||
		    strstr(o->path, "../") || strstr(o->path, "//"))
			die("a line of the plan is wrong:", l);
		if (*l != 'D') {
			if (o->n > lines || by[o->n])
				die("a number of the plan is wrong:", l);
			by[o->n] = o;
			if (o->n >= top)
				top = o->n + 1;
		}
		ops++;
	}
	errno = 0;
	die("the plan is not whole", NULL);
}

static void
load(void)
{
	size_t n;
	FILE *f = fopen(U "/plan", "r");
	if (!f)
		die("no plan", NULL);
	char *b = slurp(f, &n);
	fclose(f);
	parse(b);
}

static int
waiting(const struct op *o, char *p, size_t n)
{
	struct stat st;
	snprintf(p, n, U "/new/%u", o->n);
	return !lstat(p, &st) && S_ISREG(st.st_mode) && st.st_size == o->size;
}

static void
begin(void)
{
	size_t n, on = 0;
	char *b = slurp(stdin, &n), *copy = malloc(n + 1), *old = NULL, p[256];
	const char *s = state();
	if (strcmp(s, "none") && strcmp(s, "receiving") && strcmp(s, "ready")) {
		errno = 0;
		die("an update is not finished yet:", s);
	}
	memcpy(copy, b, n + 1);
	parse(copy);
	FILE *f = fopen(U "/plan", "r");
	if (f) {
		old = slurp(f, &on);
		fclose(f);
	}
	if (!old || on != n || memcmp(old, b, n)) {
		wipe_all(U);
		if (mkdir(U, 0700) || mkdir(U "/new", 0700) || mkdir(U "/old", 0700))
			die("cannot make", U);
		put_file(U "/plan", b, n);
	}
	set_state("receiving");
	for (size_t i = 0; i < ops; i++)
		if (op[i].kind == 'F' && !waiting(&op[i], p, sizeof(p)))
			printf("%u\n", op[i].n);
}

static void
whole(void *to, size_t n)
{
	if (fread(to, 1, n, stdin) != n) {
		errno = 0;
		die("the transfer broke off; the files that are here stay: run it again", NULL);
	}
}

static void
receive(void)
{
	unsigned long count = 0;
	uint64_t bytes = 0, said = 0;
	load();
	if (strcmp(state(), "receiving"))
		die("begin first", NULL);
	for (;;) {
		uint32_t n;
		uint64_t size;
		char p[256], t[256], h[65];
		unsigned char d[32];
		CC_SHA256_CTX c;
		whole(&n, 4);
		if (n == 0xffffffffu)
			break;
		whole(&size, 8);
		errno = 0;
		if (n >= top || !by[n] || by[n]->kind != 'F' || (uint64_t)by[n]->size != size)
			die("a file that is not in the plan", NULL);
		struct op *o = by[n];
		snprintf(t, sizeof(t), U "/part");
		unlink(t);
		int f = open(t, O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (f < 0)
			die("cannot write", t);
		CC_SHA256_Init(&c);
		for (uint64_t left = size; left; ) {
			size_t k = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
			whole(buf, k);
			CC_SHA256_Update(&c, buf, (uint32_t)k);
			if (write(f, buf, k) != (ssize_t)k)
				die("cannot write (is the phone full?)", o->path);
			left -= k;
			bytes += k;
		}
		CC_SHA256_Final(d, &c);
		hex(d, h);
		errno = 0;
		if (strcmp(h, o->hash))
			die("did not arrive right:", o->path);
		struct timeval tv[2] = { { (time_t)o->mtime, 0 }, { (time_t)o->mtime, 0 } };
		if (fchown(f, o->uid, o->gid) || fchmod(f, (mode_t)o->mode) || futimes(f, tv) || close(f))
			die("cannot set the owner of", o->path);
		waiting(o, p, sizeof(p));
		if (rename(t, p))
			die("cannot put in place", p);
		count++;
		if (bytes - said >= 200u << 20) {
			said = bytes;
			fprintf(stderr, "  %llu MB, %lu files\n", (unsigned long long)(bytes >> 20), count);
		}
	}
	fprintf(stderr, "  %llu MB, %lu files: all right\n", (unsigned long long)(bytes >> 20), count);
}

static void
ready(void)
{
	char p[256], q[256];
	load();
	if (strcmp(state(), "receiving"))
		die("begin first", NULL);
	for (size_t i = 0; i < ops; i++)
		if (op[i].kind == 'F' && !waiting(&op[i], p, sizeof(p)))
			die("still missing:", op[i].path);
	for (size_t i = 0; i < ops; i++) {
		struct op *o = &op[i];
		if (o->kind != 'H' && o->kind != 'S')
			continue;
		snprintf(p, sizeof(p), U "/new/%u", o->n);
		unlink(p);
		if (o->kind == 'S') {
			if (symlink(o->to, p))
				die("cannot make the link", o->path);
			(void)!lchown(p, 0, 0);
			continue;
		}
		if (o->m >= top || !by[o->m] || by[o->m]->kind != 'F')
			die("a link to nothing:", o->path);
		snprintf(q, sizeof(q), U "/new/%u", o->m);
		if (link(q, p))
			die("cannot link", o->path);
	}
	sync();
	set_state("ready");
	printf("ready: %zu changes\n", ops);
}

int
main(int argc, char **argv)
{
	const char *w = argc == 2 ? argv[1] : "";
	umask(022);
	if (!strcmp(w, "list")) {
		char p[4096] = ROOT;
		struct stat st;
		known = calloc(KNOWN, sizeof(*known));
		if (!known || lstat(ROOT "/", &st))
			die("no root", NULL);
		disk = st.st_dev;
		list(p, strlen(p));
		printf("END\n");
	} else if (!strcmp(w, "begin")) begin();
	else if (!strcmp(w, "receive")) receive();
	else if (!strcmp(w, "ready")) ready();
	else if (!strcmp(w, "status")) puts(state());
	else if (!strcmp(w, "finish") || !strcmp(w, "cancel")) {
		const char *s = state();
		errno = 0;
		if (*w == 'f' ? strcmp(s, "done") && strcmp(s, "finished") : strcmp(s, "receiving") && strcmp(s, "ready"))
			die("not now, the update is:", s);
		set_state(*w == 'f' ? "finished" : "receiving");
		wipe_all(U);
		puts("ok");
	} else {
		fprintf(stderr, "relish-osupdate list | begin | receive | ready | status | finish | cancel\n");
		return 2;
	}
	return fflush(stdout) || ferror(stdout) ? 1 : 0;
}
