/*
 * relish-fpd serve: the fingerprint sensor for iOS. SpringBoard (ios/jb/sbfinger.m) says through a notification's state when the lock screen wants a
 * finger; then the ring is shown and the sensor's program looks. A finger it knows: the kernel unlocks the passcode store (kern.sweet_passcode_finger,
 * which asks for the passcode first after a start and after wrong ones) and SpringBoard is told to open, its own Touch ID way.
 * Apps (locked notes, locked apps, passwords): coreauthd, with settings/touchid.m in it, asks with "match CONTEXT"; a finger found then is told to the
 * kernel's credential manager for that context (kern.sweet_acm_match), and that is what coreauthd looks at afterwards.
 * The Relish app adds and removes fingers: "relish-fpd ask ...", started by relish-settingsd, over DIR/sock (root only).
 *
 * One thread does everything here; what the library's and the touch's threads have to say comes through a pipe. Nothing runs while nobody waits for a
 * finger. The sensor is started when a finger is kept and the passcode was given once, or when one is to be added.
 * Off: the switch in the app, or touch DIR/disabled. Words of the library in the log: touch DIR/verbose, then killall relish-fpd. Project Relish, MIT.
 */
#include "host.h"
#include "elf.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DIR_ "/var/local/fp"
#define WANT "org.relish.fp.want"	/* its state 1: the lock screen waits for a finger */
#define LOOK "org.relish.fp.look"	/* to SpringBoard: the display went on or off, or we have just begun */
#define MATCH "org.relish.fp.match"	/* to SpringBoard: unlocked */
#define RING "org.relish.fp.ring"	/* to SpringBoard (ios/jb/sbglass.m): its state is what the ring shows, and where */
#define GLASS "org.relish.fp.glass"	/* its state 1: SpringBoard draws the ring */
enum { NOTHING, WAITS, TOUCHED, KNOWN, REFUSED };
#define MANY 5				/* fingers; and wrong ones in a row until the passcode is needed */
#define TOUCHES 32			/* what the sensor's program wants for one */

/* ---- iOS ---- */
struct pass { int set, locked, fails, backoff, ok; };
#ifdef __APPLE__
#include <notify.h>
#include <sys/sysctl.h>
static int want_token = -1, want_fd = -1;

static void want_open(void) { if (notify_register_file_descriptor(WANT, &want_fd, 0, &want_token) != NOTIFY_STATUS_OK) want_fd = -1; }
static int want_now(void) { uint64_t v = 0; return want_fd >= 0 && notify_get_state(want_token, &v) == NOTIFY_STATUS_OK && v == 1; }
static void tell_ios(const char *what) { (void)notify_post(what); }

static int
glass_there(void)
{
	static int token = -1;
	uint64_t v = 0;
	if (token < 0 && notify_register_check(GLASS, &token) != NOTIFY_STATUS_OK)
		return 0;
	return notify_get_state(token, &v) == NOTIFY_STATUS_OK && v == 1;
}

static void
tell_ring(uint64_t state)
{
	static int token = -1;
	if (token < 0 && notify_register_check(RING, &token) != NOTIFY_STATUS_OK)
		return;
	(void)notify_set_state(token, state);
	(void)notify_post(RING);
}

static int
number(const char *s, const char *key)
{
	const char *p = strstr(s, key);
	return p ? atoi(p + strlen(key)) : 0;
}

static struct pass
pass_now(void)
{
	char s[300] = "";
	size_t n = sizeof(s) - 1;
	struct pass p = { 0, 0, 0, 0, 0 };
	if (sysctlbyname("kern.sweet_passcode_state", s, &n, NULL, 0) == 0)
		p = (struct pass){ strstr(s, "stored=set") != NULL && !strstr(s, "ignored"), number(s, " locked="), number(s, " fails="), number(s, " backoff="), number(s, " ok=") };
	return p;
}

static int
unlock(void)
{
	int one = 1;
	return sysctlbyname("kern.sweet_passcode_finger", NULL, NULL, &one, sizeof(one)) ? errno : 0;
}

/* a finger for one of coreauthd's contexts */
static int
acm_match(const unsigned char id[16])
{
	return sysctlbyname("kern.sweet_acm_match", NULL, NULL, (void *)(uintptr_t)id, 16) ? errno : 0;
}

