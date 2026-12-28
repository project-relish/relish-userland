/*
 * relish-settingsd: the root half of the Relish app (settings/main.m). It takes a fixed list of settings over a socket, saves them in
 * /var/local/relish-settings.conf and sets them again at every start. Launchd job org.relish.settingsd.
 *   relish-settingsd serve             (the job)
 *   relish-settingsd set KEY VALUE     by hand, over SSH, e.g. `relish-settingsd set size 828x1792`
 *   relish-settingsd get
 *
 * One request a connection, one line: "get", "set KEY VALUE" or "do ACTION"; the answer is lines, the last one "ok" or "error WHY".
 * Only root and the app itself are answered (the peer's uid and executable).
 *
 * The size: the kernel (kern.sweet_fb_size), MobileGestalt's saved answers (mgtool), then backboardd starts anew and with it
 * SpringBoard and every app. A new size is on trial until the app is opened at it (it was seen): if SpringBoard does not stay up, or
 * the phone is restarted before that, it goes back to 828x1792.
 *
 * Graphics memory: the GPU has a pool of its own (3 GB), and the first start at a larger size needs a lot of it at once: backboardd 1.1 GB,
 * the icon service up to 0.6 for drawing every icon anew. With 0.8 GB held by the idle camera service and photo analysis it ran out, the icon
 * service hung and SpringBoard with it (2026-12-27). So those are ended before a respring, and later whenever little is left.
 * MIT.
 */
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int proc_pidpath(int pid, void *buffer, uint32_t size);
#ifndef LOCAL_PEERPID
#define LOCAL_PEERPID 0x002
#endif

#define SOCK "/var/run/relish-settings.sock"
#define CONF "/var/local/relish-settings.conf"
#define APP "/Applications/Relish.app/Relish"
#define BIN "/var/local/bin/"
#define SAFE_SIZE "828x1792"

enum { SIZE, HZ, BOOST, FULLSPEED, OFFSAVE, WIFISLEEP, DISKSLEEP, TRIAL, NKEYS };
static struct {
	const char *key;
	const char *allowed;	/* words, space separated */
	char value[16];
} set[NKEYS] = {
	[SIZE] = { "size", "828x1792 1179x2556 1290x2796 1320x2868", SAFE_SIZE },
	[HZ] = { "hz", "60 90", "90" },
	[BOOST] = { "boost", "0 1", "1" },
	[FULLSPEED] = { "fullspeed", "0 1", "0" },
	[OFFSAVE] = { "offsave", "0 1", "1" },
	[WIFISLEEP] = { "wifisleep", "0 1", "1" },
	[DISKSLEEP] = { "disksleep", "0 1", "1" },
	[TRIAL] = { "trial", "0 1", "0" },	/* ours: the size is not proven yet */
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static time_t trial_since;
static int app_seen;

static void __attribute__((format(printf, 1, 2)))
say(const char *f, ...)
{
	char when[32];
	time_t t = time(NULL);
	va_list a;
	strftime(when, sizeof(when), "%m-%d %H:%M:%S", localtime(&t));
	printf("%s ", when);
	va_start(a, f);
	vprintf(f, a);
	va_end(a);
	printf("\n");
	fflush(stdout);
}

static int
allowed(int k, const char *v)
{
	const size_t n = strlen(v);
	for (const char *p = set[k].allowed; n && *p;) {
		const size_t l = strcspn(p, " ");
		if (l == n && memcmp(p, v, n) == 0)
			return 1;
		p += l + (p[l] == ' ');
	}
	return 0;
}

static void
load(void)
{
	char line[128];
	FILE *f = fopen(CONF, "r");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		char *v = strchr(line, '=');
		if (!v)
			continue;
		*v++ = 0;
		for (int k = 0; k < NKEYS; k++)
			if (!strcmp(line, set[k].key) && allowed(k, v))
				strlcpy(set[k].value, v, sizeof(set[k].value));
	}
	if (f)
		fclose(f);
}

static int
save(void)
{
	FILE *f = fopen(CONF ".new", "w");
	if (!f)
		return errno;
	for (int k = 0; k < NKEYS; k++)
		fprintf(f, "%s=%s\n", set[k].key, set[k].value);
	int bad = fflush(f) != 0 || fcntl(fileno(f), F_FULLFSYNC) == -1;
	bad |= fclose(f) != 0;
	if (bad || rename(CONF ".new", CONF) != 0)
		return errno ? errno : EIO;
	return 0;
}

