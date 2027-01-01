/*
 * The functions Android's C library, libutils, liblog and libcutils would give a vendor library, on top of this system's own. Only what
 * the fingerprint and file service libraries ask for. Numbers and layouts (errors, open flags, stat, locks) are Linux's for arm64. Project Relish, MIT.
 */
#include "host.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#ifndef __APPLE__
#include <sys/vfs.h>
#endif
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

const char *host_root = "/var/local/fp/root";
int host_verbose, host_quiet;

/* ---- what it says ---- */
void
host_log(int prio, const char *tag, const char *fmt, ...)
{
	static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	char s[1400];
	struct timespec t;
	va_list ap;
	if (host_quiet || (prio <= 2 && !host_verbose))
		return;
	va_start(ap, fmt);
	vsnprintf(s, sizeof(s), fmt, ap);
	va_end(ap);
	size_t n = strlen(s);
	while (n && (s[n - 1] == '\n' || s[n - 1] == ' '))
		s[--n] = 0;
	clock_gettime(CLOCK_MONOTONIC, &t);
	pthread_mutex_lock(&m);
	printf("%5ld.%03ld %c %s %s\n", (long)(t.tv_sec % 100000), t.tv_nsec / 1000000, prio >= 6 ? 'E' : prio == 5 ? 'W' : ' ', tag ? tag : "", s);
	fflush(stdout);
	pthread_mutex_unlock(&m);
}

struct av { uint8_t *stack, *gr, *vr; int32_t gr_offs, vr_offs; };

static uint64_t
next_int(struct av *a)
{
	uint8_t *p;
	if (a->gr_offs < 0) {
		p = a->gr + a->gr_offs;
		a->gr_offs += 8;
	} else {
		p = a->stack;
		a->stack += 8;
	}
	return *(uint64_t *)(void *)p;
}

static double
next_fp(struct av *a)
{
	uint8_t *p;
	if (a->vr_offs < 0) {
		p = a->vr + a->vr_offs;
		a->vr_offs += 16;
	} else {
		p = a->stack;
		a->stack += 8;
	}
	return *(double *)(void *)p;
}

int
b_vsnprintf(char *d, size_t n, const char *f, struct av *list)
{
	struct av a = *list;
	size_t o = 0;
#define PUT(...) do { const int k_ = snprintf(o < n ? d + o : NULL, o < n ? n - o : 0, __VA_ARGS__); if (k_ > 0) o += (size_t)k_; } while (0)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#pragma GCC diagnostic ignored "-Wformat-security"
	if (n)
		d[0] = 0;
	while (*f) {
		const char *p = strchr(f, '%');
		const size_t plain = p ? (size_t)(p - f) : strlen(f);
		if (plain) {
			PUT("%.*s", (int)plain, f);
			f += plain;
			continue;
		}
		char spec[64];
		size_t s = 0;
		int longs = 0, star[2] = { 0, 0 }, stars = 0;
		spec[s++] = *f++;
		while (*f && strchr("-+ #0123456789.*'", *f) && s < 40) {
			if (*f == '*' && stars < 2)
				star[stars++] = (int)next_int(&a);
			spec[s++] = *f++;
		}
		while (*f && strchr("hlLqjzt", *f)) {
			if (strchr("lqjzt", *f))
				longs++;
			if (*f == 'h' && s < 50)
				spec[s++] = 'h';
			f++;
		}
		const char c = *f ? *f++ : 0;
#define ONE(v) do { if (stars == 0) PUT(spec, v); else if (stars == 1) PUT(spec, star[0], v); else PUT(spec, star[0], star[1], v); } while (0)
		switch (c) {
		case '%': PUT("%%"); break;
		case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
			const uint64_t v = next_int(&a);
			if (longs) {
				spec[s++] = 'l', spec[s++] = 'l';
				spec[s++] = c, spec[s] = 0;
				ONE((unsigned long long)v);
			} else {
				spec[s++] = c, spec[s] = 0;
				ONE((unsigned)v);
			}
			break;
		}
		case 'c': spec[s++] = c, spec[s] = 0; ONE((int)next_int(&a)); break;
		case 'p': spec[s++] = c, spec[s] = 0; ONE((void *)next_int(&a)); break;
		case 's': {
			const char *v = (const char *)next_int(&a);
			spec[s++] = c, spec[s] = 0;
			ONE(v ? v : "(null)");
			break;
		}
		case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
			spec[s++] = c, spec[s] = 0;
			ONE(next_fp(&a));
			break;
		default: spec[s] = 0; PUT("%s%c", spec, c ? c : '%'); break;
		}
	}
#pragma GCC diagnostic pop
	return (int)o;
}

int
b_log_vprint(int prio, const char *tag, const char *fmt, struct av *a)
{
	char s[1200];
	if (host_quiet || (prio <= 2 && !host_verbose))
		return 1;
	b_vsnprintf(s, sizeof(s), fmt, a);
	host_log(prio, tag, "%s", s);
	return 1;
}

int
b_vprintf(const char *fmt, struct av *a)
{
	char s[1200];
	const int n = b_vsnprintf(s, sizeof(s), fmt, a);
	host_log(4, "printf", "%s", s);
	return n;
}