/* may apps ask for a finger? And who keeps a list of the fingers looks again */
static void
tell_apps(int may)
{
	(void)sysctlbyname("kern.sweet_acm_bio", NULL, NULL, &may, sizeof(may));
	(void)notify_post("com.apple.BiometricKit.enrollmentChanged");
}

static int
screen_off(void)
{
	int v = 0;
	size_t n = sizeof(v);
	return sysctlbyname("kern.sweet_display_off", &v, &n, NULL, 0) == 0 && v != 0;
}
#else		/* tests (sim.c): a lock screen that always waits */
static int want_fd = -1, sim_locked = 1;
static void want_open(void) { }
static int want_now(void) { return getenv("SIMWANT") != NULL; }
static void tell_ios(const char *what) { printf("TO IOS: %s\n", what); }
static int glass_there(void) { return 0; }
static void tell_ring(uint64_t state) { printf("RING: %d\n", (int)(state & 0xff)); }
static struct pass pass_now(void) { return (struct pass){ 1, sim_locked, 0, 0, 1 }; }
static int unlock(void) { sim_locked = 0; return 0; }
static int screen_off(void) { return 0; }
static int acm_match(const unsigned char id[16]) { printf("ACM: %02x..%02x\n", id[0], id[15]); return 0; }
static void tell_apps(int may) { printf("APPS: %d\n", may); }
#endif

/* ---- words for the log ---- */
static void __attribute__((format(printf, 1, 2)))
say(const char *f, ...)
{
	char when[32];
	const time_t t = time(NULL);
	va_list a;
	strftime(when, sizeof(when), "%m-%d %H:%M:%S", localtime(&t));
	printf("%s ", when);
	va_start(a, f);
	vprintf(f, a);
	va_end(a);
	printf("\n");
	fflush(stdout);
}

static int64_t
now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- what the library says, on its own threads ---- */
enum { E_LEFT, E_FOUND, E_REFUSED, E_ERROR, E_PICTURE, E_DOWN, E_UP, E_SCREEN, E_END };
struct ev { int what, v, gen; };
static int pipe_[2] = { -1, -1 };
static volatile int gen;		/* counts what was begun: words about an older one do not matter */
static volatile int listing;
static uint32_t finger[MANY + 3];
static volatile int fingers;
static int unknown;			/* no list yet (first time, or fingers from a test): the sensor's program is asked once */

static void
post(int what, int v)
{
	const struct ev e = { what, v, gen };
	(void)!write(pipe_[1], &e, sizeof(e));
}

static void
heard(const struct msg *m)
{
	switch (m->type) {
	case -1: post(E_ERROR, m->a); break;
	case 1: if (m->a > 0 && m->a != 1101) post(E_PICTURE, m->a); break;
	case 3: post(E_LEFT, m->c); break;
	case 5:
#ifndef __APPLE__
		if (getenv("SIMFOUND")) {
			post(E_FOUND, 0);
			break;
		}
#endif
		post(m->a != 0 || m->b != 0 ? E_FOUND : E_REFUSED, (int)(m->b ? m->b : m->a));
		break;
	case 7: post(E_DOWN, 0); break;
	case 8: post(E_UP, 0); break;
	case 11:
		if (listing && m->b != 0 && fingers < (int)(sizeof(finger) / sizeof(finger[0])))
			finger[fingers++] = (uint32_t)m->b;
		break;
	}
}

static void screen(void) { post(E_SCREEN, 0); }
static void ended(int sig) { (void)sig; post(E_END, 0); }

/* ---- the sensor ---- */
#define CORE(name)	elf_sym(l.e, "_ZN6goodix15FingerprintCore" name)
static struct lib l;
static const char *dir, *state_file, *hal_file;
static int up, broken, touches;		/* the sensor runs; it does not want to; touch.c listens */
static int looking, adding = -1;	/* adding: the connection that asked */
static int asked = -1;			/* an app waits for a finger: the connection */
static unsigned char context[16];	/* and what for */
static int tries, refused, blocked = -1, troubles, gk;
static int64_t again_at = -1, heard_at, steady_at = -1;
static uint64_t (*pre)(void *);
static int (*enroll)(void *, const void *, unsigned, unsigned), (*after)(void *), (*look)(void *, uint64_t, unsigned), (*cancel)(void *, int), (*removes)(void *, unsigned, unsigned);

