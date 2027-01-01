/* tz.h. Project Relish, MIT. */
#include "tz.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

struct pa_alloc { uint64_t size, align, pa; };
struct pa_smc { uint64_t x[8]; };
#define PMEM_ALLOC	_IOWR('P', 1, struct pa_alloc)
#define PMEM_FREE	_IOW('P', 2, uint64_t)
#define PMEM_SMC	_IOWR('P', 3, struct pa_smc)

#define SMC64		0x40000000u
#define CALL(owner, service, n)	(SMC64 | (uint32_t)(owner) << 24 | (uint32_t)(service) << 8 | (uint32_t)(n))
#define VAL 0u
#define RO 1u
#define RW 2u
#define ARGS(n, a, b, c, d, e)	((n) | (a) << 4 | (b) << 6 | (c) << 8 | (d) << 10 | (e) << 12)
#define ARGS7(a, b, c, d, e, f, g)	(ARGS(7u, a, b, c, d, e) | (f) << 14 | (g) << 16)

static int mem = -1;
uint64_t tz_list;

int
tz_open(void)
{
	if (mem < 0)
		mem = open("/dev/pmem", O_RDWR);
	return mem < 0 ? -1 : 0;
}

uint64_t
tz_alloc(uint64_t size)
{
	struct pa_alloc a = { size, 0, 0 };
	return ioctl(mem, PMEM_ALLOC, &a) ? 0 : a.pa;
}

void tz_free(uint64_t pa) { if (pa) (void)ioctl(mem, PMEM_FREE, &pa); }
int tz_put(uint64_t pa, const void *buf, size_t n) { return pwrite(mem, buf, n, (off_t)pa) == (ssize_t)n ? 0 : -1; }
int tz_get(uint64_t pa, void *buf, size_t n) { return pread(mem, buf, n, (off_t)pa) == (ssize_t)n ? 0 : -1; }

uint32_t
tz_reg(uint64_t pa)
{
	uint32_t v = 0xffffffff;
	(void)pread(mem, &v, 4, (off_t)pa);
	return v;
}

/* up to four arguments go in registers; with more, the fourth register names a list of the rest */
static int
call(uint32_t fn, uint32_t args, const uint64_t *v, unsigned n, struct tz_answer *a)
{
	struct pa_smc s = { { fn, args } };
	memset(a, 0, sizeof(*a));
	for (unsigned i = 0; i < n && i < 4; i++)
		s.x[2 + i] = v[i];
	if (n > 4) {
		if ((!tz_list && (tz_list = tz_alloc(4096)) == 0) || tz_put(tz_list, v + 3, (n - 3) * sizeof(*v)))
			return -1;
		s.x[5] = tz_list;
	}
	const int e = ioctl(mem, PMEM_SMC, &s);
	a->ret = (int64_t)(int32_t)s.x[0];
	a->result = s.x[1];
	a->type = s.x[2];
	a->data = s.x[3];
	return e;
}

uint32_t
tz_version(struct tz_answer *a)
{
	const uint64_t feature = 10;	/* QSEE */
	return call(CALL(2, 6, 3), ARGS(1u, VAL, 0, 0, 0, 0), &feature, 1, a) || a->ret ? 0 : (uint32_t)a->result;
}

int
tz_lookup(const char *name, struct tz_answer *a)
{
	char n[64] = "";
	strlcpy(n, name, sizeof(n));
	uint64_t v[2] = { tz_alloc(4096), strlen(n) };
	if (!v[0] || tz_put(v[0], n, sizeof(n)))
		return tz_free(v[0]), -1;
	const int e = call(CALL(50, 1, 3), ARGS(2u, RW, VAL, 0, 0, 0), v, 2, a);
	tz_free(v[0]);
	return e;
}

