/*
 * relish-fpd: runs the phone's own fingerprint library (OnePlus's, for Android) in iOS. For now it starts the sensor, says what came of it and ends.
 *	relish-fpd [-v] FOLDER [add|other|mine [Y]]	tests, by hand
 *	relish-fpd FOLDER serve				the job org.relish.fpd: the lock screen and the Relish app (serve.c)
 *	relish-fpd ask status|on|off|add|cancel|remove ID	asks that job
 * add: then a finger is added (the ring on the screen shows where; lift it and put it down again until nothing is left to do) and looked for four times.
 * FOLDER (/var/local/fp): hal.so (the library), libdrmfs.so (Qualcomm's file service), image/ (the program for TrustZone), root/ (the files they ask for:
 * root/mnt/vendor/persist/data with a copy of the factory's calibration). All of these come from the phone itself. Project Relish, MIT.
 */
#include "elf.h"
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#endif

static volatile sig_atomic_t dying;
const char *stage = "start";
void (*lib_tell)(const struct msg *m);

static void
crash(int sig, siginfo_t *si, void *ctx)
{
	char w[300];
	if (dying++)
		_exit(87);
	uint64_t pc, lr, fp;
#ifdef __APPLE__
	const ucontext_t *u = ctx;
	pc = u->uc_mcontext->__ss.__pc, lr = u->uc_mcontext->__ss.__lr, fp = u->uc_mcontext->__ss.__fp;
#else
	const ucontext_t *u = ctx;
	pc = u->uc_mcontext.pc, lr = u->uc_mcontext.regs[30], fp = u->uc_mcontext.regs[29];
#endif
	if (sig == SIGALRM)
		printf("TOO LONG in \"%s\"\n", stage);
	else
		printf("CRASH in \"%s\": signal %d, address %p\n", stage, sig, si->si_addr);
	printf("  at   %s\n  from %s\n", elf_where((void *)pc, w, sizeof(w)), elf_where((void *)lr, (char[300]){ 0 }, 300));
	for (int i = 0; i < 14 && fp > 0x10000 && !(fp & 7); i++) {
		const uint64_t *f = (const uint64_t *)fp;
		printf("       %s\n", elf_where((void *)f[1], w, sizeof(w)));
		if (f[0] <= fp || f[0] - fp > 1 << 20)
			break;
		fp = f[0];
	}
	qsee_print_log(0);
	(void)touch_arm(0, 0, 0);
	dev_off();
	fflush(stdout);
	_exit(87);
}

/* the library keeps values in x18, which Apple's systems overwrite unless the program asks (an entitlement) */
static int
x18_stays(void)
{
	uint64_t v;
	const struct timespec t = { 0, 3000000 };
	int ok = 1;
	for (int i = 0; i < 5; i++) {
		__asm__ volatile ("mov x18, %0" : : "r"(0x1234567800ull + (unsigned)i));
		nanosleep(&t, NULL);
		__asm__ volatile ("mov %0, x18" : "=r"(v) : : );
		ok &= v == 0x1234567800ull + (unsigned)i;
	}
	return ok;
}

/* what the library tells: type, then its union at the third word */
static volatile int left = -1, added, checked, matched, error, poor;
static void
notify(const struct msg *m)
{
	switch (m->type) {
	case -1: error = m->a; host_log(6, "library:", "error %d", m->a); break;
	case 1: poor |= m->a >= 1 && m->a <= 5; host_log(4, "library:", "%s (%d)", m->a == 0 ? "a good picture" : m->a == 1 ? "only a part of the finger" : m->a == 2 ? "not enough" :
	    m->a == 3 ? "the sensor is dirty" : m->a == 4 ? "too slow" : m->a == 5 ? "too fast" : "picture", m->a); break;
	case 3: left = m->c; added = m->c == 0; printf("ADDING: %d to go (finger %x of %x)\n", m->c, m->b, m->a); break;
	case 5: matched += m->a != 0 || m->b != 0; checked++; printf(m->a || m->b ? "MATCH: finger %x of %x\n" : "NO MATCH\n", m->b, m->a); break;
	default: host_log(4, "library:", "message %d: %d, %d, %d", m->type, m->a, m->b, m->c); break;
	}
	fflush(stdout);
}

/* until what() or for so many seconds */
static int wait_added(void) { return added || error; }
static int wait_checked(void) { return checked >= 4; }
static void
wait_for(int (*what)(void), int seconds)
{
	for (int i = 0; i < seconds * 10 && !what(); i++) {
		usleep(100000);
		if (i % 20 == 19)
			qsee_print_log(0);
	}
	qsee_print_log(0);
}

