/*
 * bootprio.h: a fixed priority for the calling thread while it brings a DSP up (2026-12-24). In the first minute of a boot ~50
 * threads want the CPUs, and a 100 ms sleep came back after 340: wland's SDX55 step, 4 s of waits, took 11.5 s. Above the
 * ordinary threads (31 to 47), below the kernel's. Only for code that sleeps between its looks.
 */
#ifndef BOOTPRIO_H
#define BOOTPRIO_H
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

static inline void boot_prio(const char *who, int on)
{
	static struct sched_param old;
	static int old_policy = -1;
	struct sched_param sp;
	int rc;
	if (on) {
		if (old_policy < 0 && pthread_getschedparam(pthread_self(), &old_policy, &old) != 0)
			return;
		memset(&sp, 0, sizeof(sp));
		sp.sched_priority = 58;
		rc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
	} else {
		if (old_policy < 0)
			return;
		rc = pthread_setschedparam(pthread_self(), old_policy, &old);
	}
	printf("%s: %s priority -> %d\n", who, on ? "boot" : "normal", rc);
}
#endif
