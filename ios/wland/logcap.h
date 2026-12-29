/* Our daemons' own logs do not grow without end: launchd opens the file a daemon's output goes to for appending, so it can be emptied while it is
 * open. log_cap() at the start of main: a thread looks every ten minutes; over 8 MB, the last 512 KB go to NAME.old and it starts over. Nothing happens on a
 * terminal, a pipe, or a file that is not appended to. (relish-clean does the same from outside for programs that lack this.) MIT. */
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef LOG_CAP_EVERY
#define LOG_CAP_EVERY 600
#endif
#define LOG_CAP_MOST (8 << 20)
#define LOG_CAP_KEPT (512 << 10)

static void (*log_cap_after)(void);	/* called when the log has started over: for lines somebody looks for in it */

static void log_cap_look(int fd)
{
	struct stat s;
	char path[MAXPATHLEN + 8];
	const int fl = fcntl(fd, F_GETFL);
	if (fl < 0 || !(fl & O_APPEND) || fstat(fd, &s) != 0 || !S_ISREG(s.st_mode) || s.st_size < LOG_CAP_MOST || fcntl(fd, F_GETPATH, path) != 0)
		return;
	char *keep = malloc(LOG_CAP_KEPT);
	const int in = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	const ssize_t n = keep && in >= 0 ? pread(in, keep, LOG_CAP_KEPT, s.st_size - LOG_CAP_KEPT) : -1;
	if (in >= 0)
		close(in);
	if (ftruncate(fd, 0) == 0 && n > 0) {
		strlcat(path, ".old", sizeof(path));
		unlink(path);
		const int out = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
		if (out >= 0) {
			(void)!write(out, keep, (size_t)n);
			close(out);
		}
	}
	free(keep);
	if (log_cap_after)
		log_cap_after();
}

static void *log_cap_thread(void *a)
{
	(void)a;
	for (;;) {
		log_cap_look(1);
		log_cap_look(2);		/* the same file as a rule: empty by then */
		sleep(LOG_CAP_EVERY);
	}
	return NULL;
}

static void log_cap(void)
{
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_attr_set_qos_class_np(&a, QOS_CLASS_UTILITY, 0);
	(void)pthread_create(&t, &a, log_cap_thread, NULL);
	pthread_attr_destroy(&a);
}
