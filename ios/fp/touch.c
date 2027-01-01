/* Fingers on the sensor: the kernel (bsd/dev/sweet_fp.c) lights them and says when; here that becomes what Android's driver would send. MIT. */
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
void (*touch_screen)(void);
int touch_bare;
#ifdef __APPLE__
#include <sys/sysctl.h>
struct irqs { uint32_t n, edge, id[16], handle, pad; };
struct waits { uint32_t handle, us, fired, pad; };
#define PMEM_IRQS	_IOWR('P', 7, struct irqs)
#define PMEM_WAIT	_IOWR('P', 8, struct waits)
static int fd = -1;
static struct irqs q = { .n = 4, .edge = 15, .id = { 3000, 3001, 3002, 3003 } };

static void *
watch(void *p)
{
	static const struct { int event; const char *say; } what[3] = { { 4, "finger down" }, { 6, "lit" }, { 5, "finger gone" } };
	int first = 1;
	(void)p;
	for (;;) {
		struct waits w = { q.handle, 1000000, 0, 0 };
		if (ioctl(fd, PMEM_WAIT, &w)) {
			if (errno == EINTR)
				continue;
			return host_log(6, "touch", "%s", strerror(errno)), NULL;
		}
		if (first) {						/* the first answer is always "all": look once */
			first = 0;
			continue;
		}
		if ((w.fired & 8) && touch_screen)
			touch_screen();
		for (int i = 0; i < 3; i++) {
			if (w.fired >> i & 1) {
				host_log(4, "touch", "%s", what[i].say);
				dev_post(what[i].event);
			}
		}
	}
}

int
touch_open(void)
{
	char s[256];
	size_t n = sizeof(s);
	if (sysctlbyname("kern.sweet_fp", s, &n, NULL, 0))
		return host_log(6, "touch", "this kernel has no light for the sensor (kern.sweet_fp)"), -1;
	if ((fd = open("/dev/pmem", O_RDWR)) < 0 || ioctl(fd, PMEM_IRQS, &q))
		return host_log(6, "touch", "%s", strerror(errno)), -1;
	return host_thread(watch, NULL) ? 0 : -1;
}

int
touch_arm(int x, int y, int r)
{
	char s[64] = "off";
	if (r)
		snprintf(s, sizeof(s), "arm %d %d %d 00ffff%s", x, y, r, touch_bare ? " bare" : "");
	if (sysctlbyname("kern.sweet_fp", NULL, NULL, s, strlen(s)) == 0)
		return 0;
	return host_log(6, "touch", "%s: %s", s, strerror(errno)), -1;
}

int
touch_light(int ms)
{
	char s[32];
	snprintf(s, sizeof(s), "light %d", ms);
	return sysctlbyname("kern.sweet_fp", NULL, NULL, s, strlen(s));
}

const char *
touch_state(void)
{
	static char s[256];
	size_t n = sizeof(s);
	return sysctlbyname("kern.sweet_fp", s, &n, NULL, 0) ? "?" : s;
}

int
touch_shown(void)
{
	const char *s = touch_state();
	return strncmp(s, "armed, shown", 12) == 0 || strncmp(s, "armed, lit", 10) == 0;
}
#else		/* tests: a finger that comes and goes */
static void *
watch(void *p)
{
	(void)p;
	for (;;) {
		sleep(1);
		dev_post(4);
		usleep(60000);
		dev_post(6);
		usleep(500000);
		dev_post(5);
	}
	return NULL;
}
int touch_open(void) { return 0; }
int touch_arm(int x, int y, int r) { static int on; (void)x, (void)y; if (r && !on++) host_thread(watch, NULL); return 0; }
int touch_light(int ms) { (void)ms; return 0; }
const char *touch_state(void) { return "test"; }
int touch_shown(void) { return 1; }
#endif
