/*
 * machosign: gives a thin arm64 program an ad hoc code signature, as `codesign -s - --entitlements` does on a Mac, so that the phone can
 * install apps by itself. One CodeDirectory (SHA-256, 4 KB pages), empty requirements, the entitlements as XML and as DER, no certificate.
 * This kernel trusts ad hoc signatures; what matters is that the pages match and that the entitlements are found.
 * Formats: xnu's osfmk/kern/cs_blobs.h and EXTERNAL_HEADERS/mach-o/loader.h. Builds on Linux too (tests/machosign-test.py). MIT.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "machosign.h"
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#define sha256(p, n, out) ((void)CC_SHA256((p), (CC_LONG)(n), (out)))
#else
#include <openssl/sha.h>
#define sha256(p, n, out) ((void)SHA256((p), (n), (out)))
#endif

#define MAGIC64		0xfeedfacfu
#define FAT		0xcafebabeu
#define FAT64		0xcafebabfu
#define ARM64		0x0100000cu
#define LC_SEGMENT_64	0x19u
#define LC_SIGNATURE	0x1du
#define LC_ENCRYPTION	0x2cu
#define LC_BUILD	0x32u
#define LC_MIN_IOS	0x25u
#define SEG64		72u
#define SECT64		80u
#define PAGE		4096u
#define SEGPAGE		16384u

#define CS_CODEDIRECTORY	0xfade0c02u
#define CS_REQUIREMENTS		0xfade0c01u
#define CS_EMBEDDED		0xfade0cc0u
#define CS_ENTITLEMENTS		0xfade7171u
#define CS_ENTITLEMENTS_DER	0xfade7172u
#define CS_WRAPPER		0xfade0b01u
#define CS_ADHOC		0x2u

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void set32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void set64(uint8_t *p, uint64_t v) { set32(p, (uint32_t)v); set32(p + 4, (uint32_t)(v >> 32)); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }

struct lc {
	uint32_t cmd, size;
	uint64_t at;
};

/* the load commands one after another, each inside the header's sizeofcmds; false at the end, *bad when they do not add up */
static bool
next_lc(const uint8_t *m, uint64_t len, uint32_t *i, uint64_t *at, struct lc *c, bool *bad)
{
	const uint64_t end = 32 + (uint64_t)le32(m + 20);
	if (*i >= le32(m + 16))
		return false;
	if (end > len || *at + 8 > end) {
		*bad = true;
		return false;
	}
	c->cmd = le32(m + *at);
	c->size = le32(m + *at + 4);
	c->at = *at;
	if (c->size < 8 || (c->size & 3) || *at + c->size > end) {
		*bad = true;
		return false;
	}
	*at += c->size;
	(*i)++;
	return true;
}

int
macho_look(const uint8_t *d, uint64_t len, uint64_t file, struct macho_info *o, uint64_t *need)
{
	uint64_t at = 0, size = file;
	memset(o, 0, sizeof(*o));
	if (need)
		*need = 0;
	if (len < 32)
		return 0;
	const uint32_t f = be32(d);
	if (f == FAT || f == FAT64) {
		const uint32_t n = be32(d + 4), e = f == FAT ? 20 : 32;
		bool found = false;
		if (n == 0 || n > 16)
			return 0;			/* Java's classes begin so too */
		if (8 + (uint64_t)n * e > len)
			return -2;
		for (uint32_t i = 0; i < n && !found; i++) {
			const uint8_t *a = d + 8 + (uint64_t)i * e;
			if (be32(a) != ARM64 || (be32(a + 4) & 0xffffff) == 2)
				continue;
			at = f == FAT ? be32(a + 8) : be64(a + 8);
			size = f == FAT ? be32(a + 12) : be64(a + 16);
			found = true;
		}
		if (!found)
			return -1;
		if (at > file || size > file - at || size < 32)
			return -2;
		if (at + 32 > len || at + 32 + le32(d + at + 20) > len) {
			if (need)
				*need = at + 65536 < file ? at + 65536 : file;
			return len >= file ? -2 : -3;
		}
	} else if (le32(d) == 0xfeedfaceu)
		return -1;
	else if (le32(d) != MAGIC64)
		return 0;
	const uint8_t *m = d + at;
	if (le32(m) != MAGIC64)
		return -2;
	if (le32(m + 4) != ARM64 || (le32(m + 8) & 0xffffff) == 2)
		return -1;
	o->offset = at;
	o->size = size;
	o->filetype = le32(m + 12);
	const uint64_t have = len - at < size ? len - at : size;
	if (32 + (uint64_t)le32(m + 20) > have) {
		if (need)
			*need = at + 32 + le32(m + 20);
		return len >= file ? -2 : -3;
	}
	uint32_t i = 0;
	uint64_t p = 32;
	struct lc c;
	bool bad = false;
	while (next_lc(m, have, &i, &p, &c, &bad)) {
		if (c.cmd == LC_ENCRYPTION && c.size >= 20)
			o->encrypted |= le32(m + c.at + 16) != 0;
		else if (c.cmd == LC_BUILD && c.size >= 16) {
			o->platform = le32(m + c.at + 8);
			o->minos = le32(m + c.at + 12);
		} else if (c.cmd == LC_MIN_IOS && c.size >= 16) {
			o->platform = 2;
			o->minos = le32(m + c.at + 8);
		}
	}
	return bad ? -2 : 1;
}

