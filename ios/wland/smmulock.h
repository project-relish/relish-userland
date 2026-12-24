/*
 * smmulock.h: one claim of an SMMU stream register and context bank at a time (2026-12-24). wland (WLAN and the SDX55's sixteen PCIe
 * streams), adspd and slpid each look for a free pair over /dev/pmem and then write it. Two at once take the same pair, and one
 * device's DMA goes through the other's bank: likely the crashdump of the first relish63 boot, which died about when slpid
 * claims its own, wland on its SDX55 step beside it. Held for the search and the writes only (milliseconds).
 */
#ifndef SMMULOCK_H
#define SMMULOCK_H
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#ifndef SMMU_LOCK_FILE
#define SMMU_LOCK_FILE	"/var/local/smmu.lock"
#endif

/* what smmu_unlock takes; -1 (no lock to be had in 3 s): the caller goes on, as before there was one */
static inline int smmu_lock(void)
{
	const int fd = open(SMMU_LOCK_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	const time_t end = time(NULL) + 3;
	while (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
		if ((errno != EWOULDBLOCK && errno != EINTR) || time(NULL) >= end) {
			printf("smmu: no lock (%s), going on\n", strerror(errno));
			close(fd);
			return -1;
		}
		usleep(10000);
	}
	return fd;
}

static inline void smmu_unlock(int fd)
{
	if (fd >= 0)
		close(fd);
}
#endif
