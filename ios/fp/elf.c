/*
 * elf.h. What differs from Android's own loader, and why:
 *  - iOS has 16 KB pages, these libraries are laid out for 4 KB: the end of the code and the start of the data fall into one page, which would have to be
 *    writable and executable. The data moves up to the next page; the code finds it with ADRP, and every one that points into the data is corrected.
 *  - iOS gives no page that is writable and executable: the code is corrected first and made executable after.
 *  - the code reads the thread pointer only for the stack protector's secret (at +0x28, Android's place). Each such read becomes the address of a block of
 *    ours.
 * Project Relish, MIT.
 */
#include "elf.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

#define PAGE	0x4000ull
#define UP(x)	(((x) + PAGE - 1) & ~(PAGE - 1))
struct ehdr { uint8_t id[16]; uint16_t type, machine; uint32_t ver; uint64_t entry, phoff, shoff; uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; };
struct phdr { uint32_t type, flags; uint64_t off, va, pa, filesz, memsz, align; };
struct shdr { uint32_t name, type; uint64_t flags, addr, off, size; uint32_t link, info; uint64_t align, entsize; };
struct sym { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; };
struct dyn { uint64_t tag, val; };

struct elf {
	char name[64];
	uint8_t *base;
	uint64_t size, data, delta;	/* data: where the writable part starts in the file's addresses; delta: how far it moved */
	const struct sym *syms;
	size_t nsyms;
	const char *str;
	elf_lookup look;
	struct elf *next;
};
static struct elf *all;
static char err[256];
const char *elf_error(void) { return err; }
int elf_partly;
static void nobody(void) { fprintf(stderr, "a library called a function that nobody has\n"); abort(); }


static struct elf *
bad(struct elf *e, void *file, size_t n, const char *f, ...)
{
	va_list ap;
	va_start(ap, f);
	vsnprintf(err, sizeof(err), f, ap);
	va_end(ap);
	if (file)
		munmap(file, n);
	if (e && e->base)
		munmap(e->base, e->size);
	free(e);
	return NULL;
}

static uint8_t *at(const struct elf *e, uint64_t va) { return e->base + va + (va >= e->data ? e->delta : 0); }

static uint64_t
find(struct elf *e, uint32_t i, int *missing)
{
	if (i == 0)
		return 0;
	const struct sym *s = &e->syms[i];
	if (s->shndx)
		return (uint64_t)at(e, s->value);
	void *p = e->look(e->str + s->name);
	for (struct elf *o = all; o && !p; o = o->next)			/* those loaded before */
		p = elf_sym(o, e->str + s->name);
	if (!p && elf_partly)
		return (uint64_t)nobody;
	if (!p && (s->info >> 4) != 2) {
		fprintf(stderr, "%s: nothing here for %s\n", e->name, e->str + s->name);
		(*missing)++;
	}
	return (uint64_t)p;
}

static int
reloc(struct elf *e, uint64_t off, uint64_t info, int64_t add, int *missing)
{
	uint64_t *w = (uint64_t *)at(e, off);
	switch ((uint32_t)info) {
	case 0: return 0;
	case 257: case 1025: case 1026: *w = find(e, (uint32_t)(info >> 32), missing) + (uint64_t)add; return 0;
	case 1027: *w = (uint64_t)at(e, (uint64_t)add); return 0;
	}
	snprintf(err, sizeof(err), "%s: relocation %u", e->name, (uint32_t)info);
	return -1;
}

static int64_t
sleb(const uint8_t **p, const uint8_t *end)
{
	uint64_t v = 0;
	unsigned sh = 0;
	uint8_t b = 0;
	do {
		if (*p >= end || sh > 63)
			return 0;
		b = *(*p)++;
		v |= (uint64_t)(b & 0x7f) << sh;
		sh += 7;
	} while (b & 0x80);
	return (b & 0x40) && sh < 64 ? (int64_t)(v | ~0ull << sh) : (int64_t)v;
}

/* Android's packed form: groups that share their distance, their kind or their addend */
static int
packed(struct elf *e, const uint8_t *p, size_t n, int *missing)
{
	const uint8_t *end = p + n;
	if (n < 4 || memcmp(p, "APS2", 4))
		return snprintf(err, sizeof(err), "%s: packed relocations of an unknown form", e->name), -1;
	p += 4;
	uint64_t count = (uint64_t)sleb(&p, end), off = (uint64_t)sleb(&p, end), info = 0;
	int64_t add = 0;
	for (uint64_t done = 0; done < count;) {
		const uint64_t group = (uint64_t)sleb(&p, end), fl = (uint64_t)sleb(&p, end);
		const uint64_t step = fl & 2 ? (uint64_t)sleb(&p, end) : 0;
		if (group == 0 || group > count - done)
			return snprintf(err, sizeof(err), "%s: packed relocations are broken", e->name), -1;
		if (fl & 1)
			info = (uint64_t)sleb(&p, end);
		if (!(fl & 8))
			add = 0;
		else if (fl & 4)
			add += sleb(&p, end);
		for (uint64_t i = 0; i < group; i++, done++) {
			off += fl & 2 ? step : (uint64_t)sleb(&p, end);
			if (!(fl & 1))
				info = (uint64_t)sleb(&p, end);
			if ((fl & 12) == 8)
				add += sleb(&p, end);
			if (reloc(e, off, info, add, missing))
				return -1;
		}
	}
	return 0;
}