static int
sys_int(const char *name, int v)
{
	const int e = sysctlbyname(name, NULL, NULL, &v, sizeof(v)) == 0 ? 0 : errno;
	if (e)
		say("%s = %d: %s", name, v, strerror(e));
	return e;
}

static int
sys_get(const char *name)
{
	int v = -1;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : -1;
}

/* a program with its words, up to five; what it says goes into our log */
static int
run(const char *path, const char *a, const char *b, const char *c, const char *d)
{
	extern char **environ;
	char *v[] = { (char *)path, (char *)a, (char *)b, (char *)c, (char *)d, NULL };
	pid_t pid;
	int st = -1;
	const int e = posix_spawn(&pid, path, NULL, NULL, v, environ);
	if (e) {
		say("%s: %s", path, strerror(e));
		return e;
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : EIO;
}

/* the newest process called NAME (0: none); with SIG, all of them get it */
static int
process(const char *name, int sig)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, found = 0;
	size_t len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0)
		return 0;
	len += 64 * sizeof(struct kinfo_proc);
	struct kinfo_proc *p = malloc(len);
	if (p && sysctl(mib, 3, p, &len, NULL, 0) == 0)
		for (size_t i = 0; i < len / sizeof(*p); i++)
			if (!strncmp(p[i].kp_proc.p_comm, name, MAXCOMLEN) && p[i].kp_proc.p_stat != SZOMB) {
				if (p[i].kp_proc.p_pid > found)
					found = p[i].kp_proc.p_pid;
				if (sig)
					(void)kill(p[i].kp_proc.p_pid, sig);
			}
	free(p);
	return found;
}

static void
respring(void)
{
	sync();
	(void)process("iconservicesagent", SIGKILL);	/* starts again when SpringBoard asks for an icon */
	(void)process("mediaanalysisd", SIGKILL);
	(void)process("photoanalysisd", SIGKILL);
	(void)process("cameracaptured", SIGKILL);
	(void)process("chronod", SIGTERM);	/* widgets drawn at the old size */
	(void)process("PosterBoard", SIGTERM);
	(void)process("backboardd", SIGTERM);
}

static int
tell_mg(unsigned w, unsigned h)
{
	char sw[8], sh[8];
	snprintf(sw, sizeof(sw), "%u", w);
	snprintf(sh, sizeof(sh), "%u", h);
	return run(BIN "mgtool", "screen", sw, sh, w == 828 ? "2" : "3");
}

/* 0, or an errno; *changed: backboardd has to start anew */
static int
apply_size(const char *v, int *changed)
{
	char now[32] = "";
	size_t n = sizeof(now) - 1;
	if (sysctlbyname("kern.sweet_fb_size", now, &n, NULL, 0) != 0)
		return ENOTSUP;		/* older than relish96 */
	unsigned w, h;
	if (sscanf(v, "%ux%u", &w, &h) != 2)
		return EINVAL;
	/* first MobileGestalt's answers (size, scale, the layout's class), all of them or none: a mix freezes SpringBoard. 0 so already, 10 changed */
	const int m = tell_mg(w, h);
	if (m != 0 && m != 10) {
		unsigned ow = 828, oh = 1792;
		(void)sscanf(now, "%ux%u", &ow, &oh);
		say("size %s: MobileGestalt did not take it all; back to %ux%u", v, ow, oh);
		(void)tell_mg(ow, oh);
		return EIO;
	}
	if (m == 10)
		*changed = 1;
	if (strcmp(now, v) != 0) {
		int e = EBUSY;
		for (int i = 0; i < 60 && (e == EBUSY || e == ENOTSUP); i++) {	/* ENOTSUP: early in a boot, the display is not up yet */
			e = sysctlbyname("kern.sweet_fb_size", NULL, NULL, (void *)v, strlen(v) + 1) == 0 ? 0 : errno;
			if (e == EBUSY || e == ENOTSUP)
				usleep(100000);
		}
		if (e) {
			say("size %s: the kernel says %s", v, strerror(e));
			if (sscanf(now, "%ux%u", &w, &h) == 2)
				(void)tell_mg(w, h);
			return e;
		}
		*changed = 1;
	}
	say("size %s: %s", v, *changed ? "set" : "as it was");
	return 0;
}

