/*
 * sleeptest: what the phone uses while its display is off (scripts/ios/sleep-test.sh; needs relish95). What was found so far is off by
 * itself (the GPU since relish90, the 5G modem since relish92); this waits until iOS turns
 * the display off, looks at everything, compares Wi-Fi and the storage's link awake and asleep in turns, and looks again. A look: the battery's current (its gauge), what Wi-Fi carried, how
 * busy the cores were, interrupts by number, what woke the phone most. The display on again: that look starts anew at the next lock.
 * Every line is on the disk at once, so that a hang shows how far it came.
 *   sleeptest FILE
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);

static int out;

static void __attribute__((format(printf, 1, 2)))
say(const char *f, ...)
{
	static char b[4096];
	va_list a;
	va_start(a, f);
	int n = vsnprintf(b, sizeof(b), f, a);
	va_end(a);
	if (n > (int)sizeof(b) - 1)
		n = sizeof(b) - 1;
	(void)write(out, b, (size_t)n);
	(void)fcntl(out, F_FULLFSYNC);
}

static int
get(const char *name)
{
	int v = -1;
	size_t l = sizeof(v);
	return sysctlbyname(name, &v, &l, NULL, 0) == 0 ? v : -1;
}

static char *
text(const char *name, char *b, size_t size)
{
	size_t l = size - 1;
	b[0] = 0;
	if (sysctlbyname(name, b, &l, NULL, 0) != 0)
		b[0] = 0;
	b[size - 1] = 0;
	return b;
}

static int
display_off(void)
{
	return get("kern.sweet_display_off") == 1;
}

/* packets in and out, all interfaces but lo0 */
static void
packets(uint32_t *in, uint32_t *sent)
{
	struct ifaddrs *l = NULL;
	*in = *sent = 0;
	if (getifaddrs(&l) != 0)
		return;
	for (struct ifaddrs *a = l; a; a = a->ifa_next)
		if (a->ifa_addr && a->ifa_addr->sa_family == AF_LINK && a->ifa_data && strncmp(a->ifa_name, "lo", 2)) {
			*in += ((struct if_data *)a->ifa_data)->ifi_ipackets;
			*sent += ((struct if_data *)a->ifa_data)->ifi_opackets;
		}
	freeifaddrs(l);
}

/* wland WHAT, its words into the log */
static int
wland(const char *what)
{
	extern char **environ;
	char *v[] = { "/var/local/bin/wland", (char *)what, NULL };
	posix_spawn_file_actions_t f;
	pid_t pid;
	int st = -1;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_adddup2(&f, out, 1);
	posix_spawn_file_actions_adddup2(&f, out, 2);
	say("  wland %s:\n", what);
	if (posix_spawn(&pid, v[0], &f, NULL, v, environ) != 0 || waitpid(pid, &st, 0) < 0)
		say("did not run\n");
	posix_spawn_file_actions_destroy(&f);
	say("  -> %s\n", st == 0 ? "ok" : "FAILED");
	return st;
}

struct proc {
	int pid;
	char name[MAXCOMLEN + 1];
	uint64_t cpu, wakes;
};

static int
procs(struct proc **list)
{
	int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
	size_t len = 0;
	*list = NULL;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0)
		return 0;
	len += 64 * sizeof(struct kinfo_proc);
	struct kinfo_proc *kp = malloc(len);
	if (kp == NULL || sysctl(mib, 3, kp, &len, NULL, 0) != 0) {
		free(kp);
		return 0;
	}
	int n = (int)(len / sizeof(*kp)), m = 0;
	struct proc *p = calloc((size_t)n + 1, sizeof(*p));
	for (int i = 0; i < n; i++) {
		struct rusage_info_v2 r;
		if (proc_pid_rusage(kp[i].kp_proc.p_pid, RUSAGE_INFO_V2, (rusage_info_t *)&r) != 0)
			continue;
		p[m].pid = kp[i].kp_proc.p_pid;
		strncpy(p[m].name, kp[i].kp_proc.p_comm, MAXCOMLEN);
		p[m].cpu = r.ri_user_time + r.ri_system_time;
		p[m++].wakes = r.ri_pkg_idle_wkups + r.ri_interrupt_wkups;
	}
	free(kp);
	*list = p;
	return m;
}

static int
by_wakes(const void *a, const void *b)
{
	uint64_t x = ((const struct proc *)a)->wakes, y = ((const struct proc *)b)->wakes;
	return x < y ? 1 : x > y ? -1 : 0;
}

static int
by_cpu(const void *a, const void *b)
{
	uint64_t x = ((const struct proc *)a)->cpu, y = ((const struct proc *)b)->cpu;
	return x < y ? 1 : x > y ? -1 : 0;
}

