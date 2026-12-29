/*
 * swprof: what a thread does, with the time of every sample, so that it can be cut to moments of a played swipe (ProjectRelish scripts/ios/swipe-prof.sh, .py).
 *   swprof SECONDS INTERVAL_US NAME[:THREAD]...     THREAD: m the main thread (default), b the busiest during the first second,
 *                                                f the thread that draws a game (priority 50, relish-gpu 437); its waits are written too, as W lines
 * Each target is suspended for some tens of microseconds a sample; everything is kept in memory and written at the end:
 *   "Q index name pid tid", "S index time_us running pc lr ret..." (time as the kernel's play and hitch records), then the images as tsample does. MIT.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld_images.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define DEEP 72
#define MASK 0x0000000fffffffffull
struct smp { uint64_t at; uint32_t run, n; uint64_t pc[DEEP]; };
struct tgt { char name[40]; char how; int pid; task_t task; thread_act_t th; uint64_t tid; struct smp *s; uint32_t n; };
static int interval, room;
static uint64_t until;
static mach_timebase_info_data_t tb;
static uint64_t now_us(void) { return mach_absolute_time() * tb.numer / tb.denom / 1000; }

static int find(const char *name)
{
	int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL }, pid = -1;
	size_t len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0)
		return -1;
	len += 64 * sizeof(struct kinfo_proc);
	struct kinfo_proc *k = malloc(len);
	if (k && sysctl(mib, 3, k, &len, NULL, 0) == 0)
		for (size_t i = 0; i < len / sizeof(*k); i++)
			if (!strncmp(k[i].kp_proc.p_comm, name, MAXCOMLEN) && k[i].kp_proc.p_pid > pid)
				pid = k[i].kp_proc.p_pid;
	free(k);
	return pid;
}

static uint64_t used(thread_act_t t)
{
	thread_basic_info_data_t b;
	mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
	return thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&b, &c) ? 0 : (uint64_t)(b.user_time.seconds + b.system_time.seconds) * 1000000u + (uint64_t)b.user_time.microseconds + (uint64_t)b.system_time.microseconds;
}

static void *work(void *arg)
{
	struct tgt *t = arg;
	static __thread uint8_t mem[24576];
	while (now_us() < until && t->n < (uint32_t)room) {
		const uint64_t at = now_us();
		thread_basic_info_data_t b;
		mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
		if (thread_info(t->th, THREAD_BASIC_INFO, (thread_info_t)&b, &c))
			break;
		if ((b.run_state == TH_STATE_RUNNING || t->how == 'f') && thread_suspend(t->th) == KERN_SUCCESS) {
			struct smp *s = &t->s[t->n];
			arm_thread_state64_t st;
			c = ARM_THREAD_STATE64_COUNT;
			if (thread_get_state(t->th, ARM_THREAD_STATE64, (thread_state_t)&st, &c) == KERN_SUCCESS) {
				uint64_t sp = __darwin_arm_thread_state64_get_sp(st) & MASK, fp = __darwin_arm_thread_state64_get_fp(st) & MASK;
				vm_size_t got = 0;
				size_t want = sizeof(mem);
				while (want >= 4096 && vm_read_overwrite(t->task, sp, want, (vm_address_t)mem, &got) != KERN_SUCCESS)
					want /= 2, got = 0;
				thread_resume(t->th);
				s->at = at;
				s->run = b.run_state == TH_STATE_RUNNING;
				s->n = 0;
				s->pc[s->n++] = __darwin_arm_thread_state64_get_pc(st) & MASK;
				s->pc[s->n++] = __darwin_arm_thread_state64_get_lr(st) & MASK;
				while (fp >= sp && fp + 16 <= sp + got && s->n < DEEP) {
					uint64_t f[2];
					memcpy(f, mem + (fp - sp), 16);
					f[0] &= MASK, f[1] &= MASK;
					if (!f[1])
						break;
					s->pc[s->n++] = f[1];
					if (f[0] <= fp)
						break;
					fp = f[0];
				}
				t->n++;
			} else
				thread_resume(t->th);
		}
		const uint64_t took = now_us() - at;
		if (took < (uint64_t)interval)
			usleep((useconds_t)((uint64_t)interval - took));
	}
	return NULL;
}

static void images(const struct tgt *t)
{
	struct task_dyld_info di;
	mach_msg_type_number_t c = TASK_DYLD_INFO_COUNT;
	struct dyld_all_image_infos all;
	vm_size_t n = 0;
	if (task_info(t->task, TASK_DYLD_INFO, (task_info_t)&di, &c) || vm_read_overwrite(t->task, di.all_image_info_addr, sizeof(all), (vm_address_t)&all, &n))
		return;
	printf("C %llx\n", (unsigned long long)all.sharedCacheSlide);
	for (uint32_t i = 0; i < all.infoArrayCount; i++) {
		struct dyld_image_info ii;
		char path[512] = { 0 };
		if (vm_read_overwrite(t->task, (vm_address_t)all.infoArray + i * sizeof(ii), sizeof(ii), (vm_address_t)&ii, &n))
			continue;
		uint64_t a = (uint64_t)ii.imageLoadAddress & MASK;
		if (a - all.sharedCacheSlide >= 0x180000000ull && a - all.sharedCacheSlide < 0x300000000ull)
			continue;		/* the shared cache's have names on the Mac */
		vm_read_overwrite(t->task, (vm_address_t)ii.imageFilePath, sizeof(path) - 1, (vm_address_t)path, &n);
		printf("I %llx %s\n", (unsigned long long)a, path);
	}
}