static void
hex(const char *what, const void *p, size_t n)
{
	const uint8_t *b = p;
	printf("%s", what);
	for (size_t i = 0; i < n; i++)
		printf("%s%02x", i % 4 ? "" : " ", b[i]);
	printf("\n");
	fflush(stdout);
}

/* add a finger, then look for it */
#define CORE(name)	elf_sym(e, "_ZN6goodix15FingerprintCore" name)
/* the middle of the sensor on the 1440x3120 panel: what OnePlus's library for this phone tells the sensor's program (calculateMask) */
int where = 2436;
static void
try_finger(struct elf *e, void *core, const char *folder)
{
	char file[300];
	uint8_t token[69];
	uint64_t (*pre)(void *) = (uint64_t (*)(void *))CORE("9preEnrollEv");
	int (*enroll)(void *, const void *, unsigned, unsigned) = (int (*)(void *, const void *, unsigned, unsigned))CORE("6enrollEPKvjj");
	int (*post)(void *) = (int (*)(void *))CORE("10postEnrollEv");
	int (*look)(void *, uint64_t, unsigned) = (int (*)(void *, uint64_t, unsigned))CORE("12authenticateEmj");
	int (*cancel)(void *, int) = (int (*)(void *, int))CORE("6cancelEb");
	if (!pre || !enroll || !look || !cancel) {
		printf("NOT TRIED: this library is another one\n");
		return;
	}
	/* the light by itself first: it shows even if what follows does not work */
	stage = "the light";
	if (touch_open() || touch_arm(720, where, 140))
		return;
	sleep(2);
	(void)touch_light(1500);
	sleep(3);
	printf("light: %s\n", touch_state());
	stage = "the gatekeeper";
	snprintf(file, sizeof(file), "%s/gk", folder);
	if (gk_open(folder, file)) {
		qsee_print_log(0);
		printf("NOT TRIED: no gatekeeper\n");
		return;
	}
	/* the library ends after a few useless pictures in a row; then once more from the start */
	for (int try = 0; try < 4 && !added; try++) {
		const uint64_t challenge = pre(core);
		if (gk_token(challenge, token)) {
			qsee_print_log(0);
			printf("NOT TRIED: no token\n");
			return;
		}
		stage = "adding a finger";
		error = 0;
		const int r = enroll(core, token, 0, 120);
		qsee_print_log(0);
		if (r) {
			printf("NOT ADDED: the library says %d\n", r);
			return;
		}
		printf(try ? "\n>>> ONCE MORE FROM THE START (%d of 4): MOVE THE FINGER A LITTLE EACH TIME <<<\n\n" :
		    "\n>>> PUT A FINGER ON THE RING, HOLD IT UNTIL THE NEXT \"ADDING\", LIFT IT, MOVE IT A LITTLE, AGAIN <<<\n\n", try + 1);
		fflush(stdout);
		wait_for(wait_added, 100);
		if (!added) {
			const int why = error;
			(void)cancel(core, 1);
			usleep(300000);
			printf("NOT ADDED: %d to go, error %d; light: %s\n", left, why, touch_state());
		}
	}
	if (!added)
		return;
	if (post)
		(void)post(core);
	printf("FINGER ADDED\n\n>>> NOW FOUR TOUCHES: TWO WITH THAT FINGER, TWO WITH ANOTHER (40 seconds) <<<\n\n");
	stage = "looking for a finger";
	for (int i = 0; i < 4; i++) {
		const int was = checked;
		error = 0;
		if (checked >= 4 || look(core, 0, 0))
			break;
		for (int k = 0; k < 120 && checked == was && !error; k++)
			usleep(100000);
		qsee_print_log(0);
	}
	wait_for(wait_checked, 1);
	(void)cancel(core, 1);
	printf("LOOKED %d TIMES, FOUND IT %d TIMES; light: %s\n", checked, matched, touch_state());
}

/* the fingers kept from before: four clear pictures of fingers that were never added (all must be refused), or two of the added one.
 * The ring is there only while a touch is waited for. */