const uint8_t *
macho_entitlements(const uint8_t *m, uint64_t len, size_t *n)
{
	uint32_t i = 0;
	uint64_t p = 32;
	struct lc c;
	bool bad = false;
	*n = 0;
	if (len < 32 || le32(m) != MAGIC64)
		return NULL;
	while (next_lc(m, len, &i, &p, &c, &bad)) {
		if (c.cmd != LC_SIGNATURE || c.size < 16)
			continue;
		const uint64_t off = le32(m + c.at + 8), size = le32(m + c.at + 12);
		if (off > len || size > len - off || size < 12 || be32(m + off) != CS_EMBEDDED)
			return NULL;
		const uint8_t *s = m + off;
		const uint32_t count = be32(s + 8);
		for (uint32_t k = 0; k < count && 12 + 8 * ((uint64_t)k + 1) <= size; k++) {
			const uint64_t b = be32(s + 12 + 8 * k + 4);
			if (be32(s + 12 + 8 * k) != 5 || b + 8 > size || be32(s + b) != CS_ENTITLEMENTS)
				continue;
			const uint64_t l = be32(s + b + 4);
			if (l < 8 || l > size - b)
				return NULL;
			*n = (size_t)(l - 8);
			return s + b + 8;
		}
		return NULL;
	}
	return NULL;
}

/* ---- the entitlements as DER ---- */

struct buf {
	uint8_t *p;
	size_t n, cap;
	bool bad;
};

static void
add(struct buf *b, const void *p, size_t n)
{
	if (b->bad)
		return;
	if (b->n + n > b->cap) {
		const size_t cap = (b->n + n) * 2 + 64;
		uint8_t *q = realloc(b->p, cap);
		if (!q) {
			b->bad = true;
			return;
		}
		b->p = q;
		b->cap = cap;
	}
	if (n)
		memcpy(b->p + b->n, p, n);
	b->n += n;
}

static void
tlv(struct buf *b, uint8_t tag, const void *p, size_t n)
{
	uint8_t h[6] = { tag };
	size_t k = 1;
	if (n < 128)
		h[k++] = (uint8_t)n;
	else {
		int bytes = n > 0xffffff ? 4 : n > 0xffff ? 3 : n > 0xff ? 2 : 1;
		h[k++] = (uint8_t)(0x80 | bytes);
		while (bytes--)
			h[k++] = (uint8_t)(n >> (8 * bytes));
	}
	add(b, h, k);
	add(b, p, n);
}