int main(int argc, char **argv)
{
	static struct tgt t[4];
	pthread_t p[4];
	int nt = 0;
	if (argc < 4)
		return fprintf(stderr, "usage: swprof SECONDS INTERVAL_US NAME[:m|b|f]...\n"), 2;
	mach_timebase_info(&tb);
	const int secs = atoi(argv[1]);
	interval = atoi(argv[2]);
	if (secs < 1 || secs > 60 || interval < 300)
		return 2;
	room = secs * 1000000 / interval + 16;
	for (int i = 3; i < argc && nt < 4; i++) {
		struct tgt *x = &t[nt];
		strlcpy(x->name, argv[i], sizeof(x->name));
		char *col = strchr(x->name, ':');
		x->how = col ? col[1] : 'm';
		if (col)
			*col = 0;
		x->pid = find(x->name);
		thread_act_array_t th;
		mach_msg_type_number_t n;
		if (x->pid <= 0 || task_for_pid(mach_task_self(), x->pid, &x->task) || task_threads(x->task, &th, &n) || !n) {
			fprintf(stderr, "no %s\n", x->name);
			continue;
		}
		unsigned best = 0;
		if (x->how == 'b') {
			uint64_t a[512], m = 0;
			for (unsigned k = 0; k < n && k < 512; k++)
				a[k] = used(th[k]);
			sleep(2);
			for (unsigned k = 0; k < n && k < 512; k++) {
				const uint64_t u = used(th[k]) - a[k];
				if (u > m && u < 10000000)
					m = u, best = k;
			}
		}
		if (x->how == 'f') {
			unsigned k = 0;
			for (; k < n; k++) {
				thread_extended_info_data_t e;
				mach_msg_type_number_t ec = THREAD_EXTENDED_INFO_COUNT;
				if (thread_info(th[k], THREAD_EXTENDED_INFO, (thread_info_t)&e, &ec) == KERN_SUCCESS && e.pth_priority == 50 && strncmp(e.pth_name, "relish", 6))
					break;
			}
			if (k == n) {
				fprintf(stderr, "no thread that draws in %s (priority 50)\n", x->name);
				continue;
			}
			best = k;
		}
		x->th = th[best];
		thread_identifier_info_data_t id;
		mach_msg_type_number_t c = THREAD_IDENTIFIER_INFO_COUNT;
		if (thread_info(x->th, THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &c) == KERN_SUCCESS)
			x->tid = id.thread_id;
		if (!(x->s = calloc((size_t)room, sizeof(struct smp))))
			return 1;
		nt++;
	}
	until = now_us() + (uint64_t)secs * 1000000;
	for (int i = 0; i < nt; i++)
		pthread_create(&p[i], NULL, work, &t[i]);
	for (int i = 0; i < nt; i++)
		pthread_join(p[i], NULL);
	for (int i = 0; i < nt; i++) {
		printf("Q %d %s %d %llu\n", i, t[i].name, t[i].pid, t[i].tid);
		images(&t[i]);
		for (uint32_t k = 0; k < t[i].n; k++) {
			const struct smp *s = &t[i].s[k];
			printf("%c %d %llu", s->run ? 'S' : 'W', i, s->at);
			for (uint32_t d = 0; d < s->n; d++)
				printf(" %llx", s->pc[d]);
			printf("\n");
		}
	}
	return 0;
}