static void
check_finger(struct elf *e, void *core, int mine)
{
	int (*look)(void *, uint64_t, unsigned) = (int (*)(void *, uint64_t, unsigned))CORE("12authenticateEmj");
	int (*cancel)(void *, int) = (int (*)(void *, int))CORE("6cancelEb");
	const int want = mine ? 2 : 4;
	int found = 0, refused = 0, unclear = 0;
	if (!look || !cancel) {
		printf("NOT TRIED: this library is another one\n");
		return;
	}
	stage = "checking fingers";
	if (touch_open())
		return;
	for (int i = 0; i < want + 4 && found + refused < want; i++) {
		const int was = checked, had = matched;
		error = poor = 0;
		const int x = look(core, 0, 0);
		if (x || touch_arm(720, where, 140)) {
			printf("NOT LOOKED: the library says %d\n", x);
			break;
		}
		printf(">>> TOUCH THE RING NOW: %s\n", mine ? "the finger you ADDED" : "any finger you did NOT add");
		fflush(stdout);
		for (int k = 0; k < 200 && checked == was && !error; k++)
			usleep(100000);
		if (matched > had)
			found++, printf("RESULT: FOUND%s\n", mine ? ", right" : ", WRONG");
		else if (checked == was || poor)
			unclear++, printf("RESULT: does not count (%s), once more\n", checked == was ? "no touch seen" : "the picture was poor");
		else
			refused++, printf("RESULT: REFUSED%s\n", mine ? ", WRONG" : ", right");
		printf("    lift the finger and wait for the ring\n");
		fflush(stdout);
		qsee_print_log(0);
		(void)cancel(core, 1);
		(void)touch_arm(0, 0, 0);
		dev_post(5);						/* "off" with the finger still down says nothing, and the library would keep "lit" for the next one */
		sleep(3);
	}
	printf("CHECKED, %s: %d found, %d refused, %d unclear: %s\n", mine ? "the added finger" : "other fingers", found, refused, unclear,
	    (mine ? found : refused) == want ? "GOOD" : "NOT GOOD");
}

/* TrustZone, its file service, the library and the sensor. 0: good; l->c: the library is there, good or not */
int
lib_start(const char *folder, const char *state, const char *hal, int rpmb, struct lib *l)
{
	static char fs[300];
	memset(l, 0, sizeof(*l));
	snprintf(fs, sizeof(fs), "%s/libdrmfs.so", folder);
	static const char *const dirs[] = { "/data/vendor/fingerprint", "/data/vendor_de/0/fpdata", "/data/vendor/tzstorage", "/data/misc/qsee",
	    "/mnt/vendor/persist/data", "/data/system/users/0/fpdata", "/data/gf_data" };
	int (*mk)(const char *, unsigned) = (int (*)(const char *, unsigned))host_lookup("mkdir");
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		(void)mk(dirs[i], 0700);
	int (*prop)(const char *, const char *) = (int (*)(const char *, const char *))host_lookup("property_set");
	(void)prop("vendor.sys.listeners.registered", "true");
	(void)prop("ro.boot.vbmeta.device_state", "unlocked");		/* as it is: the factory left a calibration for each case */

	stage = "TrustZone";
	if (qsee_open(state))
		return printf("no way to TrustZone: %s\n", strerror(errno)), -1;
	stage = "the file service";
	struct elf *f = elf_open(fs, host_lookup);
	if (f) {
		int (*a)(int) = (int (*)(int))elf_sym(f, "fs_start"), (*b)(int) = (int (*)(int))elf_sym(f, "gpfs_start");
		const int ra = a ? a(10) : -1, rb = b ? b(0x7000) : -1;
		printf("file services: %s, %s\n", ra ? "NO" : "yes", rb ? "NO" : "yes");
	} else {
		printf("no file service: %s\n", elf_error());
	}
	if (rpmb) {							/* the gatekeeper keeps its passwords in the flash's protected memory */
		stage = "the protected memory";
		const int sg = ((int (*)(const char *, int, int))host_lookup("open"))("/dev/block/bootdevice", 1 | 0100, 0600);
		close(sg);
		snprintf(fs, sizeof(fs), "%s/root/dev/sg0", folder);
		close(open(fs, O_WRONLY | O_CREAT, 0600));
		snprintf(fs, sizeof(fs), "%s/librpmb.so", folder);
		elf_partly = 1;
		struct elf *p = elf_open(fs, host_lookup);
		elf_partly = 0;
		int (*a)(void) = p ? (int (*)(void))elf_sym(p, "rpmb_init_service") : NULL;
		int (*b)(int) = p ? (int (*)(int))elf_sym(p, "rpmb_start") : NULL;
		printf("protected memory: %s\n", a && b && a() == 0 && b(0x2000) == 0 ? "yes" : p ? "NO" : elf_error());
	}
	stage = "the library";
	struct elf *e = elf_open(hal, host_lookup);
	if (!e) {
		printf("NOT LOADED: %s\n", elf_error());
		return -1;
	}
	void (*make)(void *) = (void (*)(void *))elf_sym(e, "_ZN6goodix13HalContextExtC1Ev");
	if (!make)
		make = (void (*)(void *))elf_sym(e, "_ZN6goodix13HalContextExtC2Ev");
	if (!make) {
		printf("NOT LOADED: this library has no goodix::HalContextExt\n");
		return -1;
	}
	printf("library loaded\n");
	uint64_t *const c = calloc(1, 0x1000);				/* goodix::HalContextExt, 0x138 bytes in the 7T Pro's */
	stage = "its start";
	make(c);
	l->e = e;
	l->c = c;
	return ((int (*)(void *))((uint64_t *)c[0])[2])(c);			/* init() */
}

