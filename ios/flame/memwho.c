/*
 * memwho: who holds the memory. Reads only.
 *   memwho -m       every process's memory map: anonymous memory resident in it, each object counted once, against its footprint. What a
 *                   process has mapped but is not charged for (GPU buffers the CPU never touched) shows here; also its memory entry ports
 *   memwho [N]      the N (30) largest processes by footprint, the sums over all processes, and the kernel's page counts.
 * "anonymous, in no process" is what is left of the anonymous pages once every process's own are taken away: memory
 * nobody is charged for (shared objects, or a leak). Then the kernel objects that can hold it, by number. Needs root.
 * MIT.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

extern int proc_listallpids(void *, int);
extern int proc_name(int, void *, uint32_t);
extern int proc_pid_rusage(int, int, rusage_info_t *);

struct one { int pid; char name[64]; uint64_t foot, rss, wired; };

static int
by_foot(const void *a, const void *b)
{
	const uint64_t x = ((const struct one *)a)->foot, y = ((const struct one *)b)->foot;
	return x < y ? 1 : x > y ? -1 : 0;
}

/* osfmk/mach_debug/zone_info.h, under names of our own */
struct zname { char n[80]; };
struct zinfo { uint64_t count, cur, max, elem, alloc, sum, exhaustible, collectable; };

static bool
has(const char *n, const char *const *w)
{
	for (; *w; w++)
		if (strcasestr(n, *w))
			return true;
	return false;
}

static void
zones(void)
{
	static const char *const want[] = { "vm obj", "named", "vm map", "map cop", "memory", "ipc port", "ipc kmsg", "IOGeneral", "Surface", NULL };
	kern_return_t (*info)(mach_port_t, struct zname **, mach_msg_type_number_t *, struct zinfo **, mach_msg_type_number_t *) =
	    (__typeof__(info))dlsym(RTLD_DEFAULT, "mach_zone_info");
	struct zname *n = NULL;
	struct zinfo *z = NULL;
	mach_msg_type_number_t nn = 0, nz = 0;
	kern_return_t kr = info ? info(mach_host_self(), &n, &nn, &z, &nz) : KERN_FAILURE;
	printf("-- kernel zones (0x%x): number, bytes each\n", kr);
	for (unsigned i = 0; kr == KERN_SUCCESS && i < nn && i < nz; i++)
		if (z[i].count && has(n[i].n, want))
			printf("%9llu x %6llu  %.79s\n", z[i].count, z[i].elem, n[i].n);
}

static void
each_class(const void *key, const void *val, void *ctx)
{
	static const char *const want[] = { "MemoryDescriptor", "MemoryMap", "Sweet", "Surface", "IODMACommand", NULL };
	char n[128] = "";
	long long v = 0;
	(void)ctx;
	if (CFGetTypeID(key) != CFStringGetTypeID() || CFGetTypeID(val) != CFNumberGetTypeID() ||
	    !CFStringGetCString(key, n, sizeof(n), kCFStringEncodingUTF8) || !has(n, want))
		return;
	CFNumberGetValue(val, kCFNumberLongLongType, &v);
	if (v)
		printf("%9lld  %s\n", v, n);
}

static void
classes(void)
{
	void *k = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
	mach_port_t (*root)(mach_port_t) = k ? (__typeof__(root))dlsym(k, "IORegistryGetRootEntry") : NULL;
	CFTypeRef (*get)(mach_port_t, CFStringRef, CFAllocatorRef, uint32_t) = k ? (__typeof__(get))dlsym(k, "IORegistryEntryCreateCFProperty") : NULL;
	CFTypeRef d = root && get ? get(root(0), CFSTR("IOKitDiagnostics"), NULL, 0) : NULL;
	printf("-- IOKit objects%s\n", d ? "" : ": not told");
	if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID())
		return;
	CFTypeRef c = CFDictionaryGetValue(d, CFSTR("Classes"));
	if (c && CFGetTypeID(c) == CFDictionaryGetTypeID())
		CFDictionaryApplyFunction(c, each_class, NULL);
}

/* ---- memwho -m */
#define SEEN (1u << 20)
#define NAMED_ENTRY 28              /* IPC_OTYPE_NAMED_ENTRY (osfmk/mach_debug/ipc_info.h) */
static struct { uint64_t obj, off; } *seen;

