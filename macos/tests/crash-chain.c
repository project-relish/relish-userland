/*
 * crash-chain: waits for the next crash of a process (by name) and writes which functions were on the crashed thread's stack, for crashes whose frame pointer
 * is lost (the crash report has only garbage then). It writes ADDRESSES OF CODE only, never what else lies on the stack: securityd's holds secrets.
 * The crash then goes its usual way (the exception is handed on). Run it as root on the phone:
 *	crash-chain NAME SECONDS
 *   xcrun -sdk macosx clang -arch arm64 -mmacosx-version-min=26.0 -O2 -o crash-chain crash-chain.c && codesign -s - --entitlements crash-chain.plist crash-chain
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <libproc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>

#pragma pack(push, 4)
typedef struct { mach_msg_header_t h; mach_msg_body_t b; mach_msg_port_descriptor_t thread, task; NDR_record_t ndr; exception_type_t exc;
	mach_msg_type_number_t n; int64_t code[2]; char pad[512]; } req_t;
typedef struct { mach_msg_header_t h; NDR_record_t ndr; kern_return_t ret; } rep_t;
#pragma pack(pop)

static pid_t find(const char *name) {
	pid_t p[4096]; int n = proc_listallpids(p, sizeof(p)); char s[256];
	for (int i = 0; i < n; i++) if (p[i] > 1 && proc_name(p[i], s, sizeof(s)) > 0 && strcmp(s, name) == 0) return p[i];
	return 0;
}
static int rd(task_t t, uint64_t a, void *d, size_t n) { mach_vm_size_t g = 0; return mach_vm_read_overwrite(t, a, n, (mach_vm_address_t)d, &g) == 0 && g == n; }

int main(int c, char **v) {
	if (c < 3) return 2;
	time_t end = time(NULL) + atoi(v[2]); mach_port_t ep = 0; pid_t have = 0; task_t t = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &ep); mach_port_insert_right(mach_task_self(), ep, ep, MACH_MSG_TYPE_MAKE_SEND);
	while (time(NULL) < end) {
		pid_t p = find(v[1]);
		if (p && p != have) {
			kern_return_t k = task_for_pid(mach_task_self(), p, &t);
			if (!k) k = task_set_exception_ports(t, EXC_MASK_BAD_ACCESS, ep, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
			printf("watching %s[%d]: %s\n", v[1], p, k ? mach_error_string(k) : "ok"); have = p; if (k) { usleep(200000); have = 0; }
		}
		req_t m; memset(&m, 0, sizeof(m));
		if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), ep, 3, 0) != 0) continue;
		arm_thread_state64_t s; mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT; thread_get_state(m.thread.name, ARM_THREAD_STATE64, (thread_state_t)&s, &n);
		uint64_t *r = (uint64_t *)&s, fp = r[29], sp = r[31], pc = r[32], main_at = 0, sh_lo = 0, sh_n = 0, slide = 0;
		struct task_dyld_info di; n = TASK_DYLD_INFO_COUNT; struct dyld_all_image_infos ai = {0};
		if (!task_info(m.task.name, TASK_DYLD_INFO, (task_info_t)&di, &n)) rd(m.task.name, di.all_image_info_addr, &ai, sizeof(ai));
		struct dyld_image_info ii; if (rd(m.task.name, (uint64_t)ai.infoArray, &ii, sizeof(ii))) main_at = (uint64_t)ii.imageLoadAddress;
		sh_lo = ai.sharedCacheBaseAddress; slide = ai.sharedCacheSlide; sh_n = 0x1e0000000ull; (void)slide;
		printf("CRASH %s[%d] code 0x%llx main 0x%llx cache 0x%llx: sp 0x%llx pc sp%+lld fp sp%+lld\n", v[1], have, m.code[0], main_at, sh_lo, sp, (long long)(pc - sp), (long long)(fp - sp));
		for (int64_t o = -0x1400; o < 0x3000; o += 8) {
			uint64_t x; uint32_t w; if (!rd(m.task.name, sp + o, &x, 8)) continue;
			x &= 0x7fffffffffull;
			int in_main = x > main_at && x < main_at + 0x72000, in_cache = x > sh_lo && x < sh_lo + sh_n;
			if ((!in_main && !in_cache) || (x & 3) || !rd(m.task.name, x - 4, &w, 4)) continue;
			if ((w & 0xfc000000) != 0x94000000 && (w & 0xfffffc1f) != 0xd63f0000 && (w & 0xfffff800) != 0xd73f0800) continue;    /* after a call only */
			Dl_info d = {0}; if (in_cache) dladdr((void *)(x - (sh_lo - 0)  + (uint64_t)0 + sh_lo), &d);
			if (in_main) printf("  sp%+6lld  securityd 0x%llx\n", (long long)o, 0x100000000ull + x - main_at);
			else printf("  sp%+6lld  %s %s+%lld\n", (long long)o, d.dli_fname ? strrchr(d.dli_fname, '/') + 1 : "?", d.dli_sname ? d.dli_sname : "?", d.dli_saddr ? (long long)(x - (uint64_t)d.dli_saddr) : (long long)(x - sh_lo));
		}
		rep_t a = {0}; a.h.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(m.h.msgh_bits), 0); a.h.msgh_remote_port = m.h.msgh_remote_port; a.h.msgh_size = sizeof(a);
		a.h.msgh_id = m.h.msgh_id + 100; a.ndr = NDR_record; a.ret = KERN_FAILURE;    /* not handled: on to ReportCrash */
		mach_msg(&a.h, MACH_SEND_MSG, sizeof(a), 0, 0, 0, 0);
		printf("END\n"); return 0;
	}
	printf("no crash in time\n"); return 1;
}
