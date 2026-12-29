/*
 * relish-clean: keeps logs from filling the disk (at about 110 MB free iOS gets into a loop of resprings: SpringBoard cannot make its picture cache).
 * As root, for relish-settingsd (relish-settingsd.c), which runs "auto" at the start and every hour, and for the Relish app's "Clean up":
 *   relish-clean status     free space and what the logs take, "KEY=BYTES" lines
 *   relish-clean now        clean, and leave less than "auto" does
 *   relish-clean auto       clean what is over its limit, more when little is free; then warn (once a day)
 *   relish-clean notice     show the warning, to see that it works
 * Only these are ever touched, by a fixed list, never through a symbolic link, never anything else:
 *   iOS's log store     the oldest .tracev3 files, down to a total; none that is open, none of the last hour, never a folder's newest
 *   crash reports       .ips and their kin older than 7 days
 *   our own logs        /var/local/ANY.log and ANY.out and a few by name, over 8 MB: emptied in place, the last 512 KB kept in NAME.old. Only when
 *                       every process that writes to it appends (then it goes on at the start of the emptied file); else it is left alone
 * MIT.
 */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "openfiles.h"

#ifndef ROOT
#define ROOT ""
#endif
#ifndef MB
#define MB (1024LL * 1024)
#endif
#define LOW (1536 * MB)			/* the warning: days before it is full, at 0.1 to 0.3 GB a day */
#define VERY_LOW (500 * MB)
#define STORE (400 * MB)		/* iOS's log store: some days */
#define STORE_LESS (120 * MB)
#define CRASH_DAYS 7
#define OURS_MOST (8 * MB)
#ifndef OURS_KEPT
#define OURS_KEPT (512 * 1024)
#endif
#define LOCK ROOT "/private/var/local/relish-clean.lock"
#define WARNED ROOT "/private/var/local/relish-clean.warned"

static const char *const store[] = { "db/diagnostics/Persist", "db/diagnostics/Special", "db/diagnostics/Signpost", "db/diagnostics/HighVolume" };
static const char *const crash[] = { "mobile/Library/Logs/CrashReporter", "mobile/Library/Logs/CrashReporter/Retired", "root/Library/Logs/CrashReporter" };
static const char *const ours[][2] = { { "local", NULL }, { "local/signd", "log" }, { "tmp", "sweetcam.log" }, { "mobile/Library/Logs", "sweetcam.log" } };

struct one { int dir; char name[256]; struct stat st; };
static struct one *all;
static size_t nall, room;
static time_t now;		/* the time, or that of the newest system log when the clock runs ahead of it */
static long long freed;

static long long
free_bytes(void)
{
#ifdef TESTING
	if (getenv("TEST_FREE"))
		return atoll(getenv("TEST_FREE")) + freed;
#endif
	struct statfs f;
	return statfs(ROOT "/private/var", &f) == 0 ? (long long)f.f_bavail * f.f_bsize : -1;
}