static void
relr(struct elf *e, const uint64_t *r, size_t n)
{
	uint64_t a = 0;
	for (size_t i = 0; i < n; i++) {
		if (!(r[i] & 1)) {
			uint64_t *w = (uint64_t *)at(e, r[i]);
			*w = (uint64_t)at(e, *w);
			a = r[i] + 8;
			continue;
		}
		for (unsigned b = 0; b < 63; b++) {
			if (r[i] >> (b + 1) & 1) {
				uint64_t *w = (uint64_t *)at(e, a + 8 * b);
				*w = (uint64_t)at(e, *w);
			}
		}
		a += 63 * 8;
	}
}

static int
code(struct elf *e, uint64_t from, uint64_t to, uint64_t block)
{
	for (uint64_t va = from; va + 4 <= to; va += 4) {
		uint32_t *w = (uint32_t *)(e->base + va);
		if ((*w & 0x9f000000) == 0x90000000) {				/* adrp */
			int64_t imm = (int64_t)((uint64_t)((*w >> 5 & 0x7ffff) << 2 | (*w >> 29 & 3)) << 43) >> 43;
			const uint64_t to_page = (va & ~0xfffull) + ((uint64_t)imm << 12);
			if (to_page < (e->data & ~0xfffull) || e->delta == 0)
				continue;
			imm += (int64_t)(e->delta >> 12);
			*w = (*w & 0x9f00001f) | ((uint32_t)imm & 3) << 29 | ((uint32_t)(imm >> 2) & 0x7ffff) << 5;
		} else if ((*w & 0xffffffe0) == 0xd53bd040) {			/* mrs xN, tpidr_el0 -> adr xN, block */
			const int64_t d = (int64_t)(block - va);
			if (d >= 1 << 20)
				return snprintf(err, sizeof(err), "%s: too big", e->name), -1;
			*w = 0x10000000 | ((uint32_t)d & 3) << 29 | ((uint32_t)(d >> 2) & 0x7ffff) << 5 | (*w & 31);
		}
	}
	return 0;
}

