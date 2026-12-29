/*
 * relish-update: the phone's side of relish-server (ProjectRelish/server), for the Relish app: relish-settingsd runs it as root.
 *   relish-update pair HOST[:PORT] CODE    keep the server, if it answers
 *   relish-update forget
 *   relish-update status                   what the server has, and what is here
 *   relish-update ios | ipas
 *   relish-update build boot SYSTEMS CONSOLE | build helpers    SYSTEMS as iOS,macOS,Android; CONSOLE 0 or 1
 *   relish-update wait JOB                 a build that is already running
 *   relish-update boot NAME | driver | helpers | ipa NAME       fetch and put in place
 * Lines on stdout are the answer, the last one "ok" or "error WHY"; "progress PERCENT WHAT" on the way.
 *
 * Every answer is signed with the pairing code's key, every file's SHA-256 too; nothing is touched before the whole file is here and right. An image is
 * written only if it says it was built for this phone, through /dev/sweetbootb (boot_b and nothing else): header cleared, the rest, all read back,
 * the header last. The driver and the helpers are unpacked beside the old ones and change places with them. MIT.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#include <spawn.h>
#include <sys/sysctl.h>
#else			/* the test on Linux (tests/update-test.py) */
#include <openssl/sha.h>
#include <spawn.h>
#define CC_SHA256_CTX SHA256_CTX
#define CC_SHA256_Init SHA256_Init
#define CC_SHA256_Update SHA256_Update
#define CC_SHA256_Final SHA256_Final
#endif
#ifndef ROOT
#define ROOT ""
#endif
#define CONF ROOT "/var/local/relish-server.conf"
#define TEMP ROOT "/private/var/tmp/relish-update"
#define BOOTB ROOT "/dev/sweetbootb"
#define INBOX ROOT "/private/var/mobile/Library/Relish/Inbox"
#define BIN ROOT "/var/local/bin"
#define EXT ROOT "/System/Library/Extensions"
#define TAG ROOT "/var/local/relish-driver.tag"
#define BUNDLE "NativeAdrenoMetal.bundle"
#define BLOCK 4096
#define PIECE (1 << 20)

static char host[256], port[8] = "8737";
static uint8_t key[32];
static int mine;			/* we hold the lock: TEMP is ours */
#define LOCK ROOT "/var/local/relish-update.lock"	/* relish-settingsd looks at it before a restart */

static void __attribute__((format(printf, 1, 2), noreturn))
fail(const char *f, ...)
{
	va_list a;
	if (mine)
		unlink(TEMP);
	printf("error ");
	va_start(a, f);
	vprintf(f, a);
	va_end(a);
	printf("\n");
	fflush(stdout);
	exit(0);
}

static void
progress(int percent, const char *what)
{
	static int last = -1;
	static char said[128];
	if (percent == last && !strcmp(what, said))
		return;
	last = percent;
	snprintf(said, sizeof(said), "%s", what);
	printf("progress %d %s\n", percent, what);
	fflush(stdout);
}

/* ---- the signature ---- */

static void
hex(const uint8_t *b, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		snprintf(out + 2 * i, 3, "%02x", b[i]);
}

static void
sha(const void *b, size_t n, uint8_t out[32])
{
	CC_SHA256_CTX c;
	CC_SHA256_Init(&c);
	CC_SHA256_Update(&c, b, (unsigned)n);
	CC_SHA256_Final(out, &c);
}

static void
sign(const char *text, char out[65])
{
	uint8_t pad[64], d[32];
	CC_SHA256_CTX c;
	for (int i = 0; i < 64; i++)
		pad[i] = (i < 32 ? key[i] : 0) ^ 0x36;
	CC_SHA256_Init(&c);
	CC_SHA256_Update(&c, pad, 64);
	CC_SHA256_Update(&c, text, (unsigned)strlen(text));
	CC_SHA256_Final(d, &c);
	for (int i = 0; i < 64; i++)
		pad[i] ^= 0x36 ^ 0x5c;
	CC_SHA256_Init(&c);
	CC_SHA256_Update(&c, pad, 64);
	CC_SHA256_Update(&c, d, 32);
	CC_SHA256_Final(d, &c);
	hex(d, 32, out);
}

static int
same(const char *a, const char *b)
{
	unsigned x = 0;
	if (strlen(a) != 64 || strlen(b) != 64)
		return 0;
	for (int i = 0; i < 64; i++)
		x |= (unsigned)(a[i] ^ b[i]);
	return x == 0;
}