/* the next tag: its name without <> and /; kind 0 opening, 1 closing, 2 empty. What stands before it is *text */
static bool
tag(const char **s, const char *e, char *name, size_t cap, int *kind, const char **text, size_t *textn)
{
	const char *t = *s;
	for (;;) {
		const char *a = memchr(*s, '<', (size_t)(e - *s));
		if (!a)
			return false;
		if (e - a >= 4 && !memcmp(a, "<!--", 4)) {
			for (a += 4; e - a >= 3 && memcmp(a, "-->", 3); a++)
				;
			if (e - a < 3)
				return false;
			*s = a + 3;
			continue;
		}
		const char *z = memchr(a, '>', (size_t)(e - a));
		if (!z)
			return false;
		if (a[1] == '?' || a[1] == '!') {
			*s = z + 1;
			t = *s;
			continue;
		}
		*text = t;
		*textn = (size_t)(a - t);
		*s = z + 1;
		a++;
		*kind = 0;
		if (*a == '/') {
			*kind = 1;
			a++;
		} else if (z[-1] == '/')
			*kind = 2;
		size_t n = 0;
		while (a < z && *a != ' ' && *a != '/' && *a != '\t' && *a != '\n' && n + 1 < cap)
			name[n++] = *a++;
		name[n] = 0;
		return true;
	}
}