int
tz_load(const char *dir, const char *name, struct tz_answer *a)
{
	char p[1024];
	struct stat st;
	uint64_t mdt = 0, all = 0;
	int parts = 0;
	for (int i = -1; i < 64; i++) {
		snprintf(p, sizeof(p), i < 0 ? "%s/%s.mdt" : "%s/%s.b%02d", dir, name, i);
		if (stat(p, &st))
			break;
		if (i < 0)
			mdt = (uint64_t)st.st_size;
		all += (uint64_t)st.st_size;
		parts++;
	}
	if (parts < 2)
		return errno = ENOENT, -1;
	uint64_t pa = tz_alloc((all + 0xfff) & ~0xfffull), at = pa;
	if (!pa)
		return errno = ENOMEM, -1;
	static char buf[1 << 18];
	for (int i = -1; i < parts - 1; i++) {
		snprintf(p, sizeof(p), i < 0 ? "%s/%s.mdt" : "%s/%s.b%02d", dir, name, i);
		const int f = open(p, O_RDONLY);
		ssize_t n = f < 0 ? -1 : 0;
		while (f >= 0 && (n = read(f, buf, sizeof(buf))) > 0) {
			if (at + (uint64_t)n > pa + all || tz_put(at, buf, (size_t)n)) {
				n = -1;
				break;
			}
			at += (uint64_t)n;
		}
		if (f >= 0)
			close(f);
		if (n < 0)
			return tz_free(pa), -1;
	}
	if (at != pa + all)
		return tz_free(pa), errno = EIO, -1;
	printf("  %d files, %llu bytes, at 0x%llx\n", parts, (unsigned long long)all, (unsigned long long)pa);
	fflush(stdout);
	const uint64_t v[3] = { mdt, all, pa };
	const int e = call(CALL(50, 1, 1), ARGS(3u, VAL, VAL, VAL, 0, 0), v, 3, a);
	tz_free(pa);			/* QSEE has copied it into its own memory */
	return e;
}

int
tz_unload(uint32_t app, struct tz_answer *a)
{
	const uint64_t v = app;
	return call(CALL(50, 1, 2), ARGS(1u, VAL, 0, 0, 0, 0), &v, 1, a);
}

/* the program is the first argument, as Android's driver does it, not a part of the call's number */
int
tz_send(uint32_t app, uint64_t req, uint32_t req_len, uint64_t rsp, uint32_t rsp_len, uint64_t table, struct tz_answer *a)
{
	const uint64_t v[7] = { app, req, req_len, rsp, rsp_len, table, TZ_TABLE };
	if (!table)
		return call(CALL(48, 0, 1), ARGS(5u, VAL, RW, VAL, RW, VAL), v, 5, a);
	return call(CALL(48, 0, 6), ARGS7(VAL, RW, VAL, RW, VAL, RW, VAL), v, 7, a);
}

int
tz_listen(uint32_t id, uint64_t pa, uint32_t len, struct tz_answer *a)
{
	const uint64_t v[3] = { id, pa, len };
	return call(CALL(50, 2, 1), ARGS(3u, VAL, RW, VAL, 0, 0), v, 3, a);
}

int
tz_deaf(uint32_t id, struct tz_answer *a)
{
	const uint64_t v = id;
	return call(CALL(50, 2, 2), ARGS(1u, VAL, 0, 0, 0, 0), &v, 1, a);
}

int
tz_reply(uint32_t id, uint32_t status, uint64_t table, struct tz_answer *a)
{
	const uint64_t v[4] = { id, status, table, TZ_TABLE };
	if (!table)
		return call(CALL(50, 2, 3), ARGS(2u, VAL, VAL, 0, 0, 0), v, 2, a);
	return call(CALL(50, 2, 5), ARGS(4u, VAL, VAL, RW, VAL, 0), v, 4, a);
}

int
tz_log(uint64_t pa, uint32_t len, struct tz_answer *a)
{
	const uint64_t v[2] = { pa, len };
	return call(CALL(50, 1, 6), ARGS(2u, RW, VAL, 0, 0, 0), v, 2, a);
}
