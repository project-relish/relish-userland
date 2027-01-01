/*
 * libQSEEComAPI.so's calls, with /dev/pmem (tz.c) in place of Android's /dev/qseecom, and ION's shared memory. A buffer that TrustZone sees is physical
 * memory of the kernel's; the library works on a copy of it in our process, which goes there before a command and comes back after it.
 * While a program in TrustZone runs, it may ask for one of our services (files): the command then waits until that service has answered.
 * A state file says what we hold, so that a run that was cut off is cleaned up by the next one, without a restart of the phone. Project Relish, MIT.
 */
#include "host.h"
#include "tz.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

const char *qsee_images = "/var/local/fp/image";
static char state_path[256];
static pthread_mutex_t held_m = PTHREAD_MUTEX_INITIALIZER, send_m = PTHREAD_MUTEX_INITIALIZER;
static struct { char kind; uint64_t v; } held[64];		/* a: program, l: service, m: memory, g: the log's memory (stays until the phone restarts) */

/* which start of the phone this is; the clock will not do, it is set late */
static unsigned long
boot_time(void)
{
	unsigned long h = 5381;
#ifdef __APPLE__
	char t[80] = "";
	size_t n = sizeof(t) - 1;
	sysctlbyname("kern.bootsessionuuid", t, &n, NULL, 0);
	for (const char *p = t; *p; p++)
		h = h * 33 + (unsigned char)*p;
#endif
	return h;
}

static void
save(void)
{
	char p[300];
	snprintf(p, sizeof(p), "%s.new", state_path);
	FILE *f = fopen(p, "w");
	if (!f)
		return;
	fprintf(f, "b %lx\n", boot_time());
	for (int i = 0; i < 64; i++)
		if (held[i].kind)
			fprintf(f, "%c %llx\n", held[i].kind, (unsigned long long)held[i].v);
	fclose(f);
	rename(p, state_path);
}

static void
hold(char kind, uint64_t v)
{
	pthread_mutex_lock(&held_m);
	for (int i = 0; i < 64; i++) {
		if (held[i].kind == 0) {
			held[i].kind = kind, held[i].v = v;
			break;
		}
	}
	save();
	pthread_mutex_unlock(&held_m);
}

static void
let_go(char kind, uint64_t v)
{
	pthread_mutex_lock(&held_m);
	for (int i = 0; i < 64; i++)
		if (held[i].kind == kind && held[i].v == v)
			held[i].kind = 0;
	save();
	pthread_mutex_unlock(&held_m);
}

static uint64_t
mem(uint64_t n)
{
	const uint64_t pa = tz_alloc(n);
	if (pa)
		hold('m', pa);
	else
		host_log(6, "qsee", "no %llu bytes in one piece: %s", (unsigned long long)n, strerror(errno));
	return pa;
}
static void mem_free(uint64_t pa) { if (pa) { tz_free(pa); let_go('m', pa); } }

/* ---- TrustZone's log ---- */
#define LOG 0x8000u
static uint64_t log_pa;
static uint32_t log_at;
void
qsee_print_log(int all)
{
	static uint8_t b[LOG];
	static char line[400];
	static size_t k;
	static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	if (!log_pa || host_quiet)
		return;
	pthread_mutex_lock(&m);
	if (tz_get(log_pa, b, sizeof(b)) == 0) {
		const uint32_t room = LOG - 4, wrap = b[0] | (uint32_t)b[1] << 8, off = (b[2] | (uint32_t)b[3] << 8) % room;
		if (all)
			log_at = wrap ? (off + 1) % room : 0;
		for (; log_at != off; log_at = (log_at + 1) % room) {
			const char c = (char)b[4 + log_at];
			if (c >= 32 && c < 127 && k < sizeof(line) - 1)
				line[k++] = c;
			else if ((c == '\n' || c == '\r') && k) {
				line[k] = 0;
				host_log(4, "TrustZone:", "%s", line);
				k = 0;
			}
		}
	}
	pthread_mutex_unlock(&m);
}