int
b_vsscanf(const char *s, const char *fmt, struct av *list)
{
	struct av a = *list;
	void *p[12];
	for (int i = 0; i < 12; i++)
		p[i] = NULL;
	int want = 0;
	for (const char *f = fmt; *f; f++) {
		if (*f != '%')
			continue;
		if (f[1] == '%' || f[1] == '*') {
			f++;
			continue;
		}
		if (want < 12)
			p[want++] = (void *)next_int(&a);
	}
	return sscanf(s, fmt, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
}
extern int v_log_print(), v_printf(), v_snprintf(), v_sscanf(), v_path_dir();
static int b_vsnprintf_chk(char *d, size_t n, int fl, size_t room, const char *f, struct av *a) { (void)fl; return b_vsnprintf(d, n < room ? n : room, f, a); }
static int b_vsprintf_chk(char *d, int fl, size_t room, const char *f, struct av *a) { (void)fl; return b_vsnprintf(d, room > 1 << 20 ? 1 << 20 : room, f, a); }

/* ---- errors ---- */
static const struct { int here, there; const char *say; } errs[] = {
	{ EAGAIN, 11, "Try again" }, { EDEADLK, 35, "Deadlock" }, { ENAMETOOLONG, 36, "File name too long" }, { ENOSYS, 38, "Not implemented" },
	{ ENOTEMPTY, 39, "Directory not empty" }, { ELOOP, 40, "Too many links" }, { ETIMEDOUT, 110, "Timed out" }, { EOPNOTSUPP, 95, "Not supported" },
};
static int
there(int e)
{
	for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++)
		if (errs[i].here == e)
			return errs[i].there;
	return e;
}
static __thread int b_err;
static __thread char b_errs[64];
static int *b_errno(void) { b_err = there(errno); return &b_err; }
static char *
b_strerror(int e)
{
	for (size_t i = 0; i < sizeof(errs) / sizeof(errs[0]); i++)
		if (errs[i].there == e)
			return (char *)(uintptr_t)errs[i].say;
	snprintf(b_errs, sizeof(b_errs), "%s", strerror(e));
	return b_errs;
}

static void die(const char *why) { host_log(7, "host", "the library gave up: %s", why); qsee_print_log(0); fflush(stdout); _exit(86); }
static void b_stack_fail(void) { die("its stack was overwritten"); }
static void b_pure(void) { die("a pure virtual function was called"); }
static void b_abort(void) { die("abort"); }
static void b_abort_message(const char *s) { host_log(7, "host", "%s", s ? s : ""); }
static void b_assert2(const char *file, int line, const char *fn, const char *what) { host_log(7, "host", "%s:%d %s: %s", file, line, fn, what); die("assertion"); }
static int b_atexit(void (*f)(void *), void *a, void *d) { (void)f; (void)a; (void)d; return 0; }

/* ---- memory and strings ---- */
static void *b_new(size_t n) { void *p = calloc(1, n ? n : 1); if (!p) die("no memory"); return p; }
static void *b_memcpy_chk(void *d, const void *s, size_t n, size_t room) { if (n > room) die("memcpy beyond its buffer"); return memcpy(d, s, n); }
static void *b_memset_chk(void *d, int c, size_t n, size_t room) { if (n > room) die("memset beyond its buffer"); return memset(d, c, n); }
static size_t b_strlen_chk(const char *s, size_t room) { const size_t n = strlen(s); if (n >= room) die("string beyond its buffer"); return n; }
static char *b_strncpy_chk2(char *d, const char *s, size_t n, size_t room, size_t sroom) { (void)sroom; if (n > room) die("strncpy beyond its buffer"); return strncpy(d, s, n); }
static size_t
b_strlcpy(char *d, const char *s, size_t n)
{
	const size_t l = strlen(s);
	if (n) {
		const size_t k = l < n ? l : n - 1;
		memcpy(d, s, k);
		d[k] = 0;
	}
	return l;
}
static size_t
b_strlcat(char *d, const char *s, size_t n)
{
	const size_t l = strnlen(d, n);
	return l == n ? n + strlen(s) : l + b_strlcpy(d + l, s, n - l);
}
static size_t b_strlcpy_chk(char *d, const char *s, size_t n, size_t room) { if (n > room) die("strlcpy beyond its buffer"); return b_strlcpy(d, s, n); }
static size_t b_strlcat_chk(char *d, const char *s, size_t n, size_t room) { if (n > room) die("strlcat beyond its buffer"); return b_strlcat(d, s, n); }

/* android::String8: one pointer to the text, whose length stands 16 bytes before it */
static char *
str_new(const char *s, size_t n)
{
	uint8_t *b = b_new(24 + n + 1);
	*(uint32_t *)(void *)b = 1;
	*(uint64_t *)(void *)(b + 8) = n + 1;
	memcpy(b + 24, s, n);
	return (char *)b + 24;
}
static void b_str_ctor(char **t, const char *s) { *t = str_new(s ? s : "", s ? strlen(s) : 0); }
static void b_str_dtor(char **t) { if (*t) free(*t - 24); *t = NULL; }
static int
b_str_remove_all(char **t, const char *what)
{
	const size_t n = strlen(what);
	int any = 0;
	for (char *p; n && (p = strstr(*t, what)); any = 1)
		memmove(p, p + n, strlen(p + n) + 1);
	*(uint64_t *)(void *)(*t - 16) = strlen(*t) + 1;
	return any;
}
void
b_path_dir(char **t, char **out)
{
	const char *p = strrchr(*t, '/');
	*out = str_new(*t, p ? (size_t)(p - *t) : 0);
}