/* 16 letters of Crockford's alphabet, dashes and spaces aside; what is easily misread is taken as meant */
static int
key_from(const char *code)
{
	static const char abc[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
	char t[64] = "relish-server pairing 1\n";
	size_t n = strlen(t), first = n;
	for (; *code; code++) {
		char c = (char)toupper((unsigned char)*code);
		if (c == '-' || c == ' ')
			continue;
		c = c == 'I' || c == 'L' ? '1' : c == 'O' ? '0' : c == 'U' ? 'V' : c;
		if (!strchr(abc, c) || n - first == 16)
			return -1;
		t[n++] = c;
	}
	if (n - first != 16)
		return -1;
	sha(t, n, key);
	return 0;
}

static int
set_host(const char *h)
{
	const char *c = strchr(h, ':');
	const size_t n = c ? (size_t)(c - h) : strlen(h);
	if (!n || n >= sizeof(host) || h[0] == '-' || strspn(h, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != n)
		return -1;
	if (c && (strlen(c + 1) < 1 || strlen(c + 1) > 5 || strspn(c + 1, "0123456789") != strlen(c + 1)))
		return -1;
	memcpy(host, h, n);
	host[n] = 0;
	if (c)
		snprintf(port, sizeof(port), "%s", c + 1);
	return 0;
}

static int
load(void)
{
	char line[400], h[300] = "", k[65] = "";
	FILE *f = fopen(CONF, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		(void)sscanf(line, "server=%299s", h);
		(void)sscanf(line, "key=%64[0-9a-f]", k);
	}
	fclose(f);
	if (strlen(k) != 64 || set_host(h) != 0)
		return -1;
	for (int i = 0; i < 32; i++) {
		unsigned v;
		(void)sscanf(k + 2 * i, "%2x", &v);
		key[i] = (uint8_t)v;
	}
	return 0;
}

/* ---- the connection ---- */

struct reply {
	int s;
	char buf[16384];		/* the headers, and what came with them */
	size_t have, at;
	long long length;
	char nonce[33], mac[65], filesha[65], filemac[65];
};

static int
dial(void)
{
	struct addrinfo hint = { .ai_socktype = SOCK_STREAM }, *list = NULL;
	int s = -1;
	if (getaddrinfo(host, port, &hint, &list) != 0)
		return -1;
	for (struct addrinfo *a = list; a && s < 0; a = a->ai_next) {
		s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
		const struct timeval tv = { .tv_sec = 8 };
		if (s < 0)
			continue;
		(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		const int fl = fcntl(s, F_GETFL);
		(void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
		int e = connect(s, a->ai_addr, a->ai_addrlen) == 0 ? 0 : errno;
		if (e == EINPROGRESS) {
			fd_set w;
			struct timeval t = tv;
			socklen_t n = sizeof(e);
			FD_ZERO(&w);
			FD_SET(s, &w);
			if (select(s + 1, NULL, &w, NULL, &t) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &n) != 0)
				e = ETIMEDOUT;
		}
		(void)fcntl(s, F_SETFL, fl);
		if (e) {
			close(s);
			s = -1;
		}
	}
	freeaddrinfo(list);
	return s;
}

static int
all_out(int s, const char *b, size_t n)
{
	while (n) {
		const ssize_t r = write(s, b, n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		b += r;
		n -= (size_t)r;
	}
	return 0;
}

static ssize_t
more(struct reply *r, void *b, size_t n)
{
	if (r->at < r->have) {
		n = n < r->have - r->at ? n : r->have - r->at;
		memcpy(b, r->buf + r->at, n);
		r->at += n;
		return (ssize_t)n;
	}
	ssize_t g;
	while ((g = read(r->s, b, n)) < 0 && errno == EINTR)
		;
	return g;
}

/* one header's value into OUT ("" without) */
static void
header(const char *all, const char *name, char *out, size_t n)
{
	const size_t l = strlen(name);
	out[0] = 0;
	for (const char *p = strstr(all, "\r\n"); p; p = strstr(p + 2, "\r\n"))
		if (!strncasecmp(p + 2, name, l) && p[2 + l] == ':') {
			p += 3 + l;
			p += strspn(p, " ");
			const size_t v = strcspn(p, "\r\n");
			snprintf(out, n, "%.*s", (int)(v < n ? v : n - 1), p);
			return;
		}
}

/* 0 with the answer's head read, or -1 and why */
static int
ask(struct reply *r, const char *body, const char **why)
{
	uint8_t rnd[16], d[32];
	char bodysha[65], text[256], mac[65], id[32], head[700], v[200], kid[52] = "relish-server id 1\n";
	const long long now = (long long)time(NULL);

	*why = "The server does not answer. Is relish-server running, and the phone in the same Wi-Fi?";
	memset(r, 0, sizeof(*r));
	if ((r->s = dial()) < 0)
		return -1;
	const struct timeval tv = { .tv_sec = 60 };
	(void)setsockopt(r->s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	arc4random_buf(rnd, sizeof(rnd));		/* (the iPhone SDK has no sys/random.h) */
	hex(rnd, 16, r->nonce);
	sha(body, strlen(body), d);
	hex(d, 32, bodysha);
	snprintf(text, sizeof(text), "ask\n%lld\n%s\n%s", now, r->nonce, bodysha);
	sign(text, mac);
	memcpy(kid + 19, key, 32);
	sha(kid, 19 + 32, d);
	hex(d, 8, id);
	snprintf(head, sizeof(head), "POST /1 HTTP/1.1\r\nHost: relish\r\nConnection: close\r\nContent-Length: %zu\r\nX-Relish: %s %lld %s %s\r\n\r\n",
	    strlen(body), id, now, r->nonce, mac);
	if (all_out(r->s, head, strlen(head)) != 0 || all_out(r->s, body, strlen(body)) != 0)
		return -1;
	char *end = NULL;
	while (!end && r->have < sizeof(r->buf) - 1) {
		const ssize_t n = read(r->s, r->buf + r->have, sizeof(r->buf) - 1 - r->have);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		r->have += (size_t)n;
		r->buf[r->have] = 0;
		end = strstr(r->buf, "\r\n\r\n");
	}
	if (!end)
		return -1;
	end[2] = 0;		/* the headers end with their last line's end */
	r->at = (size_t)(end + 4 - r->buf);
	header(r->buf, "Content-Length", v, sizeof(v));
	r->length = v[0] ? strtoll(v, NULL, 10) : -1;
	header(r->buf, "X-Relish", r->mac, sizeof(r->mac));
	header(r->buf, "X-Relish-File", v, sizeof(v));
	(void)sscanf(v, "%64s %64s", r->filesha, r->filemac);
	*why = "This is not relish-server, or not a version this app knows.";
	return r->length < 0 || strncmp(r->buf, "HTTP/1.", 7) ? -1 : 0;
}

/* the answer's text, checked, without its last line; ends the program with the server's words when it says no */
static char *
answer(struct reply *r)
{
	uint8_t d[32];
	char h[65], text[200], mac[65];
	const int unsigned_ = !r->mac[0];
	if (r->length > 1 << 20)
		fail("The server's answer is too long.");
	char *b = calloc(1, (size_t)r->length + 1);
	size_t n = 0;
	while (b && n < (size_t)r->length) {
		const ssize_t g = more(r, b + n, (size_t)r->length - n);
		if (g <= 0)
			fail("The connection to the server broke off.");
		n += (size_t)g;
	}
	close(r->s);
	if (!b)
		fail("no memory");
	if (unsigned_) {	/* it could not check us, so its words are only shown, and as such */
		b[strcspn(b, "\r\n")] = 0;
		for (char *p = b; *p; p++)
			if ((unsigned char)*p < 32)
				*p = ' ';
		if (!strncmp(b, "error ", 6))
			fail("%.200s", b + 6);
		fail("This is not relish-server.");
	}
	sha(b, n, d);
	hex(d, 32, h);
	snprintf(text, sizeof(text), "answer\n%s\n%s", r->nonce, h);
	sign(text, mac);
	if (!same(mac, r->mac))
		fail("The answer is not signed by your server. Pair again.");
	char *last = b;
	while (n && b[n - 1] == '\n')
		b[--n] = 0;
	for (char *p = b; *p; p++)
		if (*p == '\n')
			last = p + 1;
	if (!strncmp(last, "error ", 6))
		fail("%.200s", last + 6);
	if (strcmp(last, "ok"))
		fail("The server's answer is not whole.");
	*last = 0;
	return b;
}

static char *
talk(const char *body)
{
	static struct reply r;
	const char *why;
	if (ask(&r, body, &why) != 0)
		fail("%s", why);
	return answer(&r);
}

/* "KEY=" at the start of a line: its value into OUT */
static int
value(const char *t, const char *k, char *out, size_t n)
{
	const size_t l = strlen(k);
	for (const char *p = t; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
		if (!strncmp(p, k, l) && p[l] == '=') {
			snprintf(out, n, "%.*s", (int)strcspn(p + l + 1, "\n"), p + l + 1);
			return 1;
		}
	out[0] = 0;
	return 0;
}

/* a file whole into TEMP, checked. Its size; SHA (65) */
static long long
fetch(const char *body, const char *what, long long most, char *shaout)
{
	static struct reply r;
	static uint8_t b[1 << 16];
	const char *why;
	char text[256], mac[65], h[65];
	uint8_t d[32];
	CC_SHA256_CTX c;
	long long n = 0;

	progress(0, what);
	if (ask(&r, body, &why) != 0)
		fail("%s", why);
	if (!r.filesha[0]) {
		(void)answer(&r);
		fail("The server sent no file.");
	}
	snprintf(text, sizeof(text), "file\n%s\n%s\n%lld", r.nonce, r.filesha, r.length);
	sign(text, mac);
	if (!same(mac, r.filemac))
		fail("The file is not signed by your server. Pair again.");
	if (r.length <= 0 || r.length > most)
		fail("The file is too big (%lld MB).", r.length >> 20);
	unlink(TEMP);
	const int fd = open(TEMP, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		fail("No room for the file: %s", strerror(errno));
	CC_SHA256_Init(&c);
	while (n < r.length) {
		const long long left = r.length - n;
		const ssize_t g = more(&r, b, left < (long long)sizeof(b) ? (size_t)left : sizeof(b));
		if (g <= 0)
			fail("The connection to the server broke off. Nothing was changed.");
		if (all_out(fd, (char *)b, (size_t)g) != 0)
			fail("The phone's storage is full. Nothing was changed.");
		CC_SHA256_Update(&c, b, (unsigned)g);
		n += g;
		progress((int)(n * 100 / r.length), what);
	}
	close(r.s);
	if (close(fd) != 0)
		fail("The phone's storage is full. Nothing was changed.");
	CC_SHA256_Final(d, &c);
	hex(d, 32, h);
	if (!same(h, r.filesha))
		fail("The file did not arrive whole. Nothing was changed.");
	if (shaout)
		snprintf(shaout, 65, "%s", h);
	return n;
}

/* ---- this phone ---- */

static const char *
model(void)
{
	static char m[32];
#ifdef __APPLE__
	size_t n = sizeof(m) - 1;
	if (sysctlbyname("kern.sweet_board", m, &n, NULL, 0) != 0)
		fail("This kernel does not say which phone this is.");
#else
	snprintf(m, sizeof(m), "%s", getenv("TEST_MODEL"));
#endif
	return m;
}

static long long
bootb_size(void)
{
#ifdef __APPLE__
	uint64_t v = 0;
	size_t n = sizeof(v);
	return sysctlbyname("kern.sweet_bootb_size", &v, &n, NULL, 0) == 0 ? (long long)v : 0;
#else
	struct stat st;
	return stat(BOOTB, &st) == 0 ? (long long)st.st_size : 0;
#endif
}

static void
words(const char *name, char *out, size_t n)
{
	out[0] = 0;
#ifdef __APPLE__
	size_t l = n - 1;
	if (sysctlbyname(name, out, &l, NULL, 0) != 0)
		out[0] = 0;
#else
	(void)name;
	(void)n;
#endif
}

/* ---- a boot image into boot_b ---- */

static int
whole(int fd, uint8_t *b, size_t n, off_t at, int out)
{
	size_t done = 0;
	while (done < n) {
		const ssize_t r = out ? pwrite(fd, b + done, n - done, at + (off_t)done) : pread(fd, b + done, n - done, at + (off_t)done);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		done += (size_t)r;
	}
	return 0;
}

/* boot_b closed and opened again: at a close the kernel writes the storage's own cache out, so what was written so far is there before what follows */
static int
again(int fd)
{
	return close(fd) != 0 ? -1 : open(BOOTB, O_RDWR);
}

/* how long the image with this header (version 2 at most) is; 0: not one */
static long long
image_length(const uint8_t *h)
{
	uint32_t v[11], extra[2] = { 0, 0 };
	memcpy(v, h, sizeof(v));			/* 2 kernel, 4 ramdisk, 6 second: sizes; 9 page, 10 version */
	const long long page = v[9];
	if (memcmp(h, "ANDROID!", 8) || (page != 2048 && page != 4096) || v[10] > 2)
		return 0;
	if (v[10] >= 1)
		memcpy(&extra[0], h + 1632, 4);		/* recovery dtbo */
	if (v[10] >= 2)
		memcpy(&extra[1], h + 1648, 4);		/* dtb */
	const uint32_t part[5] = { v[2], v[4], v[6], extra[0], extra[1] };
	long long all = page, last = 0;
	for (int i = 0; i < 5; i++)
		if (part[i]) {
			last = part[i];
			all += (last + page - 1) / page * page;
		}
	return last ? all - ((last + page - 1) / page * page - last) : all;
}

static void
put_boot(long long n)
{
	char want[80];
	const long long room = bootb_size(), blocks = (n + BLOCK - 1) / BLOCK * BLOCK;
	uint8_t *b = calloc(1, PIECE + 128), *back = malloc(PIECE);
	const int in = open(TEMP, O_RDONLY);
	int right = 0, e = 0;

	if (!b || !back)
		fail("no memory");
	if (in < 0)
		fail("The file is gone: %s", strerror(errno));
	if (blocks > room)
		fail("The image is bigger than boot_b (%lld of %lld MB).", n >> 20, room >> 20);
	/* for this phone? The words end there: "hotdog" is not "hotdogg" */
	snprintf(want, sizeof(want), "this boot image was built for %s", model());
	const size_t w = strlen(want);
	for (long long at = 0; at < n && !right; at += PIECE - 128) {
		const size_t k = n - at < PIECE ? (size_t)(n - at) : PIECE;
		if (whole(in, b, k, at, 0) != 0)
			fail("The file cannot be read back.");
		b[k] = 0;
		if (at == 0 && memcmp(b, "ANDROID!", 8))
			fail("This is not a boot image.");
		if (at == 0 && (image_length(b) == 0 || image_length(b) > n))
			fail("The image is not complete. Build it again. Nothing was changed.");
		for (uint8_t *p = b; !right && k > w && (p = memchr(p, 't', k - w - (size_t)(p - b))) != NULL; p++)
			right = !memcmp(p, want, w) && !isalnum(p[w]);
	}
	if (!right)
		fail("This image is not for this phone (%s). Nothing was changed.", model());
	int out = open(BOOTB, O_RDWR);
	if (out < 0)
		fail(errno == ENOENT ? "This needs a newer boot image first: flash one once with fastboot." : "boot_b cannot be opened: %s", strerror(errno));
	/* from here on it goes to its end, whoever listens */
	progress(0, "Writing");
	memset(b, 0, BLOCK);
	if (whole(out, b, BLOCK, 0, 1) != 0)
		fail("boot_b cannot be written: %s. Nothing was changed.", strerror(errno));
	if ((out = again(out)) < 0)
		e = errno ? errno : EIO;
	for (int round = 0; round < 2 && !e; round++)
		for (long long at = 0; at < blocks && !e; at += PIECE) {
			const size_t k = blocks - at < PIECE ? (size_t)(blocks - at) : PIECE;
			memset(b, 0, k);
			if (whole(in, b, n - at < (long long)k ? (size_t)(n - at) : k, at, 0) != 0)
				e = EIO;
			if (at == 0)
				memset(b, 0, BLOCK);
			if (!e && round == 0 && whole(out, b, k, at, 1) != 0)
				e = errno ? errno : EIO;
			if (!e && round == 1 && (whole(out, back, k, at, 0) != 0 || memcmp(b, back, k)))
				e = EIO;
			progress((int)((round * blocks + at) * 50 / blocks), round ? "Checking" : "Writing");
		}
	if (!e && (out = again(out)) < 0)
		e = errno ? errno : EIO;
	if (!e && (whole(in, b, BLOCK, 0, 0) != 0 || whole(out, b, BLOCK, 0, 1) != 0 || whole(out, back, BLOCK, 0, 0) != 0 || memcmp(b, back, BLOCK)))
		e = EIO;
	if (out >= 0 && close(out) != 0 && !e)
		e = errno;
	if (e)
		fail("Writing boot_b failed (%s). Do not restart the phone: try again first. If it was restarted, flash an image with fastboot.", strerror(e));
	progress(100, "Written");
}

/* ---- the driver and the helpers: a plain tar of ours ---- */

static long long
octal(const char *p, int n)
{
	long long v = 0;
	for (int i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++)
		v = v * 8 + (p[i] - '0');
	return v;
}

static int
make_dirs(char *path, size_t from)
{
	for (char *p = path + from; (p = strchr(p, '/')) != NULL; p++) {
		*p = 0;
		const int bad = mkdir(path, 0755) != 0 && errno != EEXIST;
		*p = '/';
		if (bad)
			return -1;
	}
	return 0;
}

/* every file of TEMP to DIR + its name; each name has to pass OK. How many, or -1 */
static int
untar(const char *dir, int (*ok)(const char *))
{
	FILE *f = fopen(TEMP, "r");
	uint8_t h[512], rest[512];
	static uint8_t b[1 << 16];
	int files = 0;
	while (f && fread(h, 1, 512, f) == 512) {
		char name[101], path[1200];
		unsigned sum = 0;
		memcpy(name, h, 100);
		name[100] = 0;
		if (!name[0]) {
			fclose(f);
			return files;
		}
		for (int i = 0; i < 512; i++)
			sum += i >= 148 && i < 156 ? ' ' : h[i];
		long long left = octal((char *)h + 124, 12);
		if (sum != (unsigned)octal((char *)h + 148, 8) || h[156] != '0' || h[345] || strstr(name, "..") || name[0] == '/' || !ok(name))
			break;
		snprintf(path, sizeof(path), "%s/%s", dir, name);
		if (make_dirs(path, strlen(dir) + 1) != 0)
			break;
		const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
		int bad = fd < 0;
		while (!bad && left > 0) {
			const size_t k = left < (long long)sizeof(b) ? (size_t)left : sizeof(b), pad = left <= (long long)sizeof(b) ? (512 - k % 512) % 512 : 0;
			bad = fread(b, 1, k, f) != k || all_out(fd, (char *)b, k) != 0 || fread(rest, 1, pad, f) != pad;
			left -= (long long)k;
		}
		if (!bad)
			bad = fchmod(fd, octal((char *)h + 100, 8) & 0111 ? 0755 : 0644) != 0;
		if (fd >= 0 && close(fd) != 0)
			bad = 1;
		if (bad)
			break;
		files++;
	}
	if (f)
		fclose(f);
	return -1;
}

static int
run(const char *path, const char *a, const char *b, const char *c)
{
	extern char **environ;
	char *v[] = { (char *)path, (char *)a, (char *)b, (char *)c, NULL };
	posix_spawn_file_actions_t f;
	pid_t pid;
	int st = -1;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_addopen(&f, 1, "/dev/null", O_WRONLY, 0);
	const int e = posix_spawn(&pid, path, &f, NULL, v, environ);
	posix_spawn_file_actions_destroy(&f);
	while (!e && waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return e ? e : WIFEXITED(st) ? WEXITSTATUS(st) : EIO;
}

/* a folder of ours and all in it: only the two names below ever come here */
static void
drop(const char *dir)
{
	if (run("/bin/rm", "-rf", dir, NULL) != 0)
		(void)run("/var/jb/usr/bin/rm", "-rf", dir, NULL);
}

static int
in_bundle(const char *n)
{
	return !strncmp(n, BUNDLE "/", sizeof(BUNDLE)) && n[sizeof(BUNDLE)];
}

#define NEWDIR EXT "/.relish-new"
#define OLDDIR EXT "/.relish-old"

static void
put_driver(const char *hash)
{
	struct stat st;
	if (stat(EXT "/" BUNDLE "/NativeAdrenoMetal", &st) != 0)
		fail("The driver has to be installed once from the computer (install-plugin-ios.sh).");
	progress(100, "Unpacking");
	drop(NEWDIR);
	if (mkdir(NEWDIR, 0755) != 0 || untar(NEWDIR, in_bundle) < 2 || stat(NEWDIR "/" BUNDLE "/NativeAdrenoMetal", &st) != 0 ||
	    stat(NEWDIR "/" BUNDLE "/librelish_nmb.dylib", &st) != 0) {
		drop(NEWDIR);
		fail("The driver could not be unpacked. Nothing was changed.");
	}
	sync();
	drop(OLDDIR);
	if (mkdir(OLDDIR, 0755) != 0 || rename(EXT "/" BUNDLE, OLDDIR "/" BUNDLE) != 0) {
		drop(NEWDIR);
		fail("The old driver could not be moved. Nothing was changed.");
	}
	if (rename(NEWDIR "/" BUNDLE, EXT "/" BUNDLE) != 0) {
		(void)rename(OLDDIR "/" BUNDLE, EXT "/" BUNDLE);
		drop(NEWDIR);
		fail("The new driver could not be put in place; the old one is back.");
	}
	drop(NEWDIR);		/* the old one stays until the next time: running programs may still read from it */
	FILE *f = fopen(TAG, "w");
	if (f) {
		fprintf(f, "%.16s\n", hash);
		fclose(f);
	}
	sync();
	/* its shaders beforehand, or the first pictures after the restart are slow (install-plugin-ios.sh) */
	progress(100, "Preparing shaders");
	if (stat(EXT "/" BUNDLE "/relish-air-warm", &st) == 0)
		(void)run(EXT "/" BUNDLE "/relish-air-warm", NULL, NULL, NULL);
}

static const char *const helpers[] = { "wland", "adspd", "slpid", "btbridge", "sweet-displayd", "sweet-gnssfeed" };
#define NHELPERS (sizeof(helpers) / sizeof(helpers[0]))

static int
a_helper(const char *n)
{
	for (size_t i = 0; i < NHELPERS; i++)
		if (!strcmp(n, helpers[i]))
			return 1;
	return 0;
}

static void
put_helpers(void)
{
	char a[300], b[300], c[300];
	drop(BIN "/.relish-new");
	if (mkdir(BIN "/.relish-new", 0755) != 0 || untar(BIN "/.relish-new", a_helper) != (int)NHELPERS) {
		drop(BIN "/.relish-new");
		fail("The helpers could not be unpacked. Nothing was changed.");
	}
	sync();
	for (size_t i = 0; i < NHELPERS; i++) {
		snprintf(a, sizeof(a), BIN "/.relish-new/%s", helpers[i]);
		snprintf(b, sizeof(b), BIN "/%s", helpers[i]);
		snprintf(c, sizeof(c), BIN "/%s.prev", helpers[i]);
		unlink(c);
		(void)link(b, c);
		if (rename(a, b) != 0)
			fail("%s could not be put in place: %s", helpers[i], strerror(errno));
	}
	drop(BIN "/.relish-new");
	sync();
}

/* ---- the requests ---- */

static void
follow(const char *id)
{
	char q[80], state[16], pc[8], line[100], result[80];
	if (strlen(id) != 16 || strspn(id, "0123456789abcdef") != 16)
		fail("no such build");
	snprintf(q, sizeof(q), "what=job\nid=%s\n", id);
	for (int lost = 0;;) {
		static struct reply r;
		const char *why;
		if (ask(&r, q, &why) != 0) {		/* the Wi-Fi was away for a moment */
			if (r.s >= 0)
				close(r.s);
			if (++lost > 20)
				fail("%s", why);
			sleep(3);
			continue;
		}
		lost = 0;
		char *t = answer(&r);
		(void)value(t, "state", state, sizeof(state));
		(void)value(t, "percent", pc, sizeof(pc));
		(void)value(t, "line", line, sizeof(line));
		(void)value(t, "result", result, sizeof(result));
		free(t);
		if (!strcmp(state, "failed"))
			fail("The build failed: %s", line);
		progress(atoi(pc), line[0] ? line : "Building");
		if (!strcmp(state, "done"))
			break;
#ifdef TESTING
		usleep(50000);
#else
		sleep(3);
#endif
	}
	printf("result=%s\n", result);
}

/* a name of the server's: goes back to it only, never into a path before it was looked at */
static const char *
plain(const char *n)
{
	const size_t l = strlen(n);
	if (l < 1 || l > 120 || n[0] == '.' || n[0] == '-' || strpbrk(n, "/\n\r="))
		fail("no such name");
	return n;
}

int
main(int argc, char **argv)
{
	const char *verb = argc > 1 ? argv[1] : "";
	char q[700], v[80], w[80], h[65];

	signal(SIGPIPE, SIG_IGN);
	setvbuf(stdout, NULL, _IOLBF, 0);
	umask(022);
	if (!strcmp(verb, "pair") && argc == 4) {
		if (set_host(argv[2]) != 0)
			fail("The address looks like 192.168.0.20 or my-mac.local.");
		if (key_from(argv[3]) != 0)
			fail("The code has 16 letters and digits, as relish-server pair shows them.");
		snprintf(q, sizeof(q), "what=status\nmodel=%s\n", model());
		char *t = talk(q);
		(void)value(t, "server", v, sizeof(v));
		(void)unlink(CONF ".new");
		const int fd = open(CONF ".new", O_WRONLY | O_CREAT | O_EXCL, 0600);
		char k[65];
		hex(key, 32, k);
		snprintf(q, sizeof(q), "server=%s:%s\nkey=%s\n", host, port, k);
		if (fd < 0 || all_out(fd, q, strlen(q)) != 0 || close(fd) != 0 || rename(CONF ".new", CONF) != 0)
			fail("It could not be saved: %s", strerror(errno));
		printf("server=%s\nok\n", v);
		return 0;
	}
	if (!strcmp(verb, "forget") && argc == 2) {
		if (unlink(CONF) != 0 && errno != ENOENT)
			fail("%s", strerror(errno));
		printf("ok\n");
		return 0;
	}
	const int paired = load() == 0;
	if (!strcmp(verb, "status") && argc == 2) {
		FILE *f = fopen(TAG, "r");
		char tag[20] = "";
		if (f) {
			(void)fscanf(f, "%16s", tag);
			fclose(f);
		}
		printf("paired=%d\nmodel=%s\ncanwrite=%d\nhavedriver=%s\n", paired, model(), bootb_size() > 0, tag);
		if (paired) {
			snprintf(q, sizeof(q), "what=status\nmodel=%s\n", model());
			fputs(talk(q), stdout);
		}
		printf("ok\n");
		return 0;
	}
	if (!paired)
		fail("Pair with your computer first: Updates > Update server.");
	if (!strcmp(verb, "ios") && argc == 2) {
		words("hw.machine", v, sizeof(v));
		words("kern.osproductversion", w, sizeof(w));
		snprintf(q, sizeof(q), "what=ios\nproduct=%s\nios=%s\n", v, w);
		fputs(talk(q), stdout);
	} else if (!strcmp(verb, "ipas") && argc == 2) {
		fputs(talk("what=ipas\n"), stdout);
	} else if (!strcmp(verb, "wait") && argc == 3) {
		follow(argv[2]);
	} else {
		/* one at a time from here on */
		if (strcmp(verb, "build")) {			/* (the server has one build at a time by itself, and a phone may restart meanwhile) */
			const int lk = open(LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
			if (lk < 0 || flock(lk, LOCK_EX | LOCK_NB) != 0)
				fail("Another update is still running.");
			mine = 1;
		}
		if (!strcmp(verb, "build") && ((argc == 5 && !strcmp(argv[2], "boot")) || (argc == 3 && !strcmp(argv[2], "helpers")))) {
			if (argc == 5)
				snprintf(q, sizeof(q), "what=build\nkind=boot\nmodel=%s\nos=%s\nconsole=%d\n", model(), plain(argv[3]), !strcmp(argv[4], "1"));
			else
				snprintf(q, sizeof(q), "what=build\nkind=helpers\nmodel=%s\n", model());
			(void)value(talk(q), "job", v, sizeof(v));
			printf("job=%s\n", v);
			follow(v);
		} else if (!strcmp(verb, "boot") && argc == 3) {
			const long long room = bootb_size();
			if (room <= 0)
				fail("This needs a newer boot image first: flash one once with fastboot.");
			snprintf(q, sizeof(q), "what=fetch\nkind=boot\nmodel=%s\nname=%s\n", model(), plain(argv[2]));
			put_boot(fetch(q, "Getting the image", room, NULL));
		} else if (!strcmp(verb, "driver") && argc == 2) {
			(void)fetch("what=fetch\nkind=driver\n", "Getting the driver", 1LL << 30, h);
			put_driver(h);
		} else if (!strcmp(verb, "helpers") && argc == 2) {
			(void)fetch("what=fetch\nkind=helpers\n", "Getting the helpers", 64LL << 20, NULL);
			put_helpers();
		} else if (!strcmp(verb, "ipa") && argc == 3) {
			char path[1200];
			const size_t l = strlen(plain(argv[2]));
			if (l < 5 || strcmp(argv[2] + l - 4, ".ipa"))
				fail("no such file");
			snprintf(q, sizeof(q), "what=fetch\nkind=ipa\nname=%s\n", argv[2]);
			(void)fetch(q, "Getting the app", 8LL << 30, NULL);
			snprintf(path, sizeof(path), INBOX "/%s", argv[2]);
			(void)mkdir(ROOT "/private/var/mobile/Library/Relish", 0755);
			(void)mkdir(INBOX, 0755);
			if (chmod(TEMP, 0644) != 0 || rename(TEMP, path) != 0)
				fail("The file could not be put in place: %s", strerror(errno));
#ifdef __APPLE__
			(void)lchown(ROOT "/private/var/mobile/Library/Relish", 501, 501);
			(void)lchown(INBOX, 501, 501);
			(void)lchown(path, 501, 501);
#endif
		} else {
			fprintf(stderr, "usage: see the top of relish-update.c\n");
			fail("no such request");
		}
	}
	if (mine)
		unlink(TEMP);
	printf("ok\n");
	return 0;
}