/* ---- ION ---- */
static struct ion { int fd; uint64_t pa; size_t n; uint8_t *at; } ions[16];
static pthread_mutex_t ion_m = PTHREAD_MUTEX_INITIALIZER;
static struct ion *ion_of(int fd) { for (int i = 0; i < 16; i++) if (ions[i].fd == fd && fd) return &ions[i]; return NULL; }
static int ion_open(void) { return FAKE_FD + 3; }
static int
ion_alloc_fd(int fd, size_t n, size_t align, unsigned heaps, unsigned fl, int *out)
{
	(void)fd, (void)align, (void)heaps, (void)fl;
	n = (n + 0x3fff) & ~0x3fffull;
	int e = -12;
	pthread_mutex_lock(&ion_m);
	for (int i = 0; i < 16; i++) {
		if (ions[i].fd)
			continue;
		uint64_t pa = mem(n);
		uint8_t *at = pa ? calloc(1, n) : NULL;
		if (!at) {
			mem_free(pa);
			break;
		}
		ions[i] = (struct ion){ FAKE_FD + 16 + i, pa, n, at };
		*out = ions[i].fd;
		e = 0;
		break;
	}
	pthread_mutex_unlock(&ion_m);
	return e;
}
static int
ion_close(int fd)
{
	pthread_mutex_lock(&ion_m);
	struct ion *i = ion_of(fd);
	if (i) {
		mem_free(i->pa);
		free(i->at);
		memset(i, 0, sizeof(*i));
	}
	pthread_mutex_unlock(&ion_m);
	return 0;
}
void *ion_map(int fd, size_t n) { const struct ion *i = ion_of(fd); return i && n <= i->n ? i->at : NULL; }
int ion_is(const void *p) { for (int i = 0; i < 16; i++) if (ions[i].fd && ions[i].at == p) return 1; return 0; }

/* ---- our services for its programs ---- */
struct handle { uint8_t *buf; uint64_t pa; uint32_t len, app; int ours; };		/* the library sees only buf */
static struct lst { struct handle h; uint32_t id; int asked, answered; } lsts[8];
static pthread_mutex_t lst_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lst_ask = PTHREAD_COND_INITIALIZER, lst_done = PTHREAD_COND_INITIALIZER;

static int
QSEECom_register_listener(struct handle **h, uint32_t id, uint32_t len, uint32_t fl)
{
	struct tz_answer a;
	(void)fl;
	len = (len + 0xfff) & ~0xfffu;
	for (int i = 0; i < 8; i++) {
		struct lst *l = &lsts[i];
		if (l->id)
			continue;
		if ((l->h.pa = mem(len)) == 0)
			return -1;
		l->h.buf = calloc(1, len);
		l->h.len = len;
		pthread_mutex_lock(&send_m);
		const int e = tz_listen(id, l->h.pa, len, &a);
		pthread_mutex_unlock(&send_m);
		host_log(e || a.ret || a.result ? 6 : 4, "qsee", "service 0x%x: %lld, %lld", id, (long long)a.ret, (long long)a.result);
		if (e || a.ret || a.result) {
			mem_free(l->h.pa);
			free(l->h.buf);
			memset(l, 0, sizeof(*l));
			return -1;
		}
		hold('l', id);
		l->id = id;
		*h = &l->h;
		return 0;
	}
	return -1;
}
static int QSEECom_unregister_listener(struct handle *h) { (void)h; return 0; }		/* qsee_close does it */

static int
QSEECom_receive_req(struct handle *h, void *b, uint32_t n)
{
	struct lst *l = (struct lst *)h;
	pthread_mutex_lock(&lst_m);
	while (!l->asked)
		pthread_cond_wait(&lst_ask, &lst_m);
	l->asked = 0;
	pthread_mutex_unlock(&lst_m);
	memcpy(b, h->buf, n < h->len ? n : h->len);
	return 0;
}

static int
QSEECom_send_resp(struct handle *h, const void *b, uint32_t n)
{
	struct lst *l = (struct lst *)h;
	memcpy(h->buf, b, n < h->len ? n : h->len);
	pthread_mutex_lock(&lst_m);
	l->answered = 1;
	pthread_cond_broadcast(&lst_done);
	pthread_mutex_unlock(&lst_m);
	return 0;
}