static int
apply_hz(const char *v, int *changed)
{
	const int want60 = !strcmp(v, "60");
	int us = sys_get("kern.sweet_fb_relock");
	if (us > 0 && (us > 14000) == want60)
		return 0;
	if (sys_get("kern.sweet_display_off") == 1)
		return EBUSY;
	if (run(BIN "panelbright", "raw", "53", want60 ? "20" : "30", NULL) != 0)
		return EIO;
	sleep(1);
	(void)sys_int("kern.sweet_fb_relock", 1);
	us = sys_get("kern.sweet_fb_relock");
	if (us < (want60 ? 16000 : 10500) || us > (want60 ? 17500 : 11700)) {
		say("the panel did not go to %s Hz (a frame is %d us)", v, us);
		(void)run(BIN "panelbright", "raw", "53", "30", NULL);
		sleep(1);
		(void)sys_int("kern.sweet_fb_relock", 1);
		return EIO;
	}
	*changed = 1;
	return 0;
}

static int
apply(int k, int *changed)
{
	const char *v = set[k].value;
	const int on = v[0] == '1';
	switch (k) {
	case SIZE:
		return apply_size(v, changed);
	case HZ:
		return apply_hz(v, changed);
	case BOOST:
		return sys_int("kern.sweet_boost_all", on) | sys_int("kern.sweet_frame_boost", on);
	case FULLSPEED:
		return sys_int("kern.sweet_cpufreq_gov", !on) | sys_int("kern.sweet_gpufreq_gov", !on);
	case OFFSAVE:
		return sys_int("kern.sweet_mdss", on ? 7 : 0) | sys_int("kern.sweet_quiet", on ? 15 : 0);
	case DISKSLEEP:			/* ms without a request until the storage's link hibernates */
		return sys_int("kern.sweet_ufs_h8", on ? 10 : 0);
	case WIFISLEEP: {
		if (on)
			return unlink("/var/local/wifi-awake") == 0 || errno == ENOENT ? 0 : errno;
		const int fd = open("/var/local/wifi-awake", O_WRONLY | O_CREAT, 0644);
		if (fd < 0)
			return errno;
		close(fd);
		return 0;
	}
	}
	return 0;
}

/* little graphics memory left: end what holds much of it for work nobody is waiting for; launchd starts it again when wanted */
static void
pool_watch(void)
{
	static int low;
	static time_t done;
	char b[1024] = "";
	size_t n = sizeof(b) - 1;
	unsigned total = 0, left = 0;
	if (sysctlbyname("kern.sweet_gpu_pool", b, &n, NULL, 0) != 0 || sscanf(b, "pool %u MB, free %u MB", &total, &left) != 2)
		return;
	low = left < 450 ? low + 1 : 0;
	if (low < 2 || time(NULL) - done < 60)
		return;
	done = time(NULL);
	const int a = process("mediaanalysisd", SIGKILL), p = process("photoanalysisd", SIGKILL);
	const int c = !process("Camera", 0) && left < 300 ? process("cameracaptured", SIGKILL) : 0;
	say("graphics memory: %u of %u MB left; ended%s%s%s", left, total, a ? " mediaanalysisd" : "", p ? " photoanalysisd" : "", c ? " cameracaptured" :
	    a || p ? "" : " nothing");
}