static void
irqs(unsigned *c)
{
	char b[8192];
	memset(c, 0, 1024 * sizeof(*c));
	for (char *s = strtok(text("kern.sweet_irqs", b, sizeof(b)), " "); s; s = strtok(NULL, " ")) {
		unsigned i, n;
		if (sscanf(s, "%u:%u", &i, &n) == 2 && i < 1024)
			c[i] = n;
	}
}

struct kth {
	unsigned long long tid;
	unsigned n;
	char name[72];
};

static int
kthreads(struct kth *k, int max)
{
	static char b[33000];
	int n = 0;
	char *save = NULL;
	for (char *l = strtok_r(text("kern.sweet_kthreads", b, sizeof(b)), "\n", &save); l && n < max; l = strtok_r(NULL, "\n", &save))
		if (sscanf(l, "%llu %u %70[^\n]", &k[n].tid, &k[n].n, k[n].name) == 3)
			n++;
	return n;
}

static int
by_n(const void *a, const void *b)
{
	unsigned x = ((const struct kth *)a)->n, y = ((const struct kth *)b)->n;
	return x < y ? 1 : x > y ? -1 : 0;
}

static int
gauge(int *ma, int *mv)
{
	char b[1300];
	const char *p = strstr(text("kern.sweet_gauge", b, sizeof(b)), " mV ");
	if (p == NULL)
		return 0;
	const char *q = p;
	while (q > b && q[-1] >= '0' && q[-1] <= '9')
		q--;
	*mv = atoi(q);
	*ma = atoi(p + 4);
	return 1;
}

/* 1: measured; 0: the display came on */
static int
measure(const char *what, int settle, int secs)
{
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	for (int i = 0; i < settle; i++) {
		sleep(1);
		if (!display_off())
			return 0;
	}
	static unsigned i0[1024], i1[1024];
	struct proc *p0, *p1;
	natural_t nc0 = 0, nc1 = 0;
	processor_cpu_load_info_t c0, c1;
	mach_msg_type_number_t k;
	char b[2048];
	double sum = 0;
	int n = 0, low = 0, high = 0, ma, mv = 0;
	static struct kth k0[512], k1[512];
	uint32_t in0, in1, out0, out1;
	packets(&in0, &out0);
	int kn0 = kthreads(k0, 512);
	irqs(i0);
	int n0 = procs(&p0);
	host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &nc0, (processor_info_array_t *)&c0, &k);
	uint64_t t0 = mach_continuous_time();
	for (int s = 0; s < secs; s += 5) {
		for (int j = 0; j < 5 && display_off(); j++)
			sleep(1);
		if (!display_off()) {
			free(p0);
			return 0;
		}
		if (gauge(&ma, &mv)) {
			sum += ma;
			low = n == 0 || ma < low ? ma : low;
			high = n == 0 || ma > high ? ma : high;
			n++;
		}
	}
	double took = (double)(mach_continuous_time() - t0) * tb.numer / tb.denom / 1e9;
	host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &nc1, (processor_info_array_t *)&c1, &k);
	int n1 = procs(&p1);
	irqs(i1);
	int kn1 = kthreads(k1, 512);
	packets(&in1, &out1);
	say("\n### %s: %.0f mA (%d to %d) at %d mV, %.0f s\n", what, n ? sum / n : 0.0, low, high, mv, took);
	if (n && sum > 0)
		say("  CHARGING: the current says nothing; unplug the phone\n");
	say("  Wi-Fi: %u packets in, %u out\n", in1 - in0, out1 - out0);
	say("  busy:");
	for (natural_t i = 0; i < nc0 && i < nc1; i++) {
		double all = 0, idle = 0;
		for (int s = 0; s < CPU_STATE_MAX; s++) {
			double d = (double)(c1[i].cpu_ticks[s] - c0[i].cpu_ticks[s]);
			all += d;
			idle += s == CPU_STATE_IDLE ? d : 0;
		}
		say(" %.1f%%", all > 0 ? 100 * (all - idle) / all : 0);
	}
	say("\n  interrupts a second:");
	for (int i = 0; i < 1024; i++)
		if (i1[i] - i0[i] >= took / 10)
			say(" %d:%.1f", i, (i1[i] - i0[i]) / took);
	say("\n  %s\n", text("kern.sweet_idle_stats", b, sizeof(b)));
	for (int i = 0; i < n1; i++)
		for (int j = 0; j < n0; j++)
			if (p0[j].pid == p1[i].pid) {
				p1[i].cpu -= p0[j].cpu;
				p1[i].wakes -= p0[j].wakes;
				break;
			}
	qsort(p1, (size_t)n1, sizeof(*p1), by_wakes);
	say("  woke the phone most (a second, and CPU):\n");
	for (int i = 0; i < n1 && i < 16 && p1[i].wakes > took / 5; i++)
		say("    %-18s %7.1f  %5.2f%%\n", p1[i].name, p1[i].wakes / took,
		    (double)p1[i].cpu * tb.numer / tb.denom / 1e7 / took);
	qsort(p1, (size_t)n1, sizeof(*p1), by_cpu);
	say("  used the processor most (of one core):\n");
	for (int i = 0; i < n1 && i < 12; i++)
		say("    %-18s %6.2f%%  (pid %d)\n", p1[i].name, (double)p1[i].cpu * tb.numer / tb.denom / 1e7 / took, p1[i].pid);
	free(p0);
	free(p1);
	for (int i = 0; i < kn1; i++)
		for (int j = 0; j < kn0; j++)
			if (k0[j].tid == k1[i].tid) {
				k1[i].n -= k0[j].n;
				break;
			}
	qsort(k1, (size_t)kn1, sizeof(*k1), by_n);
	say("  the kernel's threads (switched to, a second):\n");
	for (int i = 0, shown = 0; i < kn1 && shown < 16 && k1[i].n > took / 5; i++, shown++)
		say("    %-40s %7.1f\n", k1[i].name, k1[i].n / took);
	return 1;
}