/* a program wants service id: its thread does it. 0: done */
static int
serve(uint32_t id)
{
	struct lst *l = NULL;
	for (int i = 0; i < 8; i++)
		if (lsts[i].id == id)
			l = &lsts[i];
	if (!l) {
		host_log(5, "qsee", "a program asks for the service 0x%x, which we do not have", id);
		return -1;
	}
	if (tz_get(l->h.pa, l->h.buf, l->h.len))
		return -1;
	if (host_verbose) {
		const uint32_t *w = (const void *)l->h.buf;
		char s[120];
		size_t k = 0;
		for (size_t i = 4; i < 110 && k < sizeof(s) - 1; i++)
			if (l->h.buf[i] >= 32 && l->h.buf[i] < 127)
				s[k++] = (char)l->h.buf[i];
		s[k] = 0;
		host_log(4, "qsee", "service 0x%x, what %u: %s", id, w[0], s);
	}
	struct timespec t;
	struct timeval v;
	gettimeofday(&v, NULL);
	t.tv_sec = v.tv_sec + 10;
	t.tv_nsec = v.tv_usec * 1000;
	int e = 0;
	pthread_mutex_lock(&lst_m);
	l->answered = 0;
	l->asked = 1;
	pthread_cond_broadcast(&lst_ask);
	while (!l->answered && e == 0)
		e = pthread_cond_timedwait(&lst_done, &lst_m, &t);
	pthread_mutex_unlock(&lst_m);
	if (e)
		return host_log(6, "qsee", "the service 0x%x does not answer", id), -1;
	return tz_put(l->h.pa, l->h.buf, l->h.len);
}

/* ---- programs and commands ---- */
static uint64_t table_pa;
static int
bad(const char *what, const char *name, const struct tz_answer *a)
{
	host_log(6, "qsee", "%s %s: monitor %lld, result %lld (0x%llx), data %lld", what, name, (long long)a->ret, (long long)(int32_t)a->result,
	    (unsigned long long)a->result, (long long)a->data);
	qsee_print_log(0);
	errno = EIO;
	return -1;
}

static int
run(uint32_t app, uint64_t req, uint32_t rl, uint64_t rsp, uint32_t pl, const uint32_t table[8], struct tz_answer *a)
{
	static const uint32_t none[8];
	if (tz_put(table_pa, table ? table : none, TZ_TABLE) || tz_send(app, req, rl, rsp, pl, table_pa, a))
		return -1;
	while (a->ret == 0 && a->result == TZ_INCOMPLETE) {
		const uint32_t id = (uint32_t)a->data;
		const int e = serve(id);
		if (tz_put(table_pa, none, TZ_TABLE) || tz_reply(id, e ? 0xffffffffu : 0, table_pa, a))
			return -1;
	}
	return a->ret || a->result ? -2 : 0;
}

static int
QSEECom_start_app(struct handle **out, const char *dir, const char *name, uint32_t len)
{
	struct tz_answer a;
	struct stat st;
	char p[512];
	(void)dir;
	*out = NULL;
	struct handle *h = calloc(1, sizeof(*h));
	h->len = (len + 0x3fff) & ~0x3fffu;
	pthread_mutex_lock(&send_m);
	int e = tz_lookup(name, &a);
	if (e == 0 && a.ret == 0 && a.result == 0 && a.type == 0xEE01) {
		h->app = (uint32_t)a.data;
	} else {
		snprintf(p, sizeof(p), "%s/%s.mdt", qsee_images, name);
		if (stat(p, &st)) {
			pthread_mutex_unlock(&send_m);
			host_log(6, "qsee", "%s: not running and not in %s", name, qsee_images);
			free(h);
			return errno = ENOENT, -1;
		}
		e = tz_load(qsee_images, name, &a);
		if (e || a.ret || a.result || a.type != 0xEE01) {
			pthread_mutex_unlock(&send_m);
			free(h);
			return e ? host_log(6, "qsee", "%s: %s", name, strerror(errno)), -1 : bad("not started:", name, &a);
		}
		h->app = (uint32_t)a.data;
		h->ours = 1;
		hold('a', h->app);
	}
	pthread_mutex_unlock(&send_m);
	h->pa = mem(h->len);
	h->buf = calloc(1, h->len);
	if (!h->pa)
		return -1;
	host_log(4, "qsee", "%s is program %u", name, h->app);
	*out = h;
	return 0;
}