static bool
first_time(uint64_t obj, uint64_t off)
{
	uint64_t h = (obj * 0x9e3779b97f4a7c15ull) ^ (off * 0xc2b2ae3d27d4eb4full);
	for (unsigned i = (unsigned)(h >> 40) & (SEEN - 1), k = 0; k < SEEN; i = (i + 1) & (SEEN - 1), k++) {
		if (seen[i].obj == obj && seen[i].off == off)
			return false;
		if (!seen[i].obj) {
			seen[i].obj = obj;
			seen[i].off = off;
			return true;
		}
	}
	return true;
}

struct group { uint64_t size, pages; uint32_t tag, n; };
struct owner { int pid; char name[64]; double foot, mapped; uint32_t regions, entries; struct group *g; unsigned ng; };

static int
by_gap(const void *a, const void *b)
{
	const struct owner *x = a, *y = b;
	const double d = (y->mapped - y->foot) - (x->mapped - x->foot);
	return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static int
by_pages(const void *a, const void *b)
{
	const uint64_t x = ((const struct group *)a)->pages, y = ((const struct group *)b)->pages;
	return x < y ? 1 : x > y ? -1 : 0;
}

static int
maps(void)
{
	kern_return_t (*region)(mach_port_t, uint64_t *, uint64_t *, natural_t *, vm_region_recurse_info_t, mach_msg_type_number_t *) =
	    (__typeof__(region))dlsym(RTLD_DEFAULT, "mach_vm_region_recurse");
	kern_return_t (*kobject)(mach_port_t, mach_port_name_t, natural_t *, uint64_t *) = (__typeof__(kobject))dlsym(RTLD_DEFAULT, "mach_port_kobject");
	static int pids[4096];
	static struct owner o[4096];
	const double m = vm_kernel_page_size / 1048576.0;
	const int n = proc_listallpids(pids, sizeof(pids));
	int got = 0, refused = 0;
	double all = 0, foot = 0;
	seen = calloc(SEEN, sizeof(*seen));
	if (!region || !seen)
		return 1;
	for (int i = 0; i < n && i < 4096; i++) {
		mach_port_t t = MACH_PORT_NULL;
		struct rusage_info_v4 r;
		if (pids[i] == 0 || task_for_pid(mach_task_self(), pids[i], &t) != KERN_SUCCESS) {
			refused += pids[i] != 0;
			continue;
		}
		struct owner *w = &o[got++];
		w->pid = pids[i];
		proc_name(pids[i], w->name, sizeof(w->name));
		memset(&r, 0, sizeof(r));
		if (proc_pid_rusage(pids[i], RUSAGE_INFO_V4, (rusage_info_t *)&r) == 0)
			w->foot = r.ri_phys_footprint / 1048576.0;
		foot += w->foot;
		w->g = calloc(512, sizeof(*w->g));
		for (uint64_t a = 0;;) {
			vm_region_submap_info_data_64_t v;
			mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64;
			uint64_t len = 0;
			natural_t depth = 0;
			if (region(t, &a, &len, &depth, (vm_region_recurse_info_t)&v, &c) != KERN_SUCCESS)
				break;
			const uint64_t next = a + len;
			if (!v.is_submap && !v.external_pager && v.pages_resident) {
				w->regions++;
				if (first_time(c >= VM_REGION_SUBMAP_INFO_V2_COUNT_64 ? v.object_id_full : v.object_id, v.offset)) {
					w->mapped += v.pages_resident * m;
					unsigned k = 0;
					while (w->g && k < w->ng && (w->g[k].size != len || w->g[k].tag != v.user_tag))
						k++;
					if (w->g && k < 512) {
						if (k == w->ng)
							w->ng++;
						w->g[k].size = len;
						w->g[k].tag = v.user_tag;
						w->g[k].n++;
						w->g[k].pages += v.pages_resident;
					}
				}
			}
			if (next <= a)
				break;
			a = next;
		}
		all += w->mapped;
		mach_port_name_array_t names = NULL;
		mach_port_type_array_t types = NULL;
		mach_msg_type_number_t nn = 0, nt = 0;
		if (kobject && mach_port_names(t, &names, &nn, &types, &nt) == KERN_SUCCESS) {
			for (unsigned k = 0; k < nn; k++) {
				natural_t kind = 0;
				uint64_t at = 0;
				if ((types[k] & MACH_PORT_TYPE_SEND) && kobject(t, names[k], &kind, &at) == KERN_SUCCESS && kind == NAMED_ENTRY)
					w->entries++;
			}
			vm_deallocate(mach_task_self(), (vm_address_t)names, nn * sizeof(*names));
			vm_deallocate(mach_task_self(), (vm_address_t)types, nt * sizeof(*types));
		}
		mach_port_deallocate(mach_task_self(), t);
	}
	qsort(o, (size_t)got, sizeof(o[0]), by_gap);
	printf("-- maps of %d processes (%d refused): %.0f MB of anonymous memory mapped, footprints %.0f MB\n", got, refused, all, foot);
	printf("  mapped     foot  regions  entry ports\n");
	for (int i = 0; i < got && i < 25; i++)
		printf("%8.0f %8.0f %8u %8u  %5d %s\n", o[i].mapped, o[i].foot, o[i].regions, o[i].entries, o[i].pid, o[i].name);
	for (int i = 0; i < got && i < 4; i++) {
		printf("-- %s: its regions by size: MB, number, KB each, tag\n", o[i].name);
		qsort(o[i].g, o[i].ng, sizeof(struct group), by_pages);
		for (unsigned k = 0; k < o[i].ng && k < 14; k++)
			printf("%8.0f %6u x %8llu  %u\n", o[i].g[k].pages * m, o[i].g[k].n, (unsigned long long)(o[i].g[k].size >> 10), o[i].g[k].tag);
	}
	printf("-- most memory entry ports\n");
	for (int i = 0; i < got; i++)
		if (o[i].entries >= 40)
			printf("%8u  %5d %s\n", o[i].entries, o[i].pid, o[i].name);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "-m"))
		return maps();
	const int show = argc > 1 ? atoi(argv[1]) : 30;
	static int pids[4096];
	static struct one p[4096];
	const int n = proc_listallpids(pids, sizeof(pids));
	int got = 0, refused = 0;
	uint64_t foot = 0, rss = 0, wired = 0;
	for (int i = 0; i < n && i < 4096; i++) {
		struct rusage_info_v4 r;
		if (pids[i] == 0)
			continue;
		memset(&r, 0, sizeof(r));
		if (proc_pid_rusage(pids[i], RUSAGE_INFO_V4, (rusage_info_t *)&r) != 0) {
			refused++;
			continue;
		}
		struct one *o = &p[got++];
		o->pid = pids[i];
		proc_name(pids[i], o->name, sizeof(o->name));
		o->foot = r.ri_phys_footprint;
		o->rss = r.ri_resident_size;
		o->wired = r.ri_wired_size;
		foot += o->foot;
		rss += o->rss;
		wired += o->wired;
	}
	qsort(p, (size_t)got, sizeof(p[0]), by_foot);
	printf("%8s %8s %8s  footprint, resident, wired (MB)\n", "foot", "rss", "wired");
	for (int i = 0; i < got && i < show; i++)
		printf("%8.1f %8.1f %8.1f  %5d %s\n", p[i].foot / 1048576.0, p[i].rss / 1048576.0, p[i].wired / 1048576.0, p[i].pid, p[i].name);
	printf("%8.0f %8.0f %8.0f  all %d processes (%d refused)\n", foot / 1048576.0, rss / 1048576.0, wired / 1048576.0, got, refused);
	vm_statistics64_data_t v;
	mach_msg_type_number_t c = HOST_VM_INFO64_COUNT;
	if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&v, &c) == KERN_SUCCESS) {
		const double m = vm_kernel_page_size / 1048576.0;
		printf("pages (MB): anonymous %.0f, file %.0f, wired %.0f, compressor %.0f holding %.0f, free %.0f, speculative %.0f, purgeable %.0f\n",
		    v.internal_page_count * m, v.external_page_count * m, v.wire_count * m, v.compressor_page_count * m,
		    v.total_uncompressed_pages_in_compressor * m, v.free_count * m, v.speculative_count * m, v.purgeable_count * m);
		/* a footprint counts compressed pages too */
		const double left = (v.internal_page_count + (double)v.total_uncompressed_pages_in_compressor) * m - foot / 1048576.0;
		printf("anonymous, in no process: about %.0f MB\n", left);
	}
	zones();
	classes();
	return 0;
}
