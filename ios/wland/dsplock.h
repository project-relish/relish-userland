/*
 * dsplock.h: adspd (audio) and slpid (sensors) start their DSP one at a time (2026-12-24): the same secure-world calls, AOSS mailbox
 * and shared memory. A file lock, released by the kernel when its holder dies. wland does not take part and never waits: slpid
 * starts after the radio is up. (For one build wland waited too, between the SDX55 and the modem DSP: no Wi-Fi on its first boot.)
 */
#ifndef DSPLOCK_H
#define DSPLOCK_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#ifndef DSP_LOCK_FILE
#define DSP_LOCK_FILE	"/var/local/dsp.lock"
#endif
static int dsp_lock_fd = -1;

/* 0: ours; -1: still taken after `secs` seconds (0: one try), or no lock file to be had */
static int dsp_lock(const char *who, unsigned secs)
{
	if (dsp_lock_fd >= 0)
		return 0;
	const int fd = open(DSP_LOCK_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) {
		printf("%s: %s: %s\n", who, DSP_LOCK_FILE, strerror(errno));
		return -1;
	}
	const time_t end = time(NULL) + (time_t)secs;
	for (unsigned t = 0; flock(fd, LOCK_EX | LOCK_NB) != 0; t++) {
		if (errno != EWOULDBLOCK && errno != EINTR) {	/* no locks here: do not wait for nothing */
			printf("%s: lock: %s\n", who, strerror(errno));
			close(fd);
			return -1;
		}
		if (time(NULL) >= end) {
			if (secs)
				printf("%s: another DSP start still running after %u s\n", who, secs);
			close(fd);
			return -1;
		}
		if (t == 0)
			printf("%s: waiting for another DSP start\n", who);
		usleep(100000);
	}
	dsp_lock_fd = fd;
	return 0;
}

static void dsp_unlock(void)
{
	if (dsp_lock_fd >= 0)
		close(dsp_lock_fd);
	dsp_lock_fd = -1;
}
#endif