struct elf *
elf_open(const char *path, elf_lookup look)
{
	struct stat st;
	const int fd = open(path, O_RDONLY);
	if (fd < 0 || fstat(fd, &st) || st.st_size < 4096) {
		if (fd >= 0)
			close(fd);
		return bad(NULL, NULL, 0, "%s: %s", path, strerror(errno));
	}
	const size_t n = (size_t)st.st_size;
	uint8_t *f = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (f == MAP_FAILED)
		return bad(NULL, NULL, 0, "%s: %s", path, strerror(errno));
	struct elf *e = calloc(1, sizeof(*e));
	const char *nm = strrchr(path, '/');
	snprintf(e->name, sizeof(e->name), "%s", nm ? nm + 1 : path);
	e->look = look;
	const struct ehdr *h = (const void *)f;
	if (memcmp(h->id, "\177ELF\2\1", 6) || h->machine != 183 || h->type != 3 || h->phentsize != sizeof(struct phdr) ||
	    h->phoff + h->phnum * sizeof(struct phdr) > n || h->shoff + h->shnum * sizeof(struct shdr) > n)
		return bad(e, f, n, "%s is no arm64 library", e->name);
	const struct phdr *ph = (const void *)(f + h->phoff), *dy = NULL;
	uint64_t text = 0, end = 0;
	e->data = ~0ull;
	for (int i = 0; i < h->phnum; i++) {
		if (ph[i].type == 2)
			dy = &ph[i];
		if (ph[i].type == 7)
			return bad(e, f, n, "%s has thread variables", e->name);
		if (ph[i].type != 1)
			continue;
		if (ph[i].off + ph[i].filesz > n || ph[i].filesz > ph[i].memsz)
			return bad(e, f, n, "%s is cut off", e->name);
		const uint64_t z = ph[i].va + ph[i].memsz;
		if ((ph[i].flags & 2) && ph[i].va < e->data)
			e->data = ph[i].va;
		if (!(ph[i].flags & 2) && z > text)
			text = z;
		if (z > end)
			end = z;
	}
	if (!dy || e->data == ~0ull || text > e->data)
		return bad(e, f, n, "%s is laid out in a way this loader does not know", e->name);
	if (UP(text) > e->data)
		e->delta = (UP(text) - (e->data & ~0xfffull));
	const uint64_t block = (end + e->delta + 63) & ~63ull;
	e->size = UP(block + 4096);
	e->base = mmap(NULL, e->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (e->base == MAP_FAILED)
		return e->base = NULL, bad(e, f, n, "%s: no memory", e->name);
	for (int i = 0; i < h->phnum; i++)
		if (ph[i].type == 1)
			memcpy(at(e, ph[i].va), f + ph[i].off, ph[i].filesz);
	uint64_t secret = 0x52454c4953480a00ull ^ (uint64_t)(uintptr_t)e->base;
	memcpy(e->base + block + 0x28, &secret, 8);

	const struct shdr *sh = (const void *)(f + h->shoff);
	for (int i = 0; i < h->shnum; i++)
		if (sh[i].type == 11)
			e->nsyms = sh[i].size / sizeof(struct sym);
	const struct dyn *d = (const struct dyn *)at(e, dy->va);
	uint64_t rela = 0, relasz = 0, plt = 0, pltsz = 0, pk = 0, pksz = 0, rr = 0, rrsz = 0, ia = 0, iasz = 0, init = 0;
	for (; d->tag; d++) {
		switch (d->tag) {
		case 5: e->str = (const char *)at(e, d->val); break;
		case 6: e->syms = (const void *)at(e, d->val); break;
		case 7: rela = d->val; break;
		case 8: relasz = d->val; break;
		case 23: plt = d->val; break;
		case 2: pltsz = d->val; break;
		case 12: init = d->val; break;
		case 25: ia = d->val; break;
		case 27: iasz = d->val; break;
		case 36: case 0x6fffe000: rr = d->val; break;
		case 35: case 0x6fffe001: rrsz = d->val; break;
		case 0x60000011: pk = d->val; break;
		case 0x60000012: pksz = d->val; break;
		}
	}
	if (!e->syms || !e->str)
		return bad(e, f, n, "%s has no names", e->name);
	int missing = 0;
	if (rr)
		relr(e, (const void *)at(e, rr), rrsz / 8);
	if (pk && packed(e, at(e, pk), pksz, &missing))
		return bad(e, f, n, "%s", err);
	for (int k = 0; k < 2; k++) {
		const uint64_t *r = (const void *)at(e, k ? plt : rela);
		for (size_t i = 0; i < (k ? pltsz : relasz) / 24; i++, r += 3)
			if (reloc(e, r[0], r[1], (int64_t)r[2], &missing))
				return bad(e, f, n, "%s", err);
	}
	if (missing)
		return bad(e, f, n, "%s wants %d things we do not have", e->name, missing);
	for (int i = 0; i < h->phnum; i++)
		if (ph[i].type == 1 && (ph[i].flags & 1) && code(e, ph[i].va, ph[i].va + ph[i].filesz, block))
			return bad(e, f, n, "%s", err);
	if (mprotect(e->base, UP(text), PROT_READ | PROT_EXEC))
		return bad(e, f, n, "%s: its code may not run: %s", e->name, strerror(errno));
#ifdef __APPLE__
	sys_icache_invalidate(e->base, UP(text));
#else
	__builtin___clear_cache((char *)e->base, (char *)e->base + UP(text));
#endif
	munmap(f, n);
	e->next = all;
	all = e;
	if (init)
		((void (*)(void))at(e, init))();
	for (size_t i = 0; i < iasz / 8; i++) {
		const uint64_t fn = ((const uint64_t *)at(e, ia))[i];
		if (fn && fn != ~0ull)
			((void (*)(void))fn)();
	}
	return e;
}

void *
elf_sym(struct elf *e, const char *name)
{
	for (size_t i = 1; e && i < e->nsyms; i++)
		if (e->syms[i].shndx && !strcmp(e->str + e->syms[i].name, name))
			return at(e, e->syms[i].value);
	return NULL;
}

void *
elf_find(const char *name)
{
	void *p = NULL;
	for (struct elf *e = all; e && !p; e = e->next)
		p = elf_sym(e, name);
	return p;
}

const char *
elf_where(const void *pc, char *buf, size_t n)
{
	const uint8_t *p = pc;
	for (struct elf *e = all; e; e = e->next) {
		if (p < e->base || p >= e->base + e->size)
			continue;
		const uint64_t o = (uint64_t)(p - e->base);
		const char *best = "?";
		uint64_t d = ~0ull;
		for (size_t i = 1; i < e->nsyms; i++)
			if (e->syms[i].shndx && (e->syms[i].info & 15) == 2 && o >= e->syms[i].value && o - e->syms[i].value < d)
				d = o - e->syms[i].value, best = e->str + e->syms[i].name;
		snprintf(buf, n, "%s+0x%llx (%s+0x%llx)", e->name, (unsigned long long)o, best, (unsigned long long)d);
		return buf;
	}
	snprintf(buf, n, "%p", pc);
	return buf;
}