/* android::VectorImpl. Elements move as plain bytes, as Android's own types allow. */
struct vec;
struct vec_vt { void *dtor[2]; void (*construct)(const struct vec *, void *, size_t); void (*destroy)(const struct vec *, void *, size_t);
	void (*copy)(const struct vec *, void *, const void *, size_t); void (*splat)(const struct vec *, void *, const void *, size_t); };
struct vec { const struct vec_vt *vt; uint8_t *at; size_t n; uint32_t flags; size_t item; };
#define V_CTOR 1u
#define V_DTOR 2u
#define V_COPY 4u
static void b_vec_ctor(struct vec *v, size_t item, uint32_t flags) { v->vt = NULL; v->at = NULL; v->n = 0; v->flags = flags; v->item = item; }
static void b_vec_dtor(struct vec *v) { (void)v; }
static void
b_vec_clear(struct vec *v)
{
	if (v->at && !(v->flags & V_DTOR))
		v->vt->destroy(v, v->at, v->n);
	free(v->at);
	v->at = NULL;
	v->n = 0;
}
static void *b_vec_edit(struct vec *v) { return v->at; }
static uint8_t *
vec_gap(struct vec *v, size_t i, size_t n)
{
	uint8_t *p = realloc(v->at, (v->n + n) * v->item + 1);
	if (!p)
		die("no memory");
	v->at = p;
	memmove(p + (i + n) * v->item, p + i * v->item, (v->n - i) * v->item);
	v->n += n;
	return p + i * v->item;
}
static ssize_t
b_vec_insert(struct vec *v, const void *item, size_t i, size_t n)
{
	if (i > v->n)
		return -22;
	uint8_t *p = vec_gap(v, i, n);
	if (!item) {
		if (v->flags & V_CTOR)
			memset(p, 0, n * v->item);
		else
			v->vt->construct(v, p, n);
	} else if (v->flags & V_COPY) {
		for (size_t k = 0; k < n; k++)
			memcpy(p + k * v->item, item, v->item);
	} else {
		v->vt->splat(v, p, item, n);
	}
	return (ssize_t)i;
}
static ssize_t
b_vec_append(struct vec *v, const void *items, size_t n)
{
	const size_t i = v->n;
	uint8_t *p = vec_gap(v, i, n);
	if (v->flags & V_COPY)
		memcpy(p, items, n * v->item);
	else
		v->vt->copy(v, p, items, n);
	return (ssize_t)i;
}
static ssize_t b_vec_append_vec(struct vec *v, const struct vec *o) { return b_vec_append(v, o->at, o->n); }
static ssize_t
b_vec_remove(struct vec *v, size_t i, size_t n)
{
	if (i + n > v->n)
		return -75;
	if (!(v->flags & V_DTOR))
		v->vt->destroy(v, v->at + i * v->item, n);
	memmove(v->at + i * v->item, v->at + (i + n) * v->item, (v->n - i - n) * v->item);
	v->n -= n;
	return (ssize_t)i;
}