static int
QSEECom_shutdown_app(struct handle **hp)
{
	struct tz_answer a;
	struct handle *h = *hp;
	if (!h)
		return errno = EINVAL, -1;
	if (h->ours) {
		pthread_mutex_lock(&send_m);
		const int e = tz_unload(h->app, &a);
		pthread_mutex_unlock(&send_m);
		if (e || a.ret || a.result)
			bad("not ended:", "program", &a);
		let_go('a', h->app);
	}
	mem_free(h->pa);
	free(h->buf);
	free(h);
	*hp = NULL;
	return 0;
}

/* req and rsp may lie in the shared buffer or anywhere else; then they are copied */
static int
command(struct handle *h, void *req, uint32_t rl, void *rsp, uint32_t pl, const uint32_t table[8])
{
	struct tz_answer a = { 0 };
	const int in = (uint8_t *)req >= h->buf && (uint8_t *)req < h->buf + h->len, back = (uint8_t *)rsp >= h->buf && (uint8_t *)rsp < h->buf + h->len;
	const uint64_t ro = in ? (uint64_t)((uint8_t *)req - h->buf) : 0, po = back ? (uint64_t)((uint8_t *)rsp - h->buf) : (ro + rl + 63) & ~63ull;
	if (ro + rl > h->len || po + pl > h->len)
		return errno = EINVAL, -1;
	if (!in)
		memcpy(h->buf + ro, req, rl);
	if (!back)
		memset(h->buf + po, 0, pl);
	const uint64_t n = po + pl > ro + rl ? po + pl : ro + rl;
	if (tz_put(h->pa, h->buf, (n + 3) & ~3ull))
		return -1;
	const int e = run(h->app, h->pa + ro, rl, h->pa + po, pl, table, &a);
	if (e == -1)
		return host_log(6, "qsee", "no call to TrustZone: %s", strerror(errno)), -1;
	if (e)
		return bad("refused:", "a command", &a);
	if (tz_get(h->pa, h->buf, (n + 3) & ~3ull))
		return -1;
	if (!back)
		memcpy(rsp, h->buf + po, pl);
	return 0;
}

static int
QSEECom_send_cmd(struct handle *h, void *req, uint32_t rl, void *rsp, uint32_t pl)
{
	if (!h)
		return errno = EINVAL, -1;
	pthread_mutex_lock(&send_m);
	const int e = command(h, req, rl, rsp, pl, NULL);
	pthread_mutex_unlock(&send_m);
	return e;
}

static int64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

/* the same, with shared memory: its physical address goes into the command at the place the library names */
struct ion_data { int32_t fd; uint32_t at; };
static int
QSEECom_send_modified_cmd(struct handle *h, void *req, uint32_t rl, void *rsp, uint32_t pl, const struct ion_data d[4])
{
	uint32_t table[8] = { 0 };
	struct ion *used[4] = { NULL };
	if (!h)
		return errno = EINVAL, -1;
	for (int i = 0; i < 4; i++) {
		if (d[i].fd <= 0)
			continue;
		if ((used[i] = ion_of(d[i].fd)) == NULL || d[i].at + 8 > rl)
			return errno = EINVAL, -1;
		*(uint64_t *)(void *)((uint8_t *)req + d[i].at) = used[i]->pa;
		table[2 * i] = 1u << 31 | 1u << 30 | (d[i].at & 0x3fffffff);	/* one piece, a 64 bit address, where it stands */
		table[2 * i + 1] = (uint32_t)used[i]->n;
	}
	pthread_mutex_lock(&send_m);
	uint32_t was[3] = { 0 };
	int e = 0;
	for (int i = 0; i < 4; i++) {
		if (used[i]) {
			if (i == 0)
				memcpy(was, used[i]->at, 12);
			e |= tz_put(used[i]->pa, used[i]->at, used[i]->n);
		}
	}
	const int64_t t = ms();
	if (!e)
		e = command(h, req, rl, rsp, pl, table);
	for (int i = 0; i < 4; i++)
		if (used[i])
			e |= tz_get(used[i]->pa, used[i]->at, used[i]->n);
	pthread_mutex_unlock(&send_m);
	if (used[0]) {
		uint32_t now[8];
		memcpy(now, used[0]->at, sizeof(now));
		host_log(now[3] || e ? 5 : 3, "qsee", "command %u/%u: answer %d, 0x%x, %lld ms", was[1], was[2], e, now[3], (long long)(ms() - t));
		if (now[3] || e)
			qsee_print_log(0);
	}
	return e;
}

