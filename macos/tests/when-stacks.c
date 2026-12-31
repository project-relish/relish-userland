/* when-stacks NAME MS: every 2 ms which threads of a process run, and where (addresses of code only), in the order of time, with the count of frames
 * that reached the panel: for stalls that a profile, which adds up, does not show. Suspends nothing. Lines: T us frames | tid state pc ret ret ...
 *   xcrun -sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -o when-stacks when-stacks.c && codesign -f -s - --entitlements crash-chain.plist when-stacks */
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
static double ms(void) { return mach_absolute_time() * 125.0 / 3 / 1e6; }
static long frames(void) { char s[700]; size_t n = sizeof(s); if (sysctlbyname("kern.sweet_fb_panel_frames", s, &n, 0, 0)) return 0; long a = 0, b = 0, c = 0; char *p = strstr(s, "gpu "); if (p) sscanf(p, "gpu %ld cursor only %ld cpu %ld", &a, &b, &c); return a + b + c; }
int main(int c, char **v) {
	if (c < 3) return 2;
	pid_t p[4096], pid = 0; char nm[256]; int n = proc_listallpids(p, sizeof(p));
	for (int i = 0; i < n; i++) if (proc_name(p[i], nm, sizeof(nm)) > 0 && !strcmp(nm, v[1])) pid = p[i];
	task_t t; kern_return_t k = task_for_pid(mach_task_self(), pid, &t); if (k) { printf("%s[%d]: %s\n", v[1], pid, mach_error_string(k)); return 1; }
	static uint64_t was[400][2]; int nw = 0; const double t0 = ms();
	for (double now; (now = ms() - t0) < atof(v[2]);) {
		thread_act_array_t th; mach_msg_type_number_t nt; if (task_threads(t, &th, &nt)) break;
		printf("T %.0f %ld", now * 1000, frames());
		for (unsigned i = 0; i < nt; i++) {
			struct thread_basic_info b; mach_msg_type_number_t m = THREAD_BASIC_INFO_COUNT; thread_identifier_info_data_t id; mach_msg_type_number_t mi = THREAD_IDENTIFIER_INFO_COUNT;
			if (!thread_info(th[i], THREAD_BASIC_INFO, (thread_info_t)&b, &m) && !thread_info(th[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &mi)) {
				uint64_t cpu = b.user_time.seconds * 1000000ull + b.user_time.microseconds + b.system_time.seconds * 1000000ull + b.system_time.microseconds; int w = 0;
				while (w < nw && was[w][0] != id.thread_id) w++;
				if (w == nw && nw < 400) { was[nw][0] = id.thread_id; was[nw++][1] = cpu; }
				if (w < 400 && cpu != was[w][1]) {
					printf(" | %llu %llu", id.thread_id, cpu - was[w][1]); was[w][1] = cpu;
					arm_thread_state64_t s; m = ARM_THREAD_STATE64_COUNT;
					if (!thread_get_state(th[i], ARM_THREAD_STATE64, (thread_state_t)&s, &m)) {
						uint64_t *r = (uint64_t *)&s, fp = r[29], f[2]; mach_vm_size_t g; printf(" %llx", r[32]);
						for (int d = 0; d < 12 && fp && !(fp & 7) && !mach_vm_read_overwrite(t, fp, 16, (mach_vm_address_t)f, &g) && f[1]; d++) { printf(" %llx", f[1] & 0x7fffffffffull); if (f[0] <= fp) break; fp = f[0]; }
					}
				}
			}
			mach_port_deallocate(mach_task_self(), th[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)th, nt * sizeof(*th)); printf("\n"); usleep(1200);
	}
	return 0;
}
