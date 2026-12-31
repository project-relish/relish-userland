/* clocks: do the system's clocks run at the same speed? 3.2 s against the bare hardware counter (CNTVCT at CNTFRQ, or what the kernel gives for them); a clock
 * that is off within each second stalls whatever is timed by it. For each clock: speed, and its worst step ahead and standstill in 10 ms.
 *   xcrun -sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -framework CoreFoundation -framework QuartzCore -o clocks clocks.c */
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
extern double CACurrentMediaTime(void);
static double cnt(void) { uint64_t v, f; __asm__ volatile("isb\n mrs %0, cntvct_el0\n mrs %1, cntfrq_el0" : "=r"(v), "=r"(f)); return (double)v / (double)f; }
static double tb;
static double mabs(void) { return mach_absolute_time() * tb; }
static double mcont(void) { return mach_continuous_time() * tb; }
static double tod(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec % 100000 + t.tv_usec / 1e6; }
static double real(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec % 100000 + t.tv_nsec / 1e9; }
static double mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double raw(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double upraw(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static double cf(void) { return CFAbsoluteTimeGetCurrent(); }
int main(void) {
	struct { const char *n; double (*f)(void); } c[] = { {"mach_absolute_time", mabs}, {"mach_continuous_time", mcont}, {"gettimeofday", tod}, {"CLOCK_REALTIME", real},
		{"CLOCK_MONOTONIC", mono}, {"CLOCK_MONOTONIC_RAW", raw}, {"CLOCK_UPTIME_RAW", upraw}, {"CFAbsoluteTime", cf}, {"CACurrentMediaTime", CACurrentMediaTime} };
	enum { N = sizeof(c) / sizeof(c[0]), M = 320 };
	static double h[M], v[N][M]; mach_timebase_info_data_t i; mach_timebase_info(&i); tb = (double)i.numer / i.denom / 1e9;
	uint64_t f; __asm__("mrs %0, cntfrq_el0" : "=r"(f)); printf("counter %llu Hz, timebase %u/%u\n", f, i.numer, i.denom);
	for (int k = 0; k < M; k++) { h[k] = cnt(); for (int j = 0; j < N; j++) v[j][k] = c[j].f(); usleep(10000); }
	for (int j = 0; j < N; j++) {
		double hi = 0, lo = 0; int still = 0;
		for (int k = 1; k < M; k++) { double e = (v[j][k] - v[j][k - 1]) - (h[k] - h[k - 1]); if (e > hi) hi = e; if (e < lo) lo = e; still += v[j][k] - v[j][k - 1] < 0.2 * (h[k] - h[k - 1]); }
		printf("%-21s speed %.4f  jumps ahead up to %6.1f ms, back up to %6.1f ms, stands still %d of %d\n", c[j].n, (v[j][M-1] - v[j][0]) / (h[M-1] - h[0]), hi * 1e3, lo * 1e3, still, M - 1);
	}
}