static void
wifi_sleeps(int on)
{
	if (on)
		(void)unlink("/var/local/wifi-awake");
	else
		(void)close(open("/var/local/wifi-awake", O_WRONLY | O_CREAT, 0644));
}

static void
storage_sleeps(int on)
{
	int v = on ? 10 : 0;
	if (sysctlbyname("kern.sweet_ufs_h8", NULL, NULL, &v, sizeof(v)) != 0)
		say("(kern.sweet_ufs_h8 %d: %s) ", v, strerror(errno));
}

static int
by_ma(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y ? 1 : 0;
}

/* off and on in turns: what iOS does meanwhile falls on both; the middle value counts, not the average */
static void
turns(const char *what, void (*set)(int))
{
	enum { PAIRS = 5 };
	double v[2][PAIRS];
	say("\n### %s, awake / asleep in turns:\n ", what);
	for (int i = 0; i < 2 * PAIRS; i++) {
		const int on = i & 1;
		double sum;
		int n, ma, mv;
again:
		while (!display_off())
			sleep(1);
		set(on);
		sleep(5);
		sum = n = 0;
		for (int s = 0; s < 10; s += 2) {
			sleep(2);
			if (!display_off())
				goto again;
			if (gauge(&ma, &mv)) {
				sum += ma;
				n++;
			}
		}
		v[on][i / 2] = n ? sum / n : 0;
		say(" %.0f%s", v[on][i / 2], on ? " |" : " /");
	}
	for (int i = 0; i < 2; i++)
		qsort(v[i], PAIRS, sizeof(double), by_ma);
	say("\n  middle: awake %.0f mA, asleep %.0f mA\n", v[0][PAIRS / 2], v[1][PAIRS / 2]);
}

int
main(int argc, char **argv)
{
	if (argc != 2 || (out = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		fprintf(stderr, "usage: sleeptest FILE\n");
		return 2;
	}
	(void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_NORMAL);
	time_t now = time(NULL);
	say("sleeptest %s", ctime(&now));
	if (get("kern.sweet_quiet") < 0) {
		say("this kernel has no kern.sweet_quiet: it needs relish82\n");
		return 1;
	}
	say("ready: unplug the phone and lock it\n");
	if (get("kern.sweet_ufs_h8") < 0) {
		say("this kernel has no kern.sweet_ufs_h8: it needs relish95\n");
		return 1;
	}
	char b[1500];
	do {
		while (!display_off())
			sleep(1);
	} while (!measure("as it is", 60, 40));
	turns("Wi-Fi", wifi_sleeps);
	turns("the storage's link", storage_sleeps);
	while (!measure("with both asleep", 5, 40))
		while (!display_off())
			sleep(1);
	storage_sleeps(1);              /* as relish-settingsd has it */
	say("  controller: %s\n", text("kern.sweet_mdss_stats", b, sizeof(b)));
	say("  storage: %s\n", text("kern.sweet_ufs_stats", b, sizeof(b)));
	say("\n  panel asleep %d; modem last seen with %d (2: its own firmware), at rest %d (1: yes)\n", get("kern.sweet_panel_asleep"),
	    get("kern.sweet_pcie1_mhi_ee"), get("kern.sweet_pcie1_rest"));
	say("  GPU: %s\n", text("kern.sweet_gpu_sleep_stats", b, sizeof(b)));
	(void)wland("mdm-lines");
	say("\nDONE: now unlock it\n");
	return 0;
}