/* ---- locks: Android's are smaller than Apple's, so theirs hold a pointer to one of ours ---- */
struct sema { pthread_mutex_t m; pthread_cond_t c; unsigned n; };
static pthread_mutex_t lazy = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *
mtx_make(int type)
{
	pthread_mutex_t *m = b_new(sizeof(*m));
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, type == 1 ? PTHREAD_MUTEX_RECURSIVE : type == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
	pthread_mutex_init(m, &a);
	pthread_mutexattr_destroy(&a);
	return m;
}
static pthread_mutex_t *
mtx(void **m)
{
	void *p = __atomic_load_n(m, __ATOMIC_ACQUIRE);
	if ((uintptr_t)p > 0xffff)
		return p;
	pthread_mutex_lock(&lazy);
	if ((uintptr_t)(p = *m) <= 0xffff) {				/* set up by its initial value: kind in bits 14 and 15 */
		p = mtx_make((int)((uintptr_t)p >> 14 & 3));
		__atomic_store_n(m, p, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&lazy);
	return p;
}
static pthread_cond_t *
cnd(void **c)
{
	void *p = __atomic_load_n(c, __ATOMIC_ACQUIRE);
	if ((uintptr_t)p > 0xffff)
		return p;
	pthread_mutex_lock(&lazy);
	if ((uintptr_t)(p = *c) <= 0xffff) {
		p = b_new(sizeof(pthread_cond_t));
		pthread_cond_init(p, NULL);
		__atomic_store_n(c, p, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&lazy);
	return p;
}
static int b_mtx_init(void **m, const long *a) { *m = mtx_make(a ? (int)*a & 3 : 0); return 0; }
static int b_mtx_destroy(void **m) { if ((uintptr_t)*m > 0xffff) { pthread_mutex_destroy(*m); free(*m); } *m = NULL; return 0; }
static int b_mtx_lock(void **m) { return there(pthread_mutex_lock(mtx(m))); }
static int b_mtx_trylock(void **m) { return there(pthread_mutex_trylock(mtx(m))); }
static int b_mtx_unlock(void **m) { return there(pthread_mutex_unlock(mtx(m))); }
static int b_zero_attr(long *a) { *a = 0; return 0; }
static int b_set_attr(long *a, int v) { *a = v; return 0; }
static int b_cnd_init(void **c, const long *a) { (void)a; *c = NULL; (void)cnd(c); return 0; }
static int b_cnd_destroy(void **c) { if ((uintptr_t)*c > 0xffff) { pthread_cond_destroy(*c); free(*c); } *c = NULL; return 0; }
static int b_cnd_wait(void **c, void **m) { return there(pthread_cond_wait(cnd(c), mtx(m))); }
static int b_cnd_signal(void **c) { return pthread_cond_signal(cnd(c)); }
static int b_cnd_broadcast(void **c) { return pthread_cond_broadcast(cnd(c)); }

static int
b_sem_init(struct sema **s, int shared, unsigned n)
{
	(void)shared;
	struct sema *p = b_new(sizeof(*p));
	pthread_mutex_init(&p->m, NULL);
	pthread_cond_init(&p->c, NULL);
	p->n = n;
	*s = p;
	return 0;
}
static int b_sem_destroy(struct sema **s) { if (*s) { pthread_cond_destroy(&(*s)->c); pthread_mutex_destroy(&(*s)->m); free(*s); } *s = NULL; return 0; }
static int b_sem_get(struct sema **s, int *v) { pthread_mutex_lock(&(*s)->m); *v = (int)(*s)->n; pthread_mutex_unlock(&(*s)->m); return 0; }
static int b_sem_post(struct sema **s) { pthread_mutex_lock(&(*s)->m); (*s)->n++; pthread_cond_signal(&(*s)->c); pthread_mutex_unlock(&(*s)->m); return 0; }
static int
b_sem_timedwait(struct sema **sp, const struct timespec *t)
{
	struct sema *s = *sp;
	int e = 0;
	pthread_mutex_lock(&s->m);
	while (s->n == 0 && e == 0)
		e = t ? pthread_cond_timedwait(&s->c, &s->m, t) : pthread_cond_wait(&s->c, &s->m);
	if (s->n) {
		s->n--;
		e = 0;
	}
	pthread_mutex_unlock(&s->m);
	return e ? (errno = e, -1) : 0;
}
static int b_sem_wait(struct sema **s) { return b_sem_timedwait(s, NULL); }

/* ---- threads and timers ---- */
struct battr { uint32_t flags, pad; void *stack; size_t size, guard; uint8_t rest[24]; };
static int b_attr_init(struct battr *a) { memset(a, 0, sizeof(*a)); return 0; }
static int b_attr_detach(struct battr *a, int d) { a->flags = (uint32_t)d & 1; return 0; }
static int b_attr_size(struct battr *a, size_t n) { a->size = n; return 0; }
static int b_attr_ok(struct battr *a) { (void)a; return 0; }
static int
b_thread(pthread_t *t, const struct battr *b, void *(*fn)(void *), void *arg)
{
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, 1 << 20);
	if (b && b->flags)
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_t here;
	const int e = pthread_create(&here, &a, fn, arg);
	if (e == 0 && t)
		*t = here;
	pthread_attr_destroy(&a);
	return there(e);
}
void *host_thread(void *(*fn)(void *), void *arg) { const struct battr a = { .flags = 1 }; pthread_t t; return b_thread(&t, &a, fn, arg) ? NULL : (void *)t; }

static clockid_t
clk(int c)
{
	switch (c) {
	case 0: case 5: case 8: return CLOCK_REALTIME;
	case 2: return CLOCK_PROCESS_CPUTIME_ID;
	case 3: return CLOCK_THREAD_CPUTIME_ID;
	}
	return CLOCK_MONOTONIC;
}
static int b_clock_gettime(int c, struct timespec *t) { return clock_gettime(clk(c), t); }
static int
b_gettimeofday(int64_t *t, void *z)
{
	struct timeval v;
	(void)z;
	gettimeofday(&v, NULL);
	t[0] = v.tv_sec;
	t[1] = v.tv_usec;
	return 0;
}
struct tmr { pthread_mutex_t m; pthread_cond_t c; void (*fn)(void *); void *arg; int64_t at, every; int gone; };
static int64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static void *
tmr_run(void *p)
{
	struct tmr *t = p;
	pthread_mutex_lock(&t->m);
	while (!t->gone) {
		if (t->at == 0) {
			pthread_cond_wait(&t->c, &t->m);
			continue;
		}
		if (now_ns() < t->at) {
			const struct timespec u = { t->at / 1000000000, t->at % 1000000000 };
			pthread_cond_timedwait(&t->c, &t->m, &u);
			continue;
		}
		t->at = t->every ? t->at + t->every : 0;
		pthread_mutex_unlock(&t->m);
		t->fn(t->arg);
		pthread_mutex_lock(&t->m);
	}
	pthread_mutex_unlock(&t->m);
	free(t);
	return NULL;
}
struct bsigev { void *arg; int signo, notify; void (*fn)(void *); void *attr; };
static int
b_timer_create(int c, const struct bsigev *e, struct tmr **out)
{
	(void)c;
	if (!e || e->notify != 2)
		return errno = EINVAL, -1;
	struct tmr *t = b_new(sizeof(*t));
	pthread_mutex_init(&t->m, NULL);
	pthread_cond_init(&t->c, NULL);
	t->fn = e->fn;
	t->arg = e->arg;
	*out = t;
	return host_thread(tmr_run, t) ? 0 : -1;
}
static int
b_timer_settime(struct tmr *t, int flags, const struct timespec v[2], struct timespec *old)
{
	(void)flags;
	(void)old;
	pthread_mutex_lock(&t->m);
	const int64_t d = (int64_t)v[1].tv_sec * 1000000000 + v[1].tv_nsec;
	t->every = (int64_t)v[0].tv_sec * 1000000000 + v[0].tv_nsec;
	t->at = d ? now_ns() + d : 0;
	pthread_cond_signal(&t->c);
	pthread_mutex_unlock(&t->m);
	return 0;
}
static int b_timer_delete(struct tmr *t) { pthread_mutex_lock(&t->m); t->gone = 1; pthread_cond_signal(&t->c); pthread_mutex_unlock(&t->m); return 0; }

/* ---- files: all of the library's paths lie under host_root ---- */
static const char *
path(const char *p, char *buf, size_t n)
{
	if (!p || p[0] != '/')
		return p ? p : "";
	while (p[1] == '/')
		p++;
	size_t l = strlen(p);
	if (strstr(p, "/../") || (l >= 3 && !strcmp(p + l - 3, "/.."))) {
		host_log(6, "host", "refused: %s", p);
		p = "/refused";
	}
	if (!strncmp(p, "/persist/", 9))				/* its old name */
		snprintf(buf, n, "%s/mnt/vendor%s", host_root, p);
	else
		snprintf(buf, n, "%s%s", host_root, p);
	return buf;
}
#define P(x) path(x, (char[1024]){ 0 }, 1024)
static int kernel_file(const char *p) { return !strncmp(p, "/sys/", 5) || !strncmp(p, "/proc/", 6) || !strncmp(p, "/dev/", 5); }

/* folders above a file that Android has and we do not yet */
static void
parents(const char *full)
{
	char b[1024];
	snprintf(b, sizeof(b), "%s", full);
	for (char *s = b + strlen(host_root) + 1; (s = strchr(s, '/')); *s++ = '/') {
		*s = 0;
		(void)mkdir(b, 0700);
	}
}

static int
flags(int f)
{
	int r = f & 3;
	if (f & 0100) r |= O_CREAT;
	if (f & 0200) r |= O_EXCL;
	if (f & 01000) r |= O_TRUNC;
	if (f & 02000) r |= O_APPEND;
	if (f & 04000) r |= O_NONBLOCK;
	if (f & 040000) r |= O_DIRECTORY;
	if (f & 0100000) r |= O_NOFOLLOW;
	if (f & 010000) r |= O_SYNC;
	return r | O_CLOEXEC;
}

#define NAMED 256
static char names[NAMED][96];					/* of open files that stand for the kernel's */
static int
b_open(const char *p, int f, int mode)
{
	const int d = dev_open(p);
	if (d >= 0)
		return d;
	const char *q = P(p);
	int fl = flags(f);
	const int k = kernel_file(p);
	if (k && (f & 3)) {
		fl |= O_CREAT;
		mode = 0600;
	}
	if (fl & O_CREAT)
		parents(q);
	const int fd = open(q, fl, mode & 0777);
	if (fd < 0 && host_verbose)
		host_log(3, "host", "no file %s (%s)", p, strerror(errno));
	if (fd >= 0 && fd < NAMED)
		snprintf(names[fd], sizeof(names[fd]), "%s", k && (f & 3) ? p : "");
	return fd;
}
static int b_open2(const char *p, int f) { return b_open(p, f, 0); }
static int b_creat(const char *p, int mode) { return b_open(p, 1 | 0100 | 01000, mode); }
static int b_openat(int d, const char *p, int f, int mode) { return p[0] == '/' || d == -100 ? b_open(p, f, mode) : openat(d, p, flags(f), mode); }
static int b_close(int fd) { if (fd >= FAKE_FD) { dev_close(fd); return 0; } return close(fd); }
static ssize_t
b_write(int fd, const void *b, size_t n)
{
	if (fd >= FAKE_FD)
		return errno = EINVAL, -1;
	if (fd >= 0 && fd < NAMED && names[fd][0])
		dev_wrote(names[fd], b, n);
	return write(fd, b, n);
}
static ssize_t b_read(int fd, void *b, size_t n) { return fd >= FAKE_FD ? (errno = EINVAL, -1) : read(fd, b, n); }
static ssize_t b_read_chk(int fd, void *b, size_t n, size_t room) { if (n > room) die("read beyond its buffer"); return b_read(fd, b, n); }
static ssize_t b_write_chk(int fd, const void *b, size_t n, size_t room) { if (n > room) die("write beyond its buffer"); return b_write(fd, b, n); }
static int
b_ioctl(int fd, unsigned long cmd, void *arg)
{
	const int r = fd >= FAKE_FD ? dev_ioctl(fd, cmd & 0xffffffffu, arg) : -25;
	return r < 0 ? (errno = -r, -1) : r;
}
static FILE *
b_fopen(const char *p, const char *m)
{
	const char *q = P(p);
	if (m[0] != 'r')
		parents(q);
	return fopen(q, m);
}
static int b_access(const char *p, int m) { return access(P(p), m); }
static int b_mkdir(const char *p, unsigned m) { const char *q = P(p); parents(q); return mkdir(q, (mode_t)m | 0700); }
static int b_remove(const char *p) { return remove(P(p)); }
static int b_unlink(const char *p) { return unlink(P(p)); }
static int b_rmdir(const char *p) { return rmdir(P(p)); }
static int b_rename(const char *a, const char *b) { return rename(P(a), P(b)); }
static int b_link(const char *a, const char *b) { return link(P(a), P(b)); }
static int b_unlinkat(int d, const char *p, int f) { return p[0] == '/' || d == -100 ? (f & 0x200 ? b_rmdir(p) : b_unlink(p)) : unlinkat(d, p, f & 0x200 ? AT_REMOVEDIR : 0); }
static ssize_t
b_readlink(const char *p, char *b, size_t n)
{
	if (strcmp(p, "/dev/block/bootdevice"))
		return readlink(P(p), b, n);
	snprintf(b, n, "/dev/block/platform/soc/1d84000.ufshc");
	return (ssize_t)strlen(b);
}
static int b_chown(const char *p, unsigned u, unsigned g) { (void)p; (void)u; (void)g; return 0; }
static int b_fcntl(int fd, int c, long a) { return c == 1 || c == 2 ? fcntl(fd, c == 1 ? F_GETFD : F_SETFD, (int)a) : 0; }
static int b_system(const char *c) { host_log(5, "host", "not run: %s", c ? c : ""); return -1; }

struct bstat { uint64_t dev, ino; uint32_t mode, nlink, uid, gid; uint64_t rdev, pad; int64_t size; int32_t blksize, pad2; int64_t blocks; struct timespec a, m, c; uint32_t rest[2]; };
static int
stat_out(int e, const struct stat *s, struct bstat *b)
{
	if (e)
		return -1;
	memset(b, 0, sizeof(*b));
	b->dev = (uint64_t)s->st_dev, b->ino = s->st_ino, b->mode = s->st_mode, b->nlink = (uint32_t)s->st_nlink;
	b->size = s->st_size, b->blksize = (int32_t)s->st_blksize, b->blocks = s->st_blocks;
	b->a.tv_sec = s->st_atime, b->m.tv_sec = s->st_mtime, b->c.tv_sec = s->st_ctime;
	return 0;
}
static int b_stat(const char *p, struct bstat *b) { struct stat s; return stat_out(stat(P(p), &s), &s, b); }
static int b_lstat(const char *p, struct bstat *b) { struct stat s; return stat_out(lstat(P(p), &s), &s, b); }
static int b_fstat(int fd, struct bstat *b) { struct stat s; return stat_out(fstat(fd, &s), &s, b); }
static int
b_statfs(const char *p, uint64_t *b)
{
	struct statfs s;
	if (statfs(P(p), &s))
		return -1;
	memset(b, 0, 120);
	b[0] = 0xf2f52010, b[1] = (uint64_t)s.f_bsize, b[2] = s.f_blocks, b[3] = s.f_bfree, b[4] = s.f_bavail, b[5] = s.f_files, b[6] = s.f_ffree;
	b[8] = 255, b[9] = (uint64_t)s.f_bsize;
	return 0;
}
struct bdirent { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[256]; };
static DIR *b_opendir(const char *p) { return opendir(P(p)); }
static struct bdirent *
b_readdir(DIR *d)
{
	static __thread struct bdirent b;
	const struct dirent *e = readdir(d);
	if (!e)
		return NULL;
	b.ino = e->d_ino, b.off = 0, b.reclen = sizeof(b), b.type = e->d_type;
	snprintf(b.name, sizeof(b.name), "%s", e->d_name);
	return &b;
}

static void *
b_mmap(void *a, size_t n, int prot, int fl, int fd, int64_t off)
{
	(void)a;
	if (fd >= FAKE_FD) {
		void *p = ion_map(fd, n);
		return p ? p : (errno = EINVAL, MAP_FAILED);
	}
	return mmap(NULL, n, prot & 3, (fl & 0x20 ? MAP_ANON : 0) | (fl & 1 ? MAP_SHARED : MAP_PRIVATE), fd, off);
}
static int b_munmap(void *p, size_t n) { return ion_is(p) ? 0 : munmap(p, n); }

/* ---- the kernel driver's messages: a netlink socket, one byte each after a 16 byte header ---- */
struct bmsg { void *name; uint32_t namelen; struct { void *base; size_t len; } *iov; size_t iovlen; void *control; size_t controllen; int flags; };
static int b_socket(int d, int t, int p) { (void)t; (void)p; return d == 16 ? FAKE_FD + 2 : (errno = EINVAL, -1); }
static int b_bind(int fd, const void *a, unsigned n) { (void)a; (void)n; return fd == FAKE_FD + 2 ? 0 : (errno = EINVAL, -1); }
static ssize_t b_sendmsg(int fd, const struct bmsg *m, int f) { (void)f; return fd == FAKE_FD + 2 && m->iovlen ? (ssize_t)m->iov[0].len : (errno = EINVAL, -1); }
static ssize_t
b_recvmsg(int fd, struct bmsg *m, int f)
{
	int what = 0;
	(void)f;
	if (fd != FAKE_FD + 2 || !m->iovlen || m->iov[0].len < 17)
		return errno = EINVAL, -1;
	while (dev_event(&what, 1000) == 0)
		;
	uint8_t *b = m->iov[0].base;
	memset(b, 0, m->iov[0].len);
	*(uint32_t *)(void *)b = 17;
	b[16] = (uint8_t)what;
	return 17;
}

/* ---- Android's settings ---- */
static struct { char k[96], v[92]; } props[48];
static int nprops;
static pthread_mutex_t prop_m = PTHREAD_MUTEX_INITIALIZER;
static int
b_prop_set(const char *k, const char *v)
{
	pthread_mutex_lock(&prop_m);
	int i = 0;
	while (i < nprops && strcmp(props[i].k, k))
		i++;
	if (i < 48) {
		snprintf(props[i].k, sizeof(props[i].k), "%s", k);
		snprintf(props[i].v, sizeof(props[i].v), "%s", v ? v : "");
		if (i == nprops)
			nprops++;
	}
	pthread_mutex_unlock(&prop_m);
	host_log(3, "host", "setting %s = %s", k, v ? v : "");
	return 0;
}
static int
b_prop_get(const char *k, char *out, const char *def)
{
	const char *v = def ? def : "";
	pthread_mutex_lock(&prop_m);
	for (int i = 0; i < nprops; i++)
		if (!strcmp(props[i].k, k))
			v = props[i].v;
	snprintf(out, 92, "%s", v);
	pthread_mutex_unlock(&prop_m);
	host_log(2, "host", "asked for the setting %s: \"%s\"", k, out);
	return (int)strlen(out);
}
static int8_t b_prop_bool(const char *k, int8_t def) { char v[92]; return b_prop_get(k, v, "") ? !strcmp(v, "1") || !strcmp(v, "true") || v[0] == 'y' : def; }
static int32_t b_prop_int(const char *k, int32_t def) { char v[92]; return b_prop_get(k, v, "") ? atoi(v) : def; }

static uint64_t b_zero(void) { return 0; }
static void b_nothing(void) { }
static void *b_dlopen(const char *p, int f) { (void)f; host_log(3, "host", "no library %s here", p ? p : "(itself)"); return NULL; }
static size_t b_fread(void *b, size_t s, size_t n, FILE *f) { return fread(b, s, n, f); }
static size_t b_fwrite(const void *b, size_t s, size_t n, FILE *f) { return fwrite(b, s, n, f); }
static int b_usleep(unsigned us) { return usleep(us); }

#define S(n) { #n, (void *)n }
#define T(n, f) { n, (void *)f }
static const struct fn fns[] = {
	T("__android_log_print", v_log_print), T("printf", v_printf), T("snprintf", v_snprintf), T("sscanf", v_sscanf), T("vsnprintf", b_vsnprintf),
	T("__vsnprintf_chk", b_vsnprintf_chk), T("__vsprintf_chk", b_vsprintf_chk), T("android_set_abort_message", b_abort_message),
	T("__errno", b_errno), T("strerror", b_strerror), T("__stack_chk_fail", b_stack_fail), T("__cxa_pure_virtual", b_pure), T("abort", b_abort),
	T("__assert2", b_assert2), T("__cxa_finalize", b_nothing), T("__cxa_atexit", b_atexit),
	T("_Znwm", b_new), T("_Znam", b_new), T("_ZdlPv", free), T("_ZdaPv", free), S(malloc), S(calloc), S(realloc), S(free),
	S(memcpy), S(memmove), S(memset), S(memcmp), S(strlen), S(strcmp), S(strncmp), S(strncpy), S(strncat), S(strchr), S(strndup), S(strdup), S(strstr),
	T("strlcpy", b_strlcpy), T("strlcat", b_strlcat), T("__strlcpy_chk", b_strlcpy_chk), T("__strlcat_chk", b_strlcat_chk),
	T("__memcpy_chk", b_memcpy_chk), T("__memset_chk", b_memset_chk), T("__strlen_chk", b_strlen_chk), T("__strncpy_chk2", b_strncpy_chk2),
	S(atoi), S(rand), S(srand), S(getpid), T("localtime_r", localtime_r), T("gmtime_r", gmtime_r), T("dirname", dirname),
	T("_ZN7android7String8C1EPKc", b_str_ctor), T("_ZN7android7String8D1Ev", b_str_dtor), T("_ZN7android7String89removeAllEPKc", b_str_remove_all),
	T("_ZNK7android7String810getPathDirEv", v_path_dir),
	T("_ZN7android10VectorImplC2Emj", b_vec_ctor), T("_ZN7android10VectorImplD2Ev", b_vec_dtor), T("_ZN7android10VectorImpl5clearEv", b_vec_clear),
	T("_ZN7android10VectorImpl13finish_vectorEv", b_vec_clear), T("_ZN7android10VectorImpl13editArrayImplEv", b_vec_edit),
	T("_ZN7android10VectorImpl8insertAtEPKvmm", b_vec_insert), T("_ZN7android10VectorImpl11appendArrayEPKvm", b_vec_append),
	T("_ZN7android10VectorImpl12appendVectorERKS0_", b_vec_append_vec), T("_ZN7android10VectorImpl13removeItemsAtEmm", b_vec_remove),
	T("pthread_mutex_init", b_mtx_init), T("pthread_mutex_destroy", b_mtx_destroy), T("pthread_mutex_lock", b_mtx_lock),
	T("pthread_mutex_trylock", b_mtx_trylock), T("pthread_mutex_unlock", b_mtx_unlock), T("pthread_mutexattr_init", b_zero_attr),
	T("pthread_mutexattr_destroy", b_zero_attr), T("pthread_mutexattr_settype", b_set_attr), T("pthread_condattr_init", b_zero_attr),
	T("pthread_condattr_destroy", b_zero_attr), T("pthread_condattr_setclock", b_set_attr), T("pthread_cond_init", b_cnd_init),
	T("pthread_cond_destroy", b_cnd_destroy), T("pthread_cond_wait", b_cnd_wait), T("pthread_cond_signal", b_cnd_signal),
	T("pthread_cond_broadcast", b_cnd_broadcast), T("sem_init", b_sem_init), T("sem_destroy", b_sem_destroy), T("sem_getvalue", b_sem_get),
	T("sem_post", b_sem_post), T("sem_wait", b_sem_wait), T("sem_timedwait", b_sem_timedwait),
	T("pthread_attr_init", b_attr_init), T("pthread_attr_destroy", b_attr_ok), T("pthread_attr_setdetachstate", b_attr_detach),
	T("pthread_attr_setstacksize", b_attr_size), T("pthread_create", b_thread), S(pthread_self), S(pthread_join), S(pthread_exit),
	T("timer_create", b_timer_create), T("timer_settime", b_timer_settime), T("timer_delete", b_timer_delete),
	T("clock_gettime", b_clock_gettime), T("gettimeofday", b_gettimeofday), T("usleep", b_usleep),
	T("open", b_open), T("__open_2", b_open2), T("creat", b_creat), T("openat", b_openat), T("close", b_close), T("read", b_read), T("write", b_write),
	T("__read_chk", b_read_chk), T("__write_chk", b_write_chk), S(lseek), S(fsync), T("ioctl", b_ioctl), T("fcntl", b_fcntl), T("fopen", b_fopen), S(fclose),
	S(fflush), T("fread_unlocked", b_fread), T("fwrite", b_fwrite), T("fwrite_unlocked", b_fwrite), S(getline), T("access", b_access), T("mkdir", b_mkdir),
	T("remove", b_remove), T("unlink", b_unlink), T("unlinkat", b_unlinkat), T("rmdir", b_rmdir), T("rename", b_rename), T("link", b_link),
	T("chown", b_chown), T("readlink", b_readlink), S(feof), T("fgets_unlocked", fgets), S(strtol), S(strtok_r), T("stat", b_stat), T("lstat", b_lstat), T("fstat", b_fstat), T("statfs", b_statfs), T("opendir", b_opendir),
	T("readdir", b_readdir), S(closedir), T("system", b_system), T("mmap", b_mmap), T("munmap", b_munmap),
	T("socket", b_socket), T("bind", b_bind), T("sendmsg", b_sendmsg), T("recvmsg", b_recvmsg),
	T("property_get", b_prop_get), T("property_set", b_prop_set), T("property_get_bool", b_prop_bool), T("property_get_int32", b_prop_int),
	T("atrace_get_enabled_tags", b_zero), T("atrace_begin_body", b_nothing), T("atrace_end_body", b_nothing),
	T("dlopen", b_dlopen), T("dlsym", b_zero), T("dlclose", b_zero), S(puts), S(qsort), T("ldexp", ldexp), T("_ZnamRKSt9nothrow_t", b_new), T("_ZnwmRKSt9nothrow_t", b_new),
	T("__android_log_assert", b_abort),
	T("xmlParseFile", b_zero), T("xmlDocGetRootElement", b_zero), T("xmlNodeGetContent", b_zero), T("xmlFreeDoc", b_nothing),
	{ NULL, NULL }
};

static void *no_free = (void *)b_nothing;			/* xmlFree is a variable that holds a function */
void *
host_lookup(const char *name)
{
	for (const struct fn *f = fns; f->name; f++)
		if (!strcmp(f->name, name))
			return f->p;
	for (const struct fn *f = qsee_fns; f->name; f++)
		if (!strcmp(f->name, name))
			return f->p;
	return strcmp(name, "xmlFree") ? NULL : (void *)&no_free;
}