int
qsee_open(const char *state)
{
	struct tz_answer a;
	struct { char kind; unsigned long long v; } old[64];
	int n = 0;
	unsigned long long boot = 0;
	char k;
	snprintf(state_path, sizeof(state_path), "%s", state);
	if (tz_open())
		return -1;
	FILE *f = fopen(state, "r");
	if (f) {
		if (fscanf(f, " %c %llx", &k, &boot) == 2 && k == 'b' && (unsigned long)boot == boot_time())
			while (n < 64 && fscanf(f, " %c %llx", &old[n].kind, &old[n].v) == 2)
				n++;
		fclose(f);
	}
	/* first what uses the memory, then the memory */
	for (const char *s = "almg"; *s; s++) {
		for (int i = 0; i < n; i++) {
			if (old[i].kind != *s)
				continue;
			if (*s == 'a')
				(void)tz_unload((uint32_t)old[i].v, &a);
			else if (*s == 'l')
				(void)tz_deaf((uint32_t)old[i].v, &a);
			else if (*s == 'm')
				tz_free(old[i].v);
			else
				log_pa = old[i].v, hold('g', log_pa);
			if (*s == 'a' || *s == 'l')
				host_log(4, "qsee", "left from before: %s %llu ended (%lld, %lld)", *s == 'a' ? "program" : "service", old[i].v, (long long)a.ret,
				    (long long)a.result);
		}
	}
	tz_list = mem(4096);
	table_pa = mem(4096);
	if (!tz_list || !table_pa)
		return -1;
	if (!log_pa && (log_pa = tz_alloc(LOG)) != 0) {
		if (tz_log(log_pa, LOG, &a) || a.ret || a.result) {
			host_log(5, "qsee", "TrustZone keeps its log to itself (%lld, %lld)", (long long)a.ret, (long long)a.result);
			tz_free(log_pa);
			log_pa = 0;
		} else {
			hold('g', log_pa);
		}
	} else if (log_pa) {
		uint16_t at[2];
		if (tz_get(log_pa, at, 4) == 0)
			log_at = at[1] % (LOG - 4);
	}
	return 0;
}

void
qsee_close(void)
{
	struct tz_answer a;
	pthread_mutex_lock(&send_m);
	for (int i = 0; i < 64; i++)
		if (held[i].kind == 'a')
			(void)tz_unload((uint32_t)held[i].v, &a), held[i].kind = 0;
	for (int i = 0; i < 64; i++)
		if (held[i].kind == 'l')
			(void)tz_deaf((uint32_t)held[i].v, &a), held[i].kind = 0;
	for (int i = 0; i < 64; i++)
		if (held[i].kind == 'm')
			tz_free(held[i].v), held[i].kind = 0;
	save();
	pthread_mutex_unlock(&send_m);
}

#define S(n) { #n, (void *)n }
const struct fn qsee_fns[] = {
	S(QSEECom_start_app), S(QSEECom_shutdown_app), S(QSEECom_send_cmd), S(QSEECom_send_modified_cmd), S(QSEECom_register_listener),
	S(QSEECom_unregister_listener), S(QSEECom_receive_req), S(QSEECom_send_resp), S(ion_open), S(ion_alloc_fd), S(ion_close), { NULL, NULL }
};
