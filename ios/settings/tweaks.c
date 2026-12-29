/*
 * libsweet-tweaks.dylib: in SpringBoard's DYLD_INSERT_LIBRARIES while tweaks are on (relish-tweaks.m). It opens ElleKit's injector, which loads the tweaks,
 * unless SpringBoard started three times within two minutes: then it writes DIR/safe and loads nothing until the switch in the Relish app is
 * used again. A SpringBoard that lives for a minute has its count cleared. Every way out leaves SpringBoard as it is without tweaks. MIT.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#ifndef DIR
#define DIR "/var/local/tweaks"
#endif
#ifndef INJECTOR
#define INJECTOR "/var/jb/usr/lib/ellekit/libinjector.dylib"
#endif
#define QUICK 900		/* seconds: also a tweak that lets SpringBoard live for a minute, or takes the whole phone down, is one start after the other */
#define MOST 3

/* one more start at NOW; how many were within QUICK, this one too. -1: it cannot be counted */
static int
count_start(long long now)
{
	long long t[MOST + 1] = { 0 };
	int n = 0, quick = 1;
	FILE *f = fopen(DIR "/starts", "r");
	while (f && n < MOST && fscanf(f, "%lld", &t[n]) == 1)
		n++;
	if (f)
		fclose(f);
	f = fopen(DIR "/starts", "w");
	if (!f)
		return -1;
	fprintf(f, "%lld\n", now);
	for (int i = 0; i < n; i++) {
		if (now >= t[i] && now - t[i] < QUICK)
			quick++;
		if (i < MOST - 1)
			fprintf(f, "%lld\n", t[i]);
	}
	/* on the disk before anything is loaded: a tweak that panics the phone must not lose the count */
	const int bad = fflush(f) != 0 || (fcntl(fileno(f), F_FULLFSYNC) == -1 && fsync(fileno(f)) != 0);
	return fclose(f) == 0 && !bad ? quick : -1;
}

/* the kernel lets loaded code be changed: relish-settingsd sets it early in the boot, maybe a moment after SpringBoard */
static int
kernel_ready(void)
{
	for (int i = 0; i < 60; i++) {
		int v = 0;
		size_t n = sizeof(v);
		if (sysctlbyname("kern.sweet_tweaks", &v, &n, NULL, 0) != 0)
			return 0;
		if (v == 1)
			return 1;
		usleep(50000);
	}
	return 0;
}

__attribute__((constructor)) static void
tweaks_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0 || access(DIR "/on", F_OK) != 0 || access(DIR "/safe", F_OK) == 0 || access(INJECTOR, F_OK) != 0)
		return;
	const int starts = count_start((long long)time(NULL));
	if (starts < 0 || starts > MOST) {
		const int fd = open(DIR "/safe", O_WRONLY | O_CREAT, 0644);
		if (fd >= 0)
			close(fd);
		return;
	}
	if (!kernel_ready())
		return;
	if (!dlopen(INJECTOR, RTLD_NOW)) {
		FILE *f = fopen(DIR "/log", "w");
		if (f) {
			fprintf(f, "%s\n", dlerror());
			fclose(f);
		}
	}
	/* a minute, and the main thread still answers: a good start */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ (void)unlink(DIR "/starts"); });
}