void
lib_stop(struct lib *l)
{
	stage = "its end";
	((int (*)(void *))((uint64_t *)l->c[0])[3])(l->c);			/* deinit() */
}

/* the fingers of iOS's one user; after this message 11 has come for each */
void
lib_group(struct lib *l)
{
	void *q, *core = l->core = (void *)l->c[1];
	if (!core)
		return;
	if ((q = elf_sym(l->e, "_ZN6goodix15FingerprintCore9setNotifyEPFvPK18gf_fingerprint_msgE")) != NULL)
		((int (*)(void *, void *))q)(core, (void *)lib_tell);
	stage = "the group";
	if ((q = elf_sym(l->e, "_ZN6goodix15FingerprintCore14setActiveGroupEjPKc")) != NULL)
		(void)((int (*)(void *, unsigned, const char *))q)(core, 0, "/data/vendor_de/0/fpdata");
	stage = "the list of fingers";
	if ((q = elf_sym(l->e, "_ZN6goodix15FingerprintCore9enumerateEv")) != NULL)
		(void)((int (*)(void *))q)(core);
}

int
main(int argc, char **argv)
{
	static char root[300], img[300], hal[300], state[300];
	if (argc > 1 && !strcmp(argv[1], "-v"))
		host_verbose = 1, argv++, argc--;
	if (argc > 2 && !strcmp(argv[1], "ask"))
		return ask(argc - 2, argv + 2);
	const int serves = argc == 3 && !strcmp(argv[2], "serve");
	if (!serves && argc != 2 && !((argc == 3 || argc == 4) && (!strcmp(argv[2], "add") || !strcmp(argv[2], "other") || !strcmp(argv[2], "mine"))))
		return fprintf(stderr, "usage: relish-fpd [-v] FOLDER [add|other|mine [Y] | serve] | ask WORDS\n"), 2;
	const int add = argc >= 3 && !strcmp(argv[2], "add"), check = argc >= 3 && !add && !serves;
	if (argc == 4)
		where = atoi(argv[3]);
	snprintf(root, sizeof(root), "%s/root", argv[1]);
	snprintf(img, sizeof(img), "%s/image", argv[1]);
	snprintf(hal, sizeof(hal), "%s/hal.so", argv[1]);
	snprintf(state, sizeof(state), "%s/state", argv[1]);
	host_root = root;
	qsee_images = img;
	umask(077);
	struct sigaction s = { .sa_flags = SA_SIGINFO };
	s.sa_sigaction = crash;
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGTRAP, SIGALRM };
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &s, NULL);
	lib_tell = notify;
	if (serves)
		return serve_ios(argv[1], state, hal);
	if (lock_folder(argv[1]))
		return printf("another relish-fpd has the sensor\n"), 1;
	alarm(add ? 500 : check ? 260 : 90);
	printf("x18 %s\n", x18_stays() ? "stays" : "DOES NOT STAY: the entitlement com.apple.private.custom-x18-abi is missing or not obeyed");

	struct lib l;
	int bad = 1;
	const int r = lib_start(argv[1], state, hal, add, &l);
	if (!l.c)
		goto out;
	struct elf *const e = l.e;
	uint64_t *const c = l.c;
	qsee_print_log(0);
	hex("sensor info:", (uint8_t *)c + 0x38, 16);
	if (r) {
		const char *(*say)(int) = (const char *(*)(int))elf_sym(e, "gf_strerror");
		printf("NOT STARTED: %d %s\n", r, say ? say(r) : "");
	} else {
		printf("SENSOR STARTED\n");
		bad = 0;
		lib_group(&l);
		void *core = l.core;
		if (add && core)
			try_finger(e, core, argv[1]);
		if (check && core)
			check_finger(e, core, !strcmp(argv[2], "mine"));
		stage = "waiting";
		sleep(add ? 1 : 3);
		qsee_print_log(0);
	}
	stage = "its end";
	if (!r)							/* after a failed start it has tidied up itself */
		lib_stop(&l);
out:
	stage = "the end";
	qsee_print_log(0);
	if (add || check)
		(void)touch_arm(0, 0, 0);
	dev_off();
	qsee_close();
	printf("%s\n", bad ? "FP END: not working yet" : "FP END: the sensor started");
	fflush(stdout);
	_exit(bad);
}