static void
path(char *b, size_t n, const char *name)
{
	snprintf(b, n, "%s/%s", dir, name);
}

static int
there(const char *name)
{
	char p[300];
	path(p, sizeof(p), name);
	return access(p, F_OK) == 0;
}

/* the fingers' numbers, also for when the sensor does not run */
static void
list(void)
{
	char p[300];
	FILE *f;
	path(p, sizeof(p), "fingers");
	if (!up) {
		fingers = 0;
		f = fopen(p, "r");
		unsigned v;
		while (f && fingers < MANY && fscanf(f, "%u", &v) == 1)
			finger[fingers++] = v;
		unknown = f == NULL;
		if (f)
			fclose(f);
		return;
	}
	unknown = fingers = 0;
	listing = 1;
	lib_group(&l);
	listing = 0;
#ifndef __APPLE__
	if (getenv("SIMFINGER") && fingers == 0)
		finger[fingers++] = 7;
#endif
	if ((f = fopen(p, "w")) != NULL) {
		for (int i = 0; i < fingers; i++)
			fprintf(f, "%u\n", finger[i]);
		fclose(f);
	}
}

/* how often it was started since the phone was: a library that takes us down each time must not do so for ever */
static int
count_start(int reset)
{
	char p[300];
	long long boot = 0, was = 0;
	int n = 0;
#ifdef __APPLE__
	struct timeval t = { 0, 0 };
	size_t s = sizeof(t);
	(void)sysctlbyname("kern.boottime", &t, &s, NULL, 0);
	boot = t.tv_sec / 100;			/* it moves a little with the clock */
#endif
	path(p, sizeof(p), "starts");
	FILE *f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%lld %d", &was, &n) != 2 || was / 10 != boot / 10)
			n = 0;
		fclose(f);
	}
	n = reset ? 0 : n + 1;
	if ((f = fopen(p, "w")) != NULL) {
		fprintf(f, "%lld %d\n", boot, n);
		fclose(f);
	}
	return n;
}

static int
start(void)
{
	if (up)
		return 1;
	if (broken)
		return 0;
	if (count_start(0) > 4) {
		say("the sensor's library took us down four times since the phone started: not again before a restart");
		broken = 1;
		return 0;
	}
	const int64_t t = now_ms();
	alarm(60);
	const int r = lib_start(dir, state_file, hal_file, 1, &l);
	if (r == 0 && l.c) {
		up = 1;
		lib_tell = heard;
		list();
		pre = (uint64_t (*)(void *))CORE("9preEnrollEv");
		enroll = (int (*)(void *, const void *, unsigned, unsigned))CORE("6enrollEPKvjj");
		after = (int (*)(void *))CORE("10postEnrollEv");
		look = (int (*)(void *, uint64_t, unsigned))CORE("12authenticateEmj");
		cancel = (int (*)(void *, int))CORE("6cancelEb");
		removes = (int (*)(void *, unsigned, unsigned))CORE("6removeEjj");
		if (!touches) {
			touch_screen = screen;
			touches = touch_open() == 0;
		}
	}
	alarm(0);
	if (!up || !pre || !enroll || !after || !look || !cancel || !removes || !touches) {
		say("the sensor did not start (%d)%s", r, touches || !up ? "" : ": this kernel has no light for it");
		broken = 1;
		return 0;
	}
	stage = "serving";
	steady_at = t + 60000;
	say("the sensor runs after %lld ms, %d finger%s", (long long)(now_ms() - t), fingers, fingers == 1 ? "" : "s");
	return 1;
}

static int face, face_next;		/* what the ring shows; what it shall show when the sensor stops next, instead of nothing */

static void
show(int what)
{
	if (what == face)
		return;
	face = what;
	tell_ring((uint64_t)what | 720ull << 8 | (uint64_t)where << 24 | 140ull << 40);
}

/* the ring; the display may be busy for a moment */
static int
ring(void)
{
	touch_bare = glass_there();
	for (int i = 0; i < 12; i++) {
		(void)touch_arm(720, where, 140);
		usleep(30000);
		if (touch_shown()) {
			show(WAITS);
			return 1;
		}
	}
	return 0;
}

