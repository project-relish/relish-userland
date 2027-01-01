/*
 * /dev/goodix_fp as OnePlus's library expects it: the sensor's power, its reset and its interrupt (three pins of the chip's south pin block), and the
 * events its kernel driver would send. The pictures themselves go over a bus that only TrustZone may use. Project Relish, MIT.
 */
#include "host.h"
#include "tz.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define PIN(n)	(0x03d00000ull + 0x1000ull * (n))	/* +0 control, +4 in and out, +8 interrupt, +12 it came */
#define POWER	101u
#define RESET	131u
#define IRQ	118u
#define OUT	(1u << 9)

static void wr(uint64_t r, uint32_t v) { if (tz_put(r, &v, 4)) host_log(6, "sensor", "pin register 0x%llx: %s", (unsigned long long)r, strerror(errno)); }
static uint32_t ctl0[2];
static int on;

static void
pin(unsigned n, int level)
{
	wr(PIN(n) + 4, level ? 2u : 0u);
	wr(PIN(n), OUT);				/* a plain output, no pull, 2 mA */
}

static void
power(int want)
{
	if (on == want)
		return;
	if (want) {
		ctl0[0] = tz_reg(PIN(POWER));
		ctl0[1] = tz_reg(PIN(RESET));
		pin(RESET, 0);
		pin(POWER, 1);
		usleep(10000);
	} else {
		pin(RESET, 0);
		pin(POWER, 0);
	}
	on = want;
	host_log(4, "sensor", "power %s", want ? "on" : "off");
}

static void
reset(void)
{
	power(1);
	pin(RESET, 0);
	usleep(5000);
	pin(RESET, 1);
	usleep(60000);
	host_log(4, "sensor", "reset, interrupt pin %u", tz_reg(PIN(IRQ) + 4) & 1);
}

/* ---- events ---- */
static pthread_mutex_t ev_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ev_c = PTHREAD_COND_INITIALIZER;
static int ev[32], ev_n;
void
dev_post(int what)
{
	pthread_mutex_lock(&ev_m);
	if (ev_n < 32)
		ev[ev_n++] = what;
	pthread_cond_signal(&ev_c);
	pthread_mutex_unlock(&ev_m);
}
int
dev_event(int *what, int timeout_ms)
{
	struct timeval v;
	gettimeofday(&v, NULL);
	const int64_t us = (int64_t)v.tv_usec + (int64_t)timeout_ms * 1000;
	const struct timespec t = { v.tv_sec + us / 1000000, us % 1000000 * 1000 };
	int e = 0;
	pthread_mutex_lock(&ev_m);
	while (ev_n == 0 && e == 0)
		e = pthread_cond_timedwait(&ev_c, &ev_m, &t);
	const int got = ev_n > 0;
	if (got) {
		*what = ev[0];
		memmove(ev, ev + 1, (size_t)--ev_n * sizeof(ev[0]));
	}
	pthread_mutex_unlock(&ev_m);
	return got;
}

/* the pin block remembers a rising edge; nobody is interrupted, we look every 2 ms while the library wants to know */
static volatile int irq_on, irq_run;
volatile int dev_rest;
static unsigned irqs;
static void *
irq_watch(void *p)
{
	(void)p;
	for (;;) {
		if (dev_rest) {
			usleep(300000);
			continue;
		}
		usleep(irq_on ? 2000 : 20000);
		if (!irq_on || !(tz_reg(PIN(IRQ) + 12) & 1))
			continue;
		wr(PIN(IRQ) + 12, 0);
		irqs++;
		if (host_verbose)
			host_log(3, "sensor", "interrupt %u", irqs);
		dev_post(1);
	}
	return NULL;
}
static void
irq(int want)
{
	if (want && !irq_run) {
		irq_run = 1;
		wr(PIN(IRQ) + 8, 7u << 5 | 1u << 4 | 1u << 2 | 1u << 1);	/* to no processor, remembered, rising edge */
		wr(PIN(IRQ) + 12, 0);
		host_thread(irq_watch, NULL);
	}
	irq_on = want;
}

int
dev_open(const char *p)
{
	if (!strcmp(p, "/dev/sg0"))
		return FAKE_FD + 5;
	if (strcmp(p, "/dev/goodix_fp"))
		return -1;
	reset();
	return FAKE_FD + 1;
}

int
dev_ioctl(int fd, unsigned long cmd, void *arg)
{
	if (fd == FAKE_FD + 5)
		return rpmb_ioctl(cmd, arg);
	if (fd != FAKE_FD + 1)
		return (cmd >> 8 & 0xff) == 'b' ? 0 : -25;	/* shared memory: "the processor is about to touch it" */
	if ((cmd >> 8 & 0xff) != 'g')
		return 0;					/* wake locks and the like */
	switch (cmd & 0xff) {
	case 0: *(uint8_t *)arg = 25; break;			/* begin; which netlink family has the events */
	case 2: reset(); break;
	case 3: irq(1); break;
	case 4: irq(0); break;
	case 7: power(1); break;
	case 8: power(0); break;
	case 11: memset(arg, 0, 1); break;
	case 1: case 5: case 6: break;				/* end; the bus clock, which is TrustZone's here */
	default: host_log(3, "sensor", "ioctl %lu (0x%lx)", cmd & 0xff, cmd); break;
	}
	return 0;
}

void dev_close(int fd) { if (fd == FAKE_FD + 1) irq(0); }

void
dev_off(void)
{
	irq(0);
	if (!on)
		return;
	power(0);
	wr(PIN(RESET), ctl0[1]);
	wr(PIN(POWER), ctl0[0]);
}

void
dev_wrote(const char *p, const void *b, size_t n)
{
	char s[40] = "";
	memcpy(s, b, n < sizeof(s) - 1 ? n : sizeof(s) - 1);
	s[strcspn(s, "\n")] = 0;
	host_log(4, "sensor", "%s = %s", p, s);
}
