/* Which files are open, by any process, and whether each writer appends. For relish-clean.c: what is written to is never deleted, and only emptied when
 * every writer appends (else it would go on at its old place, behind a hole). iOS's SDK has no <libproc.h>; the structures are xnu's (bsd/sys/proc_info.h). MIT. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/types.h>

int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int size);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int size);
int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

struct of_fd { int32_t fd; uint32_t type; };
struct of_info {			/* vnode_fdinfo */
	uint32_t openflags, status; off_t offset; int32_t type; uint32_t guard;
	uint32_t dev; uint16_t mode, nlink; uint64_t ino; uint32_t uid, gid; int64_t times[8]; off_t size; int64_t blocks; int32_t blksize; uint32_t flags, gen, rdev; int64_t spare[2];
	int vtype, pad; fsid_t fsid;
};
struct of_open { uint64_t ino; uint32_t dev; int writes, appends; };
static struct of_open *of_all;
static size_t of_n, of_room;
static int of_known;			/* 1: every process could be asked */

static void
of_look(void)
{
	int n = proc_listpids(1 /* PROC_ALL_PIDS */, 0, NULL, 0), me = getpid();
	of_known = 0;
	of_n = 0;
	if (n <= 0)
		return;
	const int room = n + 256 * (int)sizeof(pid_t);
	pid_t *p = calloc(1, (size_t)room);
	n = p ? proc_listpids(1, 0, p, room) : 0;
	of_known = n > 0 && n < room;
	for (int i = 0; i < n / (int)sizeof(pid_t); i++) {
		if (p[i] <= 0 || p[i] == me)
			continue;
		errno = 0;
		int m = proc_pidinfo(p[i], 1 /* PROC_PIDLISTFDS */, 0, NULL, 0);
		if (m <= 0) {
#ifdef TESTING
			if (errno == EPERM && getenv("TEST_NOT_ROOT"))
				continue;
#endif
			if (errno && errno != ESRCH)
				of_known = 0;
			continue;
		}
		const int fr = m + 64 * (int)sizeof(struct of_fd);
		struct of_fd *f = malloc((size_t)fr);
		errno = 0;
		m = f ? proc_pidinfo(p[i], 1, 0, f, fr) : 0;
		if (!f || m >= fr || (m <= 0 && errno != ESRCH))
			of_known = 0;
		for (int k = 0; k < m / (int)sizeof(*f); k++) {
			struct of_info v;
			if (f[k].type != 1 /* a file */ || proc_pidfdinfo(p[i], f[k].fd, 1 /* PROC_PIDFDVNODEINFO */, &v, sizeof(v)) != (int)sizeof(v))
				continue;
			if (of_n == of_room) {
				struct of_open *g = realloc(of_all, (of_room ? of_room * 2 : 4096) * sizeof(*g));
				if (!g) {
					of_known = 0;
					break;
				}
				of_all = g;
				of_room = of_room ? of_room * 2 : 4096;
			}
			of_all[of_n++] = (struct of_open){ v.ino, v.dev, (v.openflags & 2 /* FWRITE */) != 0, (v.openflags & O_APPEND) != 0 };
		}
		free(f);
	}
	free(p);
}

/* 0 not open, 1 open, 2 open and written to by appending only, 3 written to in another way, 4 not known */
static int
of_state(const struct stat *s)
{
	int r = of_known ? 0 : 4;
	for (size_t i = 0; i < of_n; i++)
		if (of_all[i].ino == s->st_ino && of_all[i].dev == (uint32_t)s->st_dev) {
			const int now = !of_all[i].writes ? 1 : of_all[i].appends ? 2 : 3;
			r = r == 4 ? now : now > r ? now : r;
		}
	return r;
}