/* a size on trial: seen to work, or back to the safe one */
static void *
trial_watch(void *arg)
{
	(void)arg;
	int pid = 0, starts = 0;
	time_t up = 0, began = 0;
	for (;;) {
		sleep(3);
		pool_watch();
		pthread_mutex_lock(&lock);
		if (set[TRIAL].value[0] != '1') {
			pid = starts = 0;
			up = began = 0;
			pthread_mutex_unlock(&lock);
			continue;
		}
		const time_t now = time(NULL);
		if (began != trial_since) {
			began = trial_since;
			pid = starts = 0;
			up = 0;
		}
		const int p = process("SpringBoard", 0);
		if (p != pid) {
			pid = p;
			up = p ? now : 0;
			starts += p != 0;
		}
		const int steady = up && now - up > 30;
		if (steady && app_seen) {
			strlcpy(set[TRIAL].value, "0", sizeof(set[TRIAL].value));
			(void)save();
			say("size %s is kept (the app was opened at it)", set[SIZE].value);
		} else if (starts > 3 || (!up && now - began > 60)) {
			int changed = 0;
			say("size %s: SpringBoard %s; back to " SAFE_SIZE, set[SIZE].value, starts > 3 ? "keeps starting" : "did not start");
			strlcpy(set[SIZE].value, SAFE_SIZE, sizeof(set[SIZE].value));
			strlcpy(set[TRIAL].value, "0", sizeof(set[TRIAL].value));
			(void)save();
			(void)apply(SIZE, &changed);
			respring();
		}
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

static void
answer(int fd, const char *f, ...)
{
	char b[256];
	va_list a;
	va_start(a, f);
	int n = vsnprintf(b, sizeof(b), f, a);
	va_end(a);
	if (n > (int)sizeof(b) - 1)
		n = sizeof(b) - 1;
	(void)write(fd, b, (size_t)n);
}

static void
request(int fd, char *line, int from_app)
{
	char *word = strsep(&line, " "), *a = line ? strsep(&line, " ") : NULL, *b = line;
	if (!strcmp(word, "get")) {
		pthread_mutex_lock(&lock);
		/* the app is on the screen: whoever sees it sees the size works */
		if (from_app && set[TRIAL].value[0] == '1' && time(NULL) - trial_since > 5)
			app_seen = 1;
		for (int k = 0; k < NKEYS; k++)
			answer(fd, "%s=%s\n", set[k].key, set[k].value);
		pthread_mutex_unlock(&lock);
		answer(fd, "ok\n");
		return;
	}
	if (!strcmp(word, "do") && a) {
		say("asked: %s", a);
		if (!strcmp(a, "respring")) {
			answer(fd, "ok\n");
			usleep(300000);
			respring();
		} else if (!strcmp(a, "wifi")) {
			answer(fd, notify_post("com.sweet.wland.reset") == 0 ? "ok\n" : "error not sent\n");
		} else if (!strcmp(a, "restart") || !strcmp(a, "bootloader")) {
			answer(fd, "ok\n");
			sync();
			usleep(500000);
			if (!strcmp(a, "restart"))
				(void)run("/var/jb/usr/sbin/reboot", NULL, NULL, NULL, NULL);
			else
				(void)run(BIN "rebootbl", NULL, NULL, NULL, NULL);
		} else
			answer(fd, "error no such action\n");
		return;
	}
	if (!strcmp(word, "set") && a && b) {
		int k = 0, changed = 0, e;
		while (k < TRIAL && strcmp(a, set[k].key))
			k++;
		if (k == TRIAL || !allowed(k, b)) {
			answer(fd, "error no such setting\n");
			return;
		}
		char old[16];
		pthread_mutex_lock(&lock);
		strlcpy(old, set[k].value, sizeof(old));
		strlcpy(set[k].value, b, sizeof(set[k].value));
		if (k == SIZE) {		/* on trial before anything changes: a hang ends in the safe size */
			const int proven = !strcmp(b, SAFE_SIZE);
			strlcpy(set[TRIAL].value, proven ? "0" : "1", sizeof(set[TRIAL].value));
			trial_since = time(NULL);
			app_seen = 0;
		}
		e = save();
		if (!e)
			e = apply(k, &changed);
		if (e) {
			strlcpy(set[k].value, old, sizeof(set[k].value));
			if (k == SIZE)
				strlcpy(set[TRIAL].value, "0", sizeof(set[TRIAL].value));
			(void)save();
		}
		say("set %s %s: %s", a, b, e ? strerror(e) : changed ? "done, respringing" : "done");
		pthread_mutex_unlock(&lock);
		if (e)
			answer(fd, "error %s\n", e == ENOTSUP || e == ENOENT ? "this kernel does not have it" : strerror(e));
		else
			answer(fd, "ok\n");
		if (!e && changed) {
			usleep(300000);
			respring();
		}
		return;
	}
	answer(fd, "error what?\n");
}

/* 1 the app, 2 root, 0 nobody we answer */
static int
who(int fd)
{
	uid_t u = (uid_t)-1;
	gid_t g;
	pid_t pid = 0;
	socklen_t n = sizeof(pid);
	char path[1024] = "";
	if (getpeereid(fd, &u, &g) != 0)
		return 0;
	if (u == 0)
		return 2;
	if (getsockopt(fd, 0 /* SOL_LOCAL */, LOCAL_PEERPID, &pid, &n) != 0 || proc_pidpath(pid, path, sizeof(path)) <= 0)
		return 0;
	return strcmp(path, APP) == 0 || strcmp(path, "/private" APP) == 0;
}

static int
sock(struct sockaddr_un *a)
{
	memset(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	strlcpy(a->sun_path, SOCK, sizeof(a->sun_path));
	return socket(AF_UNIX, SOCK_STREAM, 0);
}

static int
serve(void)
{
	struct sockaddr_un a;
	pthread_t t;
	int s = sock(&a), changed = 0;
	signal(SIGPIPE, SIG_IGN);
	load();
	struct stat st;
	struct timeval boot = { 0, 0 };
	size_t bn = sizeof(boot);
	(void)sysctlbyname("kern.boottime", &boot, &bn, NULL, 0);
	if (set[TRIAL].value[0] == '1' && stat(CONF, &st) == 0 && st.st_mtime > boot.tv_sec) {
		say("%s is still on trial (the helper started anew, not the phone)", set[SIZE].value);
		trial_since = time(NULL);
	} else if (set[TRIAL].value[0] == '1') {
		say("restarted while %s was on trial: back to " SAFE_SIZE, set[SIZE].value);
		strlcpy(set[SIZE].value, SAFE_SIZE, sizeof(set[SIZE].value));
		strlcpy(set[TRIAL].value, "0", sizeof(set[TRIAL].value));
		(void)save();
	}
	unlink(SOCK);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || chmod(SOCK, 0666) != 0 || listen(s, 8) != 0) {
		say(SOCK ": %s", strerror(errno));
		return 1;
	}
	/* the size at once, in time for SpringBoard if possible: the display's page flipping starts a little after the kernel */
	for (int i = 0; i < 100; i++) {
		const int e = apply(SIZE, &changed);
		if (e != ENOTSUP || sys_get("kern.sweet_mdss") < 0 || i == 99) {
			if (e)
				say("size %s not set: %s", set[SIZE].value, strerror(e));
			break;
		}
		usleep(200000);
	}
	for (int k = 0; k < TRIAL; k++) {
		int c = 0;
		if (k == SIZE || (k == HZ && !strcmp(set[k].value, "90")))
			continue;
		const int e = apply(k, &c);
		if (e)
			say("%s %s not set: %s", set[k].key, set[k].value, strerror(e));
		changed |= c;
	}
	if (changed && process("backboardd", 0))
		respring();
	pthread_create(&t, NULL, trial_watch, NULL);
	say("ready: size %s, %s Hz", set[SIZE].value, set[HZ].value);
	for (;;) {
		char line[128];
		const int c = accept(s, NULL, NULL);
		if (c < 0)
			continue;
		const struct timeval tv = { .tv_sec = 2 };
		(void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		const int w = who(c);
		size_t n = 0;
		ssize_t r;
		while (w && n < sizeof(line) - 1 && (r = read(c, line + n, sizeof(line) - 1 - n)) > 0) {
			n += (size_t)r;
			if (memchr(line, '\n', n))
				break;
		}
		line[n] = 0;
		line[strcspn(line, "\n")] = 0;
		if (w && line[0])
			request(c, line, w == 1);
		close(c);
	}
}

int
main(int argc, char **argv)
{
	struct sockaddr_un a;
	char b[1024];
	ssize_t n;
	if (argc == 2 && !strcmp(argv[1], "serve"))
		return serve();
	if (!(argc == 2 && !strcmp(argv[1], "get")) && !(argc == 4 && !strcmp(argv[1], "set")) && !(argc == 3 && !strcmp(argv[1], "do"))) {
		fprintf(stderr, "usage: relish-settingsd serve | get | set KEY VALUE | do respring|wifi|restart|bootloader\n");
		return 2;
	}
	const int s = sock(&a);
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		perror("relish-settingsd is not running");
		return 1;
	}
	snprintf(b, sizeof(b), "%s%s%s%s%s\n", argv[1], argc > 2 ? " " : "", argc > 2 ? argv[2] : "", argc > 3 ? " " : "", argc > 3 ? argv[3] : "");
	(void)write(s, b, strlen(b));
	while ((n = read(s, b, sizeof(b))) > 0)
		(void)fwrite(b, 1, (size_t)n, stdout);
	return 0;
}