static void
stop(void)
{
	gen++;
	(void)touch_arm(0, 0, 0);
	(void)cancel(l.core, 1);
	dev_post(5);				/* a finger still there says nothing when the ring goes */
	dev_rest = 1;
	looking = 0;
	show(face_next);
	face_next = NOTHING;
}

static int
may_look(void)
{
	if (!want_now() || fingers == 0 || adding >= 0 || there("disabled"))
		return 0;
	const struct pass p = pass_now();
	return p.set && p.locked && p.ok > 0 && p.fails < 5 && p.backoff == 0 && p.ok != blocked;
}

/* the same for an app: the phone is open then, but the passcode was given */
static int
may_ask(void)
{
	if (asked < 0 || broken || fingers == 0 || adding >= 0 || there("disabled"))
		return 0;
	const struct pass p = pass_now();
	return p.set && p.ok > 0 && p.fails < 5 && p.backoff == 0 && p.ok != blocked;
}

/* what should be, and is it? */
static void
settle(void)
{
	again_at = -1;
	const int should = may_look() || may_ask();
	if (!should && looking)
		stop();
	else if (!should && adding < 0 && face != KNOWN)
		show(NOTHING);
	if (!should || looking || !start())
		return;
	gen++;
	dev_rest = 0;
	const int r = look(l.core, 0, 0);
	if (r == 0 && ring()) {
		looking = 1;
		return;
	}
	stop();
	if (++troubles <= 20)
		again_at = now_ms() + 400;
	else
		say("no ring: %d, %s", r, touch_state());
}

static void __attribute__((format(printf, 2, 3)))
answer(int fd, const char *f, ...)
{
	char b[200];
	va_list a;
	va_start(a, f);
	const int n = vsnprintf(b, sizeof(b), f, a);
	va_end(a);
	if (fd >= 0 && n > 0)
		(void)!write(fd, b, (size_t)(n < (int)sizeof(b) ? n : (int)sizeof(b) - 1));
}

/* the app's question is over; WHY: without a finger */
static void
asked_end(const char *why)
{
	if (asked < 0)
		return;
	if (why)
		answer(asked, "error %s\n", why);
	close(asked);
	asked = -1;
}

/* ---- adding one ---- */
static void
add_end(const char *why)
{
	const int fd = adding;
	if (fd < 0)
		return;
	if (why) {
		stop();
		answer(fd, "error %s\n", why);
		say("no finger added: %s", why);
	} else {
		gen++;
		(void)touch_arm(0, 0, 0);
		(void)after(l.core);
		dev_post(5);
		dev_rest = 1;
		show(KNOWN);
		list();
		say("finger added, %d now", fingers);
		answer(fd, "ok\n");
	}
	close(fd);
	adding = -1;
	again_at = now_ms() + 300;
}

static int
add_round(void)
{
	uint8_t token[69];
	const uint64_t challenge = pre(l.core);
	if (gk_token(challenge, token))
		return -1;
	gen++;
	dev_rest = 0;
	const int r = enroll(l.core, token, 0, 120);
	memset(token, 0, sizeof(token));
	if (r)
		return r;
	heard_at = now_ms();
	answer(adding, "left %d %d\n", TOUCHES, TOUCHES);
	return ring() ? 0 : -2;
}

static void
add_begin(int fd)
{
	char p[300];
	const char *why = NULL;
	if (adding >= 0)
		why = "A finger is being added already.";
	else if (!pass_now().set)
		why = "Set a passcode first: Settings > Touch ID & Passcode.";
	else if (fingers >= MANY)
		why = "There are five fingers already. Remove one first.";
	if (why) {
		answer(fd, "error %s\n", why);
		close(fd);
		return;
	}
	answer(fd, "starting\n");
	if (looking)
		stop();
	if (!start()) {
		answer(fd, "error The sensor does not start. Restart the phone and try again.\n");
		close(fd);
		return;
	}
	path(p, sizeof(p), "gk");
	adding = fd;
	tries = 0;
	if (!gk && gk_open(dir, p)) {
		add_end("The phone's security chip did not answer. Restart the phone and try again.");
		return;
	}
	gk = 1;
	const int r = add_round();
	if (r)
		add_end(r == -2 ? "The ring could not be shown." : "The phone's security chip refused. Restart the phone and try again.");
}