/* what stands between a tag and its end, with &amp; and the like put right */
static bool
words(const char **s, const char *e, const char *name, struct buf *out)
{
	char n[32];
	int kind;
	const char *t;
	size_t l;
	if (!tag(s, e, n, sizeof(n), &kind, &t, &l) || kind != 1 || strcmp(n, name))
		return false;
	for (size_t i = 0; i < l; i++) {
		static const struct { const char *from; char to; } ent[] = {
			{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
		bool done = false;
		if (t[i] == '&') {
			for (size_t k = 0; k < sizeof(ent) / sizeof(ent[0]) && !done; k++) {
				const size_t fl = strlen(ent[k].from);
				if (l - i >= fl && !memcmp(t + i, ent[k].from, fl)) {
					add(out, &ent[k].to, 1);
					i += fl - 1;
					done = true;
				}
			}
			if (!done)
				return false;
		} else
			add(out, t + i, 1);
	}
	return !out->bad;
}

struct pair {
	uint8_t *key;
	size_t keyn;
	struct buf der;		/* the whole SEQUENCE { key, value } */
};

static int
by_key(const void *a, const void *b)
{
	const struct pair *x = a, *y = b;
	const size_t n = x->keyn < y->keyn ? x->keyn : y->keyn;
	const int c = memcmp(x->key, y->key, n);
	return c ? c : x->keyn < y->keyn ? -1 : x->keyn > y->keyn;
}

static bool value(const char **s, const char *e, const char *name, int kind, struct buf *out, int deep);

static bool
dict(const char **s, const char *e, struct buf *out, int deep)
{
	struct pair *v = NULL;
	size_t n = 0;
	bool ok = false;
	for (;;) {
		char name[32];
		int kind;
		const char *t;
		size_t l;
		struct buf key = { 0 }, pair = { 0 };
		if (!tag(s, e, name, sizeof(name), &kind, &t, &l))
			break;
		if (kind == 1 && !strcmp(name, "dict")) {
			ok = true;
			break;
		}
		if (kind != 0 || strcmp(name, "key") || !words(s, e, "key", &key) || !tag(s, e, name, sizeof(name), &kind, &t, &l) || kind == 1) {
			free(key.p);
			break;
		}
		tlv(&pair, 0x0c, key.p, key.n);
		struct pair *w = realloc(v, (n + 1) * sizeof(*v));
		if (!value(s, e, name, kind, &pair, deep + 1) || pair.bad || !w) {
			free(key.p);
			free(pair.p);
			v = w ? w : v;
			break;
		}
		v = w;
		v[n].key = key.p;
		v[n].keyn = key.n;
		memset(&v[n].der, 0, sizeof(v[n].der));
		tlv(&v[n].der, 0x30, pair.p, pair.n);
		free(pair.p);
		n++;
	}
	struct buf all = { 0 };
	if (ok && n)
		qsort(v, n, sizeof(*v), by_key);
	for (size_t i = 0; i < n; i++) {
		if (i && by_key(&v[i - 1], &v[i]) == 0)
			ok = false;			/* the same key twice */
		add(&all, v[i].der.p, v[i].der.n);
		ok = ok && !v[i].der.bad;
	}
	for (size_t i = 0; i < n; i++) {
		free(v[i].key);
		free(v[i].der.p);
	}
	free(v);
	if (ok)
		tlv(out, 0xb0, all.p, all.n);
	ok = ok && !all.bad;
	free(all.p);
	return ok;
}

static bool
value(const char **s, const char *e, const char *name, int kind, struct buf *out, int deep)
{
	bool ok = false;
	struct buf w = { 0 };
	if (deep > 16)
		return false;
	if (!strcmp(name, "true") || !strcmp(name, "false")) {
		const uint8_t v = name[0] == 't' ? 0xff : 0;
		char n[32];
		int k;
		const char *t;
		size_t l;
		if (kind == 0 && (!tag(s, e, n, sizeof(n), &k, &t, &l) || k != 1))
			return false;
		tlv(out, 0x01, &v, 1);
		return true;
	}
	if (!strcmp(name, "string")) {
		ok = kind == 2 || words(s, e, "string", &w);
		if (ok)
			tlv(out, 0x0c, w.p, w.n);
	} else if (!strcmp(name, "integer") && kind == 0) {
		if (words(s, e, "integer", &w)) {
			add(&w, "", 1);
			char *end = NULL;
			const long long v = w.bad ? 0 : strtoll((char *)w.p, &end, 0);
			if (end && !*end && end != (char *)w.p) {
				uint8_t b[8];
				int k = 0;
				for (int i = 0; i < 8; i++)
					b[i] = (uint8_t)((unsigned long long)v >> (56 - 8 * i));
				while (k < 7 && ((b[k] == 0 && !(b[k + 1] & 0x80)) || (b[k] == 0xff && (b[k + 1] & 0x80))))
					k++;
				tlv(out, 0x02, b + k, (size_t)(8 - k));
				ok = true;
			}
		}
	} else if (!strcmp(name, "array")) {
		ok = kind == 2;
		while (!ok) {
			char n[32];
			int k;
			const char *t;
			size_t l;
			if (!tag(s, e, n, sizeof(n), &k, &t, &l))
				break;
			if (k == 1) {
				ok = !strcmp(n, "array");
				break;
			}
			if (!value(s, e, n, k, &w, deep + 1))
				break;
		}
		if (ok)
			tlv(out, 0x30, w.p, w.n);
	} else if (!strcmp(name, "dict")) {
		if (kind == 2) {
			tlv(out, 0xb0, NULL, 0);
			ok = true;
		} else
			ok = dict(s, e, out, deep);
	}
	ok = ok && !w.bad;
	free(w.p);
	return ok;
}

uint8_t *
entitlements_der(const char *xml, size_t n, size_t *dern)
{
	const char *s = xml, *e = xml + n, *t;
	char name[32];
	int kind;
	size_t l;
	struct buf in = { 0 }, out = { 0 };
	static const uint8_t version[] = { 0x02, 0x01, 0x01 };
	*dern = 0;
	add(&in, version, sizeof(version));
	if (!tag(&s, e, name, sizeof(name), &kind, &t, &l) || strcmp(name, "plist") || kind != 0 ||
	    !tag(&s, e, name, sizeof(name), &kind, &t, &l) || strcmp(name, "dict") || kind == 1 || !value(&s, e, name, kind, &in, 0)) {
		free(in.p);
		return NULL;
	}
	tlv(&out, 0x70, in.p, in.n);
	const bool bad = in.bad || out.bad;
	free(in.p);
	if (bad) {
		free(out.p);
		return NULL;
	}
	*dern = out.n;
	return out.p;
}

/* ---- the signature ---- */

static bool
says_true(const char *xml, size_t n, const char *key)
{
	char want[128];
	const int k = snprintf(want, sizeof(want), "<key>%s</key>", key);
	for (size_t i = 0; k > 0 && i + (size_t)k < n; i++)
		if (!memcmp(xml + i, want, (size_t)k)) {
			i += (size_t)k;
			while (i < n && (xml[i] == ' ' || xml[i] == '\n' || xml[i] == '\t' || xml[i] == '\r'))
				i++;
			return n - i >= 6 && !memcmp(xml + i, "<true/", 6);
		}
	return false;
}

static void
blob(struct buf *b, uint32_t magic, const void *p, size_t n)
{
	uint8_t h[8];
	put32(h, magic);
	put32(h + 4, (uint32_t)(n + 8));
	add(b, h, 8);
	add(b, p, n);
}

#define UP(v, a) (((v) + (a) - 1) / (a) * (a))

const char *
macho_sign(const uint8_t *d, uint64_t len, const char *ident, const char *xml, size_t xmln, const uint8_t *info, size_t infon,
    const uint8_t *res, size_t resn, uint8_t **outp, uint64_t *outn)
{
	uint32_t i = 0;
	uint64_t p = 32, linkedit = 0, sig = 0, text_off = 0, text_size = 0, lowest = UINT64_MAX;
	struct lc c;
	bool bad = false;
	*outp = NULL;
	if (len < 32 || le32(d) != MAGIC64 || le32(d + 4) != ARM64)
		return "not a thin arm64 program";
	if (len > 0xf0000000u)
		return "too large";
	while (next_lc(d, len, &i, &p, &c, &bad)) {
		if (c.cmd == LC_SIGNATURE && c.size >= 16)
			sig = c.at;
		if (c.cmd != LC_SEGMENT_64 || c.size < SEG64)
			continue;
		const uint8_t *s = d + c.at;
		if (le64(s + 40) > len || le64(s + 48) > len - le64(s + 40))
			return "a segment reaches past the end of the file";
		if (!strncmp((const char *)s + 8, "__LINKEDIT", 16))
			linkedit = c.at;
		if (!strncmp((const char *)s + 8, "__TEXT", 16)) {
			text_off = le64(s + 40);
			text_size = le64(s + 48);
		}
		const uint32_t sections = le32(s + 64);
		if (SEG64 + (uint64_t)sections * SECT64 > c.size)
			return "its load commands are damaged";
		for (uint32_t k = 0; k < sections; k++) {
			const uint32_t off = le32(s + SEG64 + k * SECT64 + 48), type = le32(s + SEG64 + k * SECT64 + 64) & 0xff;
			if (off && type != 1 && type != 0xc && type != 0x12 && off < lowest)	/* not the zero-filled ones */
				lowest = off;
		}
	}
	if (bad || p != 32 + (uint64_t)le32(d + 20))		/* they end where the header says: ours goes there */
		return "its load commands are damaged";
	if (!linkedit)
		return "it has no __LINKEDIT";

	/* where the code ends: at the old signature, else at the end of the file */
	uint64_t limit = len;
	const uint64_t le_off = le64(d + linkedit + 40);
	if (sig) {
		limit = le32(d + sig + 8);
		if (limit > len || limit < le_off)
			return "its old signature is not where it should be";
	} else {
		if (le_off + le64(d + linkedit + 48) != len)
			return "something follows its __LINKEDIT";
		limit = UP(len, 16);
		const uint64_t end = 32 + (uint64_t)le32(d + 20);
		if (end + 16 > lowest || end + 16 > len)
			return "no room for a signature's load command";
		for (uint64_t k = end; k < end + 16; k++)
			if (d[k])
				return "no room for a signature's load command";
	}
	if (limit & 15)
		return "its old signature is not where it should be";

	/* the parts */
	struct buf req = { 0 }, ent = { 0 }, der = { 0 }, cms = { 0 };
	static const uint8_t none[4];
	blob(&req, CS_REQUIREMENTS, none, 4);
	blob(&cms, CS_WRAPPER, NULL, 0);
	uint64_t seg_flags = le32(d + 12) == 2;
	if (xml) {
		size_t dn;
		uint8_t *dp = entitlements_der(xml, xmln, &dn);
		if (!dp) {
			free(req.p);
			free(cms.p);
			return "its entitlements cannot be read";
		}
		blob(&ent, CS_ENTITLEMENTS, xml, xmln);
		blob(&der, CS_ENTITLEMENTS_DER, dp, dn);
		free(dp);
		if (says_true(xml, xmln, "get-task-allow"))
			seg_flags |= 0x10;
		if (says_true(xml, xmln, "dynamic-codesigning"))
			seg_flags |= 0x40;
	}

	const uint32_t special = xml ? 7 : res ? 3 : 2, slots = (uint32_t)((limit + PAGE - 1) / PAGE), nblobs = xml ? 5 : 3;
	const uint32_t idn = (uint32_t)strlen(ident) + 1, hash_at = 88 + idn + special * 32, cd_n = hash_at + slots * 32;
	const uint64_t sig_n = UP(12 + 8 * (uint64_t)nblobs + cd_n + req.n + ent.n + der.n + cms.n, 16);
	uint8_t *o = calloc(1, (size_t)(limit + sig_n));
	if (!o || req.bad || ent.bad || der.bad || cms.bad) {
		free(o);
		free(req.p);
		free(ent.p);
		free(der.p);
		free(cms.p);
		return "out of memory";
	}
	memcpy(o, d, (size_t)(limit < len ? limit : len));
	if (!sig) {
		sig = 32 + (uint64_t)le32(o + 20);
		set32(o + sig, LC_SIGNATURE);
		set32(o + sig + 4, 16);
		set32(o + 16, le32(o + 16) + 1);
		set32(o + 20, le32(o + 20) + 16);
	}
	set32(o + sig + 8, (uint32_t)limit);
	set32(o + sig + 12, (uint32_t)sig_n);
	set64(o + linkedit + 48, limit + sig_n - le_off);
	set64(o + linkedit + 32, UP(limit + sig_n - le_off, SEGPAGE));

	/* SuperBlob, its index, the CodeDirectory */
	uint8_t *s = o + limit, *x = s + 12;
	uint32_t at = 12 + 8 * nblobs;
	put32(s, CS_EMBEDDED);
	put32(s + 4, (uint32_t)(12 + 8 * nblobs + cd_n + req.n + ent.n + der.n + cms.n));
	put32(s + 8, nblobs);
	uint8_t *cd = s + at;
#define INDEX(type) do { put32(x, (type)); put32(x + 4, at); x += 8; } while (0)
#define PART(type, b) do { INDEX(type); memcpy(s + at, (b).p, (b).n); at += (uint32_t)(b).n; } while (0)
	INDEX(0);
	at += cd_n;
	PART(2, req);
	if (xml) {
		PART(5, ent);
		PART(7, der);
	}
	PART(0x10000, cms);

	put32(cd, CS_CODEDIRECTORY);
	put32(cd + 4, cd_n);
	put32(cd + 8, 0x20400);
	put32(cd + 12, CS_ADHOC);
	put32(cd + 16, hash_at);
	put32(cd + 20, 88);			/* the identifier */
	put32(cd + 24, special);
	put32(cd + 28, slots);
	put32(cd + 32, (uint32_t)limit);
	cd[36] = 32;
	cd[37] = 2;				/* SHA-256 */
	cd[39] = 12;				/* 4 KB pages */
	put64(cd + 64, text_off);
	put64(cd + 72, text_size);
	put64(cd + 80, seg_flags);
	memcpy(cd + 88, ident, idn);
	uint8_t *h = cd + hash_at;
	if (info)
		sha256(info, infon, h - 32);
	sha256(req.p, req.n, h - 64);
	if (res)
		sha256(res, resn, h - 96);
	if (xml) {
		sha256(ent.p, ent.n, h - 5 * 32);
		sha256(der.p, der.n, h - 7 * 32);
	}
	for (uint32_t k = 0; k < slots; k++) {
		const uint64_t from = (uint64_t)k * PAGE, n = limit - from < PAGE ? limit - from : PAGE;
		sha256(o + from, n, h + (uint64_t)k * 32);
	}
	free(req.p);
	free(ent.p);
	free(der.p);
	free(cms.p);
	*outp = o;
	*outn = limit + sig_n;
	return NULL;
}