/* a folder under /private/var, no part of its path a link */
static int
folder(const char *path)
{
	char b[256], *p = b, *w;
	int d = open(ROOT "/private/var", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	strlcpy(b, path, sizeof(b));
	while (d >= 0 && (w = strsep(&p, "/")) != NULL) {
		const int n = openat(d, w, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
		close(d);
		d = n;
	}
	return d;
}

/* the plain files of folder D (a number of the caller's), those that WANT says yes to, added to the list */
static void
gather(int num, int d, int (*want)(const char *))
{
	const int c = d >= 0 ? openat(d, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
	DIR *l = c >= 0 ? fdopendir(c) : NULL;
	struct stat ds;
	if (!l || fstat(d, &ds) != 0) {
		if (l)
			closedir(l);
		else if (c >= 0)
			close(c);
		return;
	}
	for (struct dirent *e; (e = readdir(l)) != NULL;) {
		struct one o = { .dir = num };
		if (!want(e->d_name) || strlcpy(o.name, e->d_name, sizeof(o.name)) >= sizeof(o.name))
			continue;
		if (fstatat(d, e->d_name, &o.st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(o.st.st_mode) || o.st.st_nlink != 1 || o.st.st_dev != ds.st_dev)
			continue;
		if (nall == room) {
			struct one *g = realloc(all, (room ? room * 2 : 1024) * sizeof(*g));
			if (!g)
				break;
			all = g;
			room = room ? room * 2 : 1024;
		}
		all[nall++] = o;
	}
	closedir(l);
}

static int
ends(const char *s, const char *e)
{
	const size_t a = strlen(s), b = strlen(e);
	return a > b && !strcmp(s + a - b, e);
}
static int is_trace(const char *n) { return ends(n, ".tracev3"); }
static int is_crash(const char *n) { return n[0] != '.' && (ends(n, ".ips") || ends(n, ".ips.synced") || ends(n, ".ips.beta") || ends(n, ".ips.ca") || ends(n, ".ips.ca.synced")); }
/* not the sound helper's: it looks for the microphone's address in it, and keeps it short by itself (logcap.h) */
static int is_ours(const char *n) { return n[0] != '.' && strcmp(n, "adspd.out") && (ends(n, ".log") || ends(n, ".out")); }
static int is_kept(const char *n) { return n[0] != '.' && (ends(n, ".log.old") || ends(n, ".out.old") || ends(n, "log.old")); }
static const char *named;
static int is_named(const char *n) { return !strcmp(n, named); }

static long long bytes(const struct stat *s) { return (long long)s->st_blocks * 512; }
static int older(const void *a, const void *b)
{
	const time_t x = ((const struct one *)a)->st.st_mtime, y = ((const struct one *)b)->st.st_mtime;
	return x < y ? -1 : x > y;
}

/* nobody has it open; or that could not be found out, and it has not been written to for a day */
static int
idle(const struct one *o)
{
	const int s = of_state(&o->st);
	return s == 0 || (s == 4 && now - o->st.st_mtime > 86400);
}

/* gone, if it is still the file that was looked at */
static int
away(int d, const struct one *o)
{
	struct stat s;
	if (fstatat(d, o->name, &s, AT_SYMLINK_NOFOLLOW) != 0 || s.st_ino != o->st.st_ino || s.st_dev != o->st.st_dev || s.st_mtime != o->st.st_mtime)
		return 0;
	if (unlinkat(d, o->name, 0) != 0) {
		if (errno != ENOSPC && errno != EDQUOT)
			return 0;
		/* so full that not even that goes: its contents first */
		const int f = openat(d, o->name, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
		const int cut = f >= 0 && fstat(f, &s) == 0 && s.st_ino == o->st.st_ino && ftruncate(f, 0) == 0;
		if (f >= 0)
			close(f);
		if (!cut)
			return 0;
		(void)unlinkat(d, o->name, 0);
	}
	freed += bytes(&o->st);
	return 1;
}

/* iOS's log store: to MOST bytes; returns what it takes */
static long long
clean_store(long long most, int clean)
{
	int d[4];
	long long sum = 0;
	time_t newest[4] = { 0 };
	nall = 0;
	for (int i = 0; i < 4; i++)
		gather(i, d[i] = folder(store[i]), is_trace);
	for (size_t i = 0; i < nall; i++) {
		sum += bytes(&all[i].st);
		if (all[i].st.st_mtime > newest[all[i].dir])
			newest[all[i].dir] = all[i].st.st_mtime;
	}
	if (clean && nall)
		qsort(all, nall, sizeof(*all), older);
	for (size_t i = 0; clean && i < nall && sum > most; i++) {
		const struct one *o = &all[i];
		if (now - o->st.st_mtime < 3600 || o->st.st_mtime == newest[o->dir] || !idle(o))
			continue;
		if (away(d[o->dir], o))
			sum -= bytes(&o->st);
	}
	for (int i = 0; i < 4; i++)
		if (d[i] >= 0)
			close(d[i]);
	return sum;
}

static long long
clean_crash(int clean)
{
	long long sum = 0;
	for (int i = 0; i < 3; i++) {
		const int d = folder(crash[i]);
		nall = 0;
		gather(0, d, is_crash);
		for (size_t k = 0; k < nall; k++) {
			const time_t age = now - all[k].st.st_mtime;
			if (!(clean && age > CRASH_DAYS * 86400LL && idle(&all[k]) && away(d, &all[k])))
				sum += bytes(&all[k].st);
		}
		if (d >= 0)
			close(d);
	}
	return sum;
}

/* a log of ours: emptied in place, its end kept in NAME.old */
static int
cut(int d, const struct one *o)
{
	static char keep[OURS_KEPT];
	char old[300];
	struct stat s;
	const int f = openat(d, o->name, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (f < 0)
		return 0;
	if (fstat(f, &s) != 0 || s.st_ino != o->st.st_ino || s.st_size < (off_t)sizeof(keep)) {
		close(f);
		return 0;
	}
	/* read, empty, then write: works on a full disk too */
	const ssize_t n = pread(f, keep, sizeof(keep), s.st_size - (off_t)sizeof(keep));
	const int ok = ftruncate(f, 0) == 0;
	close(f);
	if (!ok)
		return 0;
	freed += bytes(&o->st);
	snprintf(old, sizeof(old), "%s.old", o->name);
	(void)unlinkat(d, old, 0);
	const int k = n > 0 ? openat(d, old, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, s.st_mode & 0777) : -1;
	if (k >= 0) {
		(void)fchown(k, s.st_uid, s.st_gid);
		const char *from = memchr(keep, '\n', (size_t)n);
		from = from ? from + 1 : keep;
		const ssize_t left = keep + n - from;
		const int bad = write(k, from, (size_t)left) != left;
		if (close(k) != 0 || bad)
			(void)unlinkat(d, old, 0);
		else
			freed -= left;
	}
	return 1;
}

static long long
clean_ours(int clean)
{
	long long sum = 0;
	for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++) {
		const int d = folder(ours[i][0]);
		nall = 0;
		named = ours[i][1];
		gather(0, d, named ? is_named : is_ours);
		for (size_t k = 0; k < nall; k++) {
			const int st = clean && all[k].st.st_size > OURS_MOST ? of_state(&all[k].st) : 3;
			if (st >= 3 || !cut(d, &all[k]))
				sum += bytes(&all[k].st);
		}
		if (!named) {
			nall = 0;
			gather(0, d, is_kept);
			for (size_t k = 0; k < nall; k++)
				sum += bytes(&all[k].st);
		}
		if (d >= 0)
			close(d);
	}
	return sum;
}

/* the biggest things in our own folders that nothing here cleans: for whoever looks */
static void
big(void)
{
	static const char *const in[] = { "local", "root", "tmp" };
	for (int i = 0; i < 3; i++) {
		const int d = folder(in[i]);
		DIR *l = d >= 0 ? fdopendir(d) : NULL;
		struct stat s;
		for (struct dirent *e; l && (e = readdir(l)) != NULL;)
			if (fstatat(d, e->d_name, &s, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(s.st_mode) && bytes(&s) > 100 * MB && !strpbrk(e->d_name, "\n"))
				printf("big=%lld /var/%s/%s\n", bytes(&s), in[i], e->d_name);
		if (l)
			closedir(l);
		else if (d >= 0)
			close(d);
	}
}

/* a notice on the screen, over whatever is open; SpringBoard shows it, so not in the first minutes */
static int
notice(long long left)
{
#ifdef TESTING
	(void)left;
	return 0;		/* no window on the computer it is tested on */
#endif
	char text[256];
	typedef const void *ref;
	void *h = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
	ref (*str)(ref, const char *, uint32_t) = h ? (ref (*)(ref, const char *, uint32_t))dlsym(h, "CFStringCreateWithCString") : NULL;
	int32_t (*show)(double, unsigned long, ref, ref, ref, ref, ref, ref) = h ? (int32_t (*)(double, unsigned long, ref, ref, ref, ref, ref, ref))dlsym(h, "CFUserNotificationDisplayNotice") : NULL;
	if (!str || !show)
		return -1;
	snprintf(text, sizeof(text), "%.1f GB left. When it is full the phone restarts itself again and again. Delete videos or apps, or open Relish and choose Clean up.", (double)left / 1e9);
	return show(0, 1 /* caution */, NULL, NULL, NULL, str(NULL, "The phone is almost full", 0x08000100), str(NULL, text, 0x08000100), NULL);
}

static void
warn(long long left)
{
	struct stat s;
	int before = 0;
	const time_t today = time(NULL);	/* not "now": the newest system log can be some minutes old */
	const int level = left < 0 || left >= LOW ? 0 : left < VERY_LOW ? 2 : 1;
	if (!level) {
		if (left >= LOW + 200 * MB)
			(void)unlink(WARNED);
		return;
	}
	FILE *f = fopen(WARNED, "r");
	if (f) {
		if (fscanf(f, "%d", &before) != 1)
			before = 0;
		if (fstat(fileno(f), &s) == 0 && today - s.st_mtime < 86400 && s.st_mtime <= today + 60 && before >= level) {
			fclose(f);
			return;
		}
		fclose(f);
	}
	const int e = notice(left);
	printf("low: %lld MB free, notice %s (%d)\n", left / MB, e ? "not shown" : "shown", e);
	if (e == 0 && (f = fopen(WARNED, "w")) != NULL) {
		fprintf(f, "%d\n", level);
		fclose(f);
	}
}

/* the time to measure ages by: a phone's clock can be years off for a while after the start */
static void
clock_from_logs(void)
{
	time_t last = 0;
	now = time(NULL);
	nall = 0;
	for (int i = 0; i < 4; i++) {
		const int d = folder(store[i]);
		gather(i, d, is_trace);
		if (d >= 0)
			close(d);
	}
	for (size_t i = 0; i < nall; i++)
		if (all[i].st.st_mtime > last)
			last = all[i].st.st_mtime;
	if (last && now > last)
		now = last;
}

int
main(int argc, char **argv)
{
	const char *verb = argc == 2 ? argv[1] : "";
	const int automatic = !strcmp(verb, "auto"), clean = automatic || !strcmp(verb, "now");
	if (!strcmp(verb, "notice")) {
		const int e = notice(free_bytes());
		printf(e ? "error not shown (%d)\n" : "ok\n", e);
		return 0;
	}
	if (!clean && strcmp(verb, "status")) {
		fprintf(stderr, "usage: relish-clean status | now | auto | notice\n");
		return 2;
	}
	/* one at a time. A disk too full for the lock's file must not keep the cleaning off */
	const int lk = clean ? open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600) : -1;
	if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) != 0) {
		printf(automatic ? "ok\n" : "error It is being cleaned already.\n");
		return 0;
	}
	clock_from_logs();
	const long long before = free_bytes();
	if (clean)
		of_look();
	if (clean && !of_known)
		printf("note=what is open could not be read: our logs are left alone\n");
	const int less = !automatic || (before >= 0 && before < LOW);
	const long long s = clean_store(less ? STORE_LESS : STORE, clean), c = clean_crash(clean), o = clean_ours(clean);
	const long long left = free_bytes();
	if (automatic) {
		if (freed > MB)
			printf("cleaned %lld MB; %lld MB free\n", freed / MB, left / MB);
		warn(left);
		return 0;
	}
	printf("free=%lld\nlow=%d\nstore=%lld\ncrash=%lld\nours=%lld\nfreed=%lld\n", left, left >= 0 && left < LOW, s, c, o, freed);
	if (!clean)
		big();
	printf("ok\n");
	return 0;
}