static void
event(const struct ev *e)
{
	if (e->what == E_SCREEN) {
		tell_ios(LOOK);
		if (adding >= 0 && screen_off())
			add_end("The screen went off.");
		if (asked >= 0 && screen_off()) {
			asked_end("The screen went off.");
			settle();
		}
		return;
	}
	if (e->gen != gen)
		return;
	if ((adding >= 0 || looking) && (e->what == E_DOWN || e->what == E_UP))
		show(e->what == E_DOWN ? TOUCHED : WAITS);
	if (asked >= 0 && looking && (e->what == E_DOWN || e->what == E_UP))
		answer(asked, e->what == E_DOWN ? "down\n" : "up\n");
	if (adding >= 0) {
		heard_at = now_ms();
		switch (e->what) {
		case E_LEFT:
			answer(adding, "left %d %d\n", e->v, TOUCHES);
			if (e->v == 0)
				add_end(NULL);
			break;
		case E_DOWN: answer(adding, "down\n"); break;
		case E_UP: answer(adding, "up\n"); break;
		case E_PICTURE: answer(adding, "hint %s\n", e->v == 1001 ? "same" : e->v == 1 ? "part" : "poor"); break;
		case E_ERROR:
			if (e->v == 5)			/* our own cancel */
				break;
			/* it gives up after a few pictures in a row that are of no use: from the start again */
			stop();
			dev_rest = 0;
			if (++tries < 4) {
				answer(adding, "anew\n");
				usleep(300000);
				if (add_round() == 0)
					break;
			}
			add_end("Too many pictures were of no use. Clean the screen and the finger, and try again.");
			break;
		}
		return;
	}
	if (!looking)
		return;
	switch (e->what) {
	case E_FOUND: {
		const int lock = may_look();
		int r = 0;
		if (lock && (r = unlock()) == 0)
			tell_ios(MATCH);
		if (may_ask()) {
			const int a = acm_match(context);
			say("found, for an app%s%s", a ? ": " : "", a ? strerror(a) : "");
			if (a == 0)
				answer(asked, "found %u\nok\n", (unsigned)e->v);
			asked_end(a ? strerror(a) : NULL);
			r = lock ? r : a;
		}
		face_next = r ? NOTHING : KNOWN;
		if (lock)
			say("found%s%s", r ? ", not unlocked: " : "", r ? strerror(r) : "");
		stop();
		refused = troubles = 0;
		again_at = now_ms() + 2000;		/* still locked then? */
		break;
	}
	case E_REFUSED:
		face_next = REFUSED;
		stop();
		if (++refused >= MANY) {
			refused = 0;
			blocked = pass_now().ok;
			say("five fingers refused: the passcode is needed");
			asked_end("Too many wrong fingers.");
		} else {
			say("refused (%d)", refused);
			if (asked >= 0)
				answer(asked, "no\n");
		}
		again_at = now_ms() + 300;
		break;
	case E_ERROR:
		if (e->v == 5)
			break;
		say("the library says error %d", e->v);
		stop();
		if (++troubles <= 20)
			again_at = now_ms() + 1000;
		break;
	}
}

/* ---- the app's side ---- */
static void
request(int fd)
{
	char b[100];
	size_t n = 0;
	ssize_t r;
	const struct timeval tv = { .tv_sec = 2 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	while (n < sizeof(b) - 1 && (r = read(fd, b + n, sizeof(b) - 1 - n)) > 0) {
		n += (size_t)r;
		if (memchr(b, '\n', n))
			break;
	}
	b[n] = 0;
	b[strcspn(b, "\n")] = 0;
	char p[300];
	path(p, sizeof(p), "disabled");
	if (!strcmp(b, "add")) {
		add_begin(fd);
		return;
	}
	if (!strncmp(b, "match ", 6) && strlen(b + 6) == 32 && strspn(b + 6, "0123456789abcdef") == 32) {
		asked_end("Another app asks now.");
		for (int i = 0; i < 16; i++) {
			unsigned v = 0;
			(void)sscanf(b + 6 + 2 * i, "%2x", &v);
			context[i] = (unsigned char)v;
		}
		asked = fd;
		troubles = 0;
		if (!may_ask())
			asked_end("Not now: the passcode is needed.");
		else if (!looking)
			settle();
		return;
	}
	if (!strcmp(b, "status")) {
		answer(fd, "passcode=%d\non=%d\nsensor=%s\n", pass_now().set, !there("disabled"), broken ? "broken" : "ok");
		for (int i = 0; i < fingers; i++)
			answer(fd, "finger=%u\n", finger[i]);
		answer(fd, "ok\n");
	} else if (!strcmp(b, "on") || !strcmp(b, "off")) {
		const int off = !strcmp(b, "off"), f = off ? open(p, O_WRONLY | O_CREAT, 0600) : -1;
		if (off ? f < 0 : unlink(p) != 0 && errno != ENOENT)
			answer(fd, "error %s\n", strerror(errno));
		else
			answer(fd, "ok\n");
		if (f >= 0)
			close(f);
		settle();
	} else if (!strcmp(b, "cancel")) {
		if (adding >= 0)
			add_end("Cancelled.");
		answer(fd, "ok\n");
	} else if (!strncmp(b, "remove ", 7)) {
		const unsigned id = (unsigned)strtoul(b + 7, NULL, 10);
		int known = 0;
		for (int i = 0; i < fingers; i++)
			known |= finger[i] == id;
		if (looking)
			stop();
		if (!known || id == 0 || adding >= 0)
			answer(fd, "error There is no such finger.\n");
		else if (!start())
			answer(fd, "error The sensor does not start. Restart the phone and try again.\n");
		else {
			const int e = removes(l.core, 0, id), was = fingers;
			list();
			say("finger removed: %d, %d left", e, fingers);
			answer(fd, fingers < was ? "ok\n" : "error It was not removed.\n");
		}
		settle();
	} else
		answer(fd, "error what?\n");
	close(fd);
}

static int
socket_at(struct sockaddr_un *a)
{
	memset(a, 0, sizeof(*a));
	a->sun_family = AF_UNIX;
	snprintf(a->sun_path, sizeof(a->sun_path), "%s/sock", dir ? dir : DIR_);
	return socket(AF_UNIX, SOCK_STREAM, 0);
}

int
lock_folder(const char *folder)
{
	char p[300];
	snprintf(p, sizeof(p), "%s/lock", folder);
	const int f = open(p, O_RDWR | O_CREAT, 0600);	/* stays open: ours until the end */
	for (int i = 0; f >= 0 && i < 50; i++) {
		if (flock(f, LOCK_EX | LOCK_NB) == 0)
			return 0;
		usleep(100000);
	}
	return -1;
}

int
serve_ios(const char *folder, const char *state, const char *hal)
{
	struct sockaddr_un a;
	struct stat st;
	char p[300];
	dir = folder;
	state_file = state;
	hal_file = hal;
	signal(SIGPIPE, SIG_IGN);
	/* a test by hand (fp-start.sh) has the sensor: wait, but not for a forgotten one */
	path(p, sizeof(p), "hold");
	while (stat(p, &st) == 0 && time(NULL) - st.st_mtime < 900)
		sleep(2);
	if (!there("hal.so")) {
		say("no library in %s: nothing to do (finger-install.sh)", dir);
		for (;;)
			sleep(3600);
	}
	if (lock_folder(dir))
		return say("another relish-fpd has the sensor"), 1;
	host_quiet = !there("verbose");
	host_verbose = !host_quiet;
	dev_rest = 1;
	if (pipe(pipe_))
		return 1;
	(void)fcntl(pipe_[1], F_SETFL, O_NONBLOCK);
	struct sigaction s = { .sa_handler = ended };
	sigaction(SIGTERM, &s, NULL);
	sigaction(SIGINT, &s, NULL);
	const int ls = socket_at(&a);
	(void)unlink(a.sun_path);
	if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || chmod(a.sun_path, 0600) != 0 || listen(ls, 4) != 0)
		return say("%s: %s", a.sun_path, strerror(errno)), 1;
	list();
	want_open();
	say("waiting, %d finger%s%s", fingers, fingers == 1 ? "" : "s", there("disabled") ? ", turned off" : "");
	tell_ios(LOOK);
	again_at = now_ms() + 1000;
	for (;;) {
		static int told = -1;
		static uint32_t told_sum;
		const int may = fingers > 0 && !broken && !there("disabled");
		uint32_t sum = (uint32_t)fingers;
		for (int i = 0; i < fingers; i++)
			sum = sum * 31 + finger[i];
		if (may != told || sum != told_sum) {
			told = may;
			told_sum = sum;
			tell_apps(may);
		}
		struct pollfd f[5] = { { pipe_[0], POLLIN, 0 }, { ls, POLLIN, 0 }, { want_fd, POLLIN, 0 }, { adding, POLLIN, 0 }, { asked, POLLIN, 0 } };
		int64_t until = again_at;
		if (steady_at >= 0 && (until < 0 || steady_at < until))
			until = steady_at;
		if (adding >= 0 && (until < 0 || heard_at + 60000 < until))
			until = heard_at + 60000;
		/* the passcode's first use after a start has no message of its own */
		const int early = !up && !broken && (fingers > 0 || unknown) && !there("disabled");
		if (early && (until < 0 || now_ms() + 5000 < until))
			until = now_ms() + 5000;
		const int64_t wait = until < 0 ? -1 : until > now_ms() ? until - now_ms() : 0;
		const int n = poll(f, 5, (int)wait);
		if (n < 0 && errno != EINTR)
			return 1;
		const int64_t t = now_ms();
		if (n > 0 && (f[0].revents & POLLIN)) {
			struct ev e;
			if (read(pipe_[0], &e, sizeof(e)) == (ssize_t)sizeof(e)) {
				if (e.what == E_END)
					break;
				event(&e);
			}
			continue;			/* these first, all of them */
		}
		if (n > 0 && (f[2].revents & POLLIN)) {
			int token;
			(void)!read(want_fd, &token, sizeof(token));
			troubles = 0;
			settle();
		}
		if (n > 0 && f[3].revents && adding == f[3].fd) {	/* who asked is gone */
			char c;
			if (read(adding, &c, 1) <= 0)
				add_end("The app was closed.");
		}
		if (n > 0 && f[4].revents && asked == f[4].fd) {
			char c;
			if (read(asked, &c, 1) <= 0) {
				asked_end(NULL);
				settle();
			}
		}
		if (n > 0 && (f[1].revents & POLLIN)) {
			const int c = accept(ls, NULL, NULL);
			if (c >= 0)
				request(c);
		}
		if (adding >= 0 && t >= heard_at + 60000)
			add_end("No finger for a minute.");
		if (steady_at >= 0 && t >= steady_at) {
			steady_at = -1;
			(void)count_start(1);
		}
		if (early && pass_now().ok > 0 && start())
			settle();
		if (again_at >= 0 && t >= again_at)
			settle();
	}
	say("told to end");
	alarm(20);
	if (adding >= 0)
		add_end("The fingerprint helper was stopped.");
	asked_end("The fingerprint helper was stopped.");
	if (up) {
		stop();
		(void)count_start(1);
		lib_stop(&l);
	}
	(void)touch_arm(0, 0, 0);
	dev_off();
	qsee_close();
	fflush(stdout);
	_exit(0);
}

/* asks the job and passes on what it says, until either side is gone */
int
ask(int n, char **words)
{
	struct sockaddr_un a;
	char b[512];
	const int s = socket_at(&a);
	signal(SIGPIPE, SIG_DFL);
	if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
		printf("error The fingerprint helper is not running. Restart the phone.\n");
		return 0;
	}
	snprintf(b, sizeof(b), "%s%s%s\n", words[0], n > 1 ? " " : "", n > 1 ? words[1] : "");
	(void)!write(s, b, strlen(b));
	struct stat st;
	const int both = fstat(1, &st) == 0 && S_ISSOCK(st.st_mode);
	for (;;) {
		struct pollfd f[2] = { { s, POLLIN, 0 }, { both ? 1 : -1, POLLIN, 0 } };
		if (poll(f, 2, -1) < 0)
			return 1;
		if (f[0].revents) {
			const ssize_t r = read(s, b, sizeof(b));
			if (r <= 0)
				return 0;
			(void)!write(1, b, (size_t)r);
		} else if (f[1].revents) {
			const ssize_t r = recv(1, b, 1, MSG_DONTWAIT);
			if (r == 0 || (r < 0 && errno != EAGAIN))
				return 0;			/* the app left; closing tells the job */
		}
	}
}
