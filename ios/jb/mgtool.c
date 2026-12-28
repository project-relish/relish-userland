/*
 * mgtool: reads and edits MobileGestalt's answer cache (CacheExtra in com.apple.MobileGestalt.plist),
 * whose keys are base64(MD5("MGCopyAnswer" + name)) cut to 22 characters.
 *
 *   mgtool get NAME...          print each answer the cache has
 *   mgtool set NAME INTEGER     replace one integer answer (a copy of the file is kept as .sweet-orig)
 *   mgtool setbool NAME true|false   add or replace a boolean answer (same copy)
 *   mgtool setint NAME INTEGER  add or replace an integer answer (same copy); for answers MobileGestalt
 *                               computes and does not cache, e.g. ArtworkDeviceSubType (2556: Dynamic Island)
 *   mgtool setstr NAME STRING   add or replace a string answer (same copy); e.g. WifiVendor, which BlueTool
 *                               reads to choose the Bluetooth chip's boot script (it otherwise waits for an
 *                               AppleOLYHAL service this phone does not have: "Manufacturer is -1")
 *   mgtool unset NAME           remove an answer (MobileGestalt computes it again)
 *   mgtool screen W H SCALE     the screen's size and scale, e.g. 1179 2556 3 (2026-12-27). main-screen-width/height come from one record of 24
 *                               bytes, the answer @oBbtJ8x+s1q0OkaiocPuog ("static screen info"): int width, height, pitch, float scale,
 *                               rotation, int class (read in 27.2's libMobileGestalt). main-screen-scale has its own word in CacheData, the
 *                               cache's binary part: the word that holds the old one is changed, checked by asking MobileGestalt anew in a
 *                               process of its own, and put back if it was another. ArtworkTraits' subtype (H) and scale too.
 *                               Exit 0: all was so already, 10: changed, else: not done.
 *   mgtool live                 the size and scale MobileGestalt answers now
 *
 * NAME may be @KEY for a key given already obfuscated (its name is not known): powerd's battery
 * authentication policy asks @D6/BMDrlb8V3WSiqL8gL+w (2026-11-26).
 * NAME may be GROUP/ENTRY for an entry of an answer that is a dictionary: ArtworkTraits/ArtworkDeviceSubType
 * is the device subtype SpringBoard lays its screen out by (2556 = iPhone 14 Pro: Dynamic Island). A
 * dictionary answer is printed entry by entry.
 *
 * Safari (jb2): WebKit asks for 10-bit 'w30r' / 'b3a8' tiles on a P3 display, and only its sRGB
 * (BGRA) surfaces get drawn here; an sRGB answer for the display gamut keeps it on BGRA. MIT, as
 * userland/.
 */
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CACHE "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"

static CFStringRef
obfuscated(const char *name)
{
	char in[256];
	unsigned char md[CC_MD5_DIGEST_LENGTH];
	if (name[0] == '@') {           /* 2026-11-26: @KEY = an already obfuscated key (name unknown) */
		return CFStringCreateWithCString(NULL, name + 1, kCFStringEncodingASCII);
	}
	snprintf(in, sizeof(in), "MGCopyAnswer%s", name);
	CC_MD5(in, (CC_LONG)strlen(in), md);
	static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char out[25];
	int o = 0;
	for (int i = 0; i < 16; i += 3) {
		unsigned v = (unsigned)md[i] << 16 | (i + 1 < 16 ? (unsigned)md[i + 1] << 8 : 0) | (i + 2 < 16 ? md[i + 2] : 0);
		out[o++] = b64[(v >> 18) & 63];
		out[o++] = b64[(v >> 12) & 63];
		out[o++] = b64[(v >> 6) & 63];
		out[o++] = b64[v & 63];
	}
	out[22] = 0;
	return CFStringCreateWithCString(NULL, out, kCFStringEncodingASCII);
}

static void
print_value(const char *name, CFTypeRef v)
{
	if (v == NULL) {
		printf("mgtool: %s: not in the cache\n", name);
		return;
	}
	if (CFGetTypeID(v) == CFNumberGetTypeID()) {
		long long n = 0;
		CFNumberGetValue(v, kCFNumberLongLongType, &n);
		printf("mgtool: %s = %lld\n", name, n);
	} else if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
		printf("mgtool: %s = %s\n", name, CFBooleanGetValue(v) ? "true" : "false");
	} else if (CFGetTypeID(v) == CFStringGetTypeID()) {
		char buf[256] = "";
		CFStringGetCString(v, buf, sizeof(buf), kCFStringEncodingUTF8);
		printf("mgtool: %s = \"%s\"\n", name, buf);
	} else if (CFGetTypeID(v) == CFDictionaryGetTypeID()) {
		CFIndex count = CFDictionaryGetCount(v);
		const void **keys = calloc((size_t)count, sizeof(void *)), **values = calloc((size_t)count, sizeof(void *));
		printf("mgtool: %s = a dictionary of %ld\n", name, (long)count);
		CFDictionaryGetKeysAndValues(v, keys, values);
		for (CFIndex i = 0; i < count; i++) {
			char key[128] = "?", full[300];
			if (CFGetTypeID(keys[i]) == CFStringGetTypeID())
				CFStringGetCString(keys[i], key, sizeof(key), kCFStringEncodingUTF8);
			snprintf(full, sizeof(full), "%s/%s", name, key);
			print_value(full, values[i]);
		}
		free(keys);
		free(values);
	} else {
		printf("mgtool: %s = (type %lu)\n", name, (unsigned long)CFGetTypeID(v));
	}
}

/*
 * Where NAME's answer lives: CacheExtra itself, or for GROUP/ENTRY the dictionary that is GROUP's answer
 * (made if `make` and it is not there). *key is the key in that dictionary.
 */
static CFMutableDictionaryRef
container_of(CFMutableDictionaryRef extra, const char *name, CFStringRef *key, bool make)
{
	const char *slash = name[0] == '@' ? NULL : strchr(name, '/');   /* a raw @KEY may contain '/' */
	if (slash == NULL) {
		*key = obfuscated(name);
		return extra;
	}
	char group[128];
	snprintf(group, sizeof(group), "%.*s", (int)(slash - name), name);
	CFStringRef gkey = obfuscated(group);
	CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFDictionaryGetValue(extra, gkey);
	if (d != NULL && CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		printf("mgtool: %s is not a dictionary answer\n", group);
		return NULL;
	}
	if (d == NULL) {
		if (!make)
			return NULL;
		d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(extra, gkey, d);
		printf("mgtool: %s was not in the cache: made\n", group);
	}
	*key = CFStringCreateWithCString(NULL, slash + 1, kCFStringEncodingUTF8);
	return d;
}

struct screen {
	int w, h;
	float scale;
};

/* what MobileGestalt answers in this process: it reads the cache once, so ask in a new one (live) */
static int
answers(struct screen *s)
{
	CFTypeRef (*copy)(CFStringRef, CFDictionaryRef) = NULL;
	void *lib = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	if (lib != NULL)
		*(void **)&copy = dlsym(lib, "MGCopyAnswer");
	if (copy == NULL)
		return 0;
	CFTypeRef w = copy(CFSTR("main-screen-width"), NULL), h = copy(CFSTR("main-screen-height"), NULL), k = copy(CFSTR("main-screen-scale"), NULL);
	return w && h && k && CFGetTypeID(w) == CFNumberGetTypeID() && CFGetTypeID(h) == CFNumberGetTypeID() &&
	    CFGetTypeID(k) == CFNumberGetTypeID() && CFNumberGetValue(w, kCFNumberIntType, &s->w) &&
	    CFNumberGetValue(h, kCFNumberIntType, &s->h) && CFNumberGetValue(k, kCFNumberFloatType, &s->scale);
}

static int
live(const char *self, struct screen *s)
{
	extern char **environ;
	int p[2], st = -1, n = 0;
	pid_t pid;
	char *v[] = { (char *)self, "live", NULL };
	posix_spawn_file_actions_t f;
	if (pipe(p) != 0)
		return 0;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_adddup2(&f, p[1], 1);
	posix_spawn_file_actions_addclose(&f, p[0]);
	const int e = posix_spawn(&pid, self, &f, NULL, v, environ);
	posix_spawn_file_actions_destroy(&f);
	close(p[1]);
	FILE *in = fdopen(p[0], "r");
	if (e == 0 && in != NULL)
		n = fscanf(in, "%d %d %f", &s->w, &s->h, &s->scale);
	if (in != NULL)
		fclose(in);
	if (e == 0)
		(void)waitpid(pid, &st, 0);
	return n == 3;
}

static bool
write_cache(CFURLRef url, CFPropertyListRef pl, CFPropertyListFormat fmt)
{
	CFErrorRef err = NULL;
	CFWriteStreamRef ws = CFWriteStreamCreateWithFile(NULL, url);
	if (ws == NULL || !CFWriteStreamOpen(ws))
		return false;
	const bool ok = CFPropertyListWrite(pl, ws, fmt ? fmt : kCFPropertyListBinaryFormat_v1_0, 0, &err) > 0;
	CFWriteStreamClose(ws);
	CFRelease(ws);
	return ok;
}

/* the word of CacheData that WHAT (0 width, 1 height, 2 scale) is answered from: OLD there becomes NEW */
static bool
change_word(const char *self, CFURLRef url, CFPropertyListRef pl, CFPropertyListFormat fmt, CFMutableDataRef d, int what, uint32_t old, uint32_t new)
{
	static const char *const name[] = { "width", "height", "scale" };
	uint8_t *b = CFDataGetMutableBytePtr(d);
	const CFIndex n = CFDataGetLength(d);
	int tried = 0;
	for (CFIndex i = 0; i + 4 <= n && tried < 64; i += 4) {
		uint32_t v;
		memcpy(&v, b + i, 4);
		if (v != old)
			continue;
		struct screen s = { 0, 0, 0 };
		tried++;
		memcpy(b + i, &new, 4);
		if (!write_cache(url, pl, fmt)) {
			printf("mgtool: writing the cache failed\n");
			return false;
		}
		uint32_t got = 0;
		if (live(self, &s)) {
			got = what == 0 ? (uint32_t)s.w : (uint32_t)s.h;
			if (what == 2)
				memcpy(&got, &s.scale, 4);
		}
		if (got == new) {
			printf("mgtool: screen %s: word %#lx of %ld bytes, %#x -> %#x (look %d)\n", name[what], (long)i, (long)n, old, new, tried);
			return true;
		}
		memcpy(b + i, &old, 4);         /* another answer that happens to be the same */
	}
	(void)write_cache(url, pl, fmt);
	printf("mgtool: screen %s: %d words hold %#x, none is its answer\n", name[what], tried, old);
	return false;
}

static int
screen(const char *self, CFURLRef url, CFMutableDictionaryRef pl, CFMutableDictionaryRef extra, CFPropertyListFormat fmt, struct screen to)
{
	struct screen was;
	bool changed = false, ok = true;
	if (!live(self, &was)) {
		printf("mgtool: MobileGestalt does not answer\n");
		return 1;
	}
	/* 2026-12-27's first try left these in CacheExtra, where they do nothing */
	static const char *const stray[] = { "main-screen-width", "main-screen-height", "main-screen-scale" };
	for (int i = 0; i < 3; i++) {
		CFStringRef k = obfuscated(stray[i]);
		if (CFDictionaryContainsKey(extra, k)) {
			CFDictionaryRemoveValue(extra, k);
			changed = true;
		}
	}
	const long long want[2] = { to.h, (long long)to.scale };
	static const char *const art[] = { "ArtworkTraits/ArtworkDeviceSubType", "ArtworkTraits/ArtworkDeviceScaleFactor" };
	for (int i = 0; i < 2; i++) {
		CFStringRef k = NULL;
		CFMutableDictionaryRef c = container_of(extra, art[i], &k, false);
		long long now = -1;
		if (c == NULL) {
			printf("mgtool: no ArtworkTraits in the cache\n");
			ok = false;
			break;
		}
		CFTypeRef v = CFDictionaryGetValue(c, k);
		if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID())
			CFNumberGetValue(v, kCFNumberLongLongType, &now);
		if (now != want[i]) {
			CFDictionarySetValue(c, k, CFNumberCreate(NULL, kCFNumberLongLongType, &want[i]));
			changed = true;
		}
	}
	const CFStringRef rk = CFSTR("oBbtJ8x+s1q0OkaiocPuog");
	struct {
		int32_t w, h, pitch;
		float scale, rotation;
		int32_t class;
	} rec = { to.w, to.h, 458, to.scale, -1, -1 };
	CFDataRef r = CFDictionaryGetValue(extra, rk);
	if (r != NULL && CFGetTypeID(r) == CFDataGetTypeID() && CFDataGetLength(r) == (CFIndex)sizeof(rec)) {
		memcpy(&rec, CFDataGetBytePtr(r), sizeof(rec));
		printf("mgtool: screen record: %dx%d, %d a inch, @%.1fx, rotation %.0f, class %d\n", rec.w, rec.h, rec.pitch, (double)rec.scale,
		    (double)rec.rotation, rec.class);
	} else {
		printf("mgtool: screen record: %s, made\n", r == NULL ? "none" : "not as known");
		rec.w = 0;
	}
	if (rec.w != to.w || rec.h != to.h || rec.scale != to.scale) {
		rec.w = to.w;
		rec.h = to.h;
		rec.scale = to.scale;
		CFDictionarySetValue(extra, rk, CFDataCreate(NULL, (const UInt8 *)&rec, sizeof(rec)));
		changed = true;
	}
	if (changed && !write_cache(url, pl, fmt)) {
		printf("mgtool: writing the cache failed\n");
		return 1;
	}
	if (changed && !live(self, &was)) {
		printf("mgtool: MobileGestalt does not answer any more\n");
		return 1;
	}
	CFDataRef old = CFDictionaryGetValue(pl, CFSTR("CacheData"));
	if (was.w != to.w || was.h != to.h || was.scale != to.scale) {
		if (old == NULL || CFGetTypeID(old) != CFDataGetTypeID()) {
			printf("mgtool: no CacheData\n");
			return 1;
		}
		CFMutableDataRef d = CFDataCreateMutableCopy(NULL, 0, old);
		CFDictionarySetValue(pl, CFSTR("CacheData"), d);
		uint32_t a, b;
		if (was.w != to.w)
			ok &= change_word(self, url, pl, fmt, d, 0, (uint32_t)was.w, (uint32_t)to.w);
		if (was.h != to.h)
			ok &= change_word(self, url, pl, fmt, d, 1, (uint32_t)was.h, (uint32_t)to.h);
		if (was.scale != to.scale) {
			memcpy(&a, &was.scale, 4);
			memcpy(&b, &to.scale, 4);
			ok &= change_word(self, url, pl, fmt, d, 2, a, b);
		}
		changed = true;
	}
	(void)live(self, &was);
	printf("mgtool: MobileGestalt answers %dx%d @%.0fx%s\n", was.w, was.h, (double)was.scale, ok ? "" : ": NOT ALL AS ASKED");
	return !ok ? 1 : changed ? 10 : 0;
}

int
main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "live") == 0) {
		struct screen s;
		if (!answers(&s))
			return 1;
		printf("%d %d %f\n", s.w, s.h, (double)s.scale);
		return 0;
	}
	const bool isscreen = argc == 5 && strcmp(argv[1], "screen") == 0;
	int setbool = argc > 1 && strcmp(argv[1], "setbool") == 0;
	int setint = argc > 1 && strcmp(argv[1], "setint") == 0;
	int unset = argc > 1 && strcmp(argv[1], "unset") == 0;
	int setstr = argc > 1 && strcmp(argv[1], "setstr") == 0;
	if (!isscreen && (argc < 3 || (strcmp(argv[1], "get") != 0 && strcmp(argv[1], "set") != 0 && !setbool && !setint && !setstr &&
	    !unset) ||
	    (strcmp(argv[1], "get") != 0 && !unset && argc != 4) || (unset && argc != 3))) {
		fprintf(stderr, "usage: mgtool get NAME... | mgtool set NAME INTEGER | mgtool setint NAME INTEGER | "
		    "mgtool setbool NAME true|false | mgtool setstr NAME STRING | mgtool unset NAME\n");
		return 2;
	}
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)CACHE, strlen(CACHE), false);
	CFReadStreamRef rs = CFReadStreamCreateWithFile(NULL, url);
	if (rs == NULL || !CFReadStreamOpen(rs)) {
		printf("mgtool: cannot open " CACHE "\n");
		return 1;
	}
	CFPropertyListFormat fmt = 0;
	CFErrorRef err = NULL;
	CFPropertyListRef pl = CFPropertyListCreateWithStream(NULL, rs, 0, kCFPropertyListMutableContainersAndLeaves, &fmt, &err);
	CFReadStreamClose(rs);
	if (pl == NULL || CFGetTypeID(pl) != CFDictionaryGetTypeID()) {
		printf("mgtool: the cache is not a dictionary\n");
		return 1;
	}
	CFMutableDictionaryRef extra = (CFMutableDictionaryRef)CFDictionaryGetValue(pl, CFSTR("CacheExtra"));
	if (extra == NULL || CFGetTypeID(extra) != CFDictionaryGetTypeID()) {
		printf("mgtool: no CacheExtra\n");
		return 1;
	}
	printf("mgtool: %ld answers in CacheExtra\n", (long)CFDictionaryGetCount(extra));
	if (isscreen) {
		struct screen to = { atoi(argv[2]), atoi(argv[3]), (float)atoi(argv[4]) };
		if (to.w < 320 || to.h < 480 || to.scale < 1 || to.scale > 3)
			return 2;
		return screen(strchr(argv[0], '/') ? argv[0] : "/var/local/bin/mgtool", url, (CFMutableDictionaryRef)pl, extra, fmt, to);
	}
	if (strcmp(argv[1], "get") == 0) {
		for (int i = 2; i < argc; i++)
		{
			CFStringRef k = NULL;
			CFMutableDictionaryRef c = container_of(extra, argv[i], &k, false);
			print_value(argv[i], c ? CFDictionaryGetValue(c, k) : NULL);
		}
		return 0;
	}
	CFStringRef key = NULL;
	/* a group is not made: an answer of one entry would hide the rest MobileGestalt computes */
	CFMutableDictionaryRef where = container_of(extra, argv[2], &key, false);
	if (where == NULL) {
		print_value(argv[2], NULL);
		if (!unset)
			printf("mgtool: its group is not in the cache: left alone\n");
		return unset ? 0 : 1;
	}
	CFTypeRef old = CFDictionaryGetValue(where, key);
	print_value(argv[2], old);
	CFTypeRef nv = NULL;
	if (unset) {
		if (old == NULL) {
			printf("mgtool: %s is not in the cache: nothing to remove\n", argv[2]);
			return 0;
		}
	} else if (setbool) {
		/*
		 * WebKit's screenSupportsExtendedColor() is MGGetBoolAnswer(HasExtendedColorDisplay), which
		 * MobileGestalt derives from the model (iPhone10,3: true), not from the device tree; an
		 * answer in CacheExtra is what MobileGestalt returns first.
		 */
		nv = strcmp(argv[3], "true") == 0 ? kCFBooleanTrue : kCFBooleanFalse;
	} else if (setstr) {
		nv = CFStringCreateWithCString(NULL, argv[3], kCFStringEncodingUTF8);
	} else if (setint) {
		long long n = strtoll(argv[3], NULL, 0);
		nv = CFNumberCreate(NULL, kCFNumberLongLongType, &n);
	} else {
		if (old == NULL || CFGetTypeID(old) != CFNumberGetTypeID()) {
			printf("mgtool: %s is not an integer answer in the cache: left alone\n", argv[2]);
			return 1;
		}
		long long n = strtoll(argv[3], NULL, 0);
		nv = CFNumberCreate(NULL, kCFNumberLongLongType, &n);
	}
	if (unset)
		CFDictionaryRemoveValue(where, key);
	else
		CFDictionarySetValue(where, key, nv);
	if (access(CACHE ".sweet-orig", F_OK) != 0) {
		FILE *in = fopen(CACHE, "rb"), *out = fopen(CACHE ".sweet-orig", "wb");
		char buf[65536];
		size_t k;
		while (in != NULL && out != NULL && (k = fread(buf, 1, sizeof(buf), in)) > 0)
			fwrite(buf, 1, k, out);
		if (in != NULL)
			fclose(in);
		if (out != NULL)
			fclose(out);
	}
	CFWriteStreamRef ws = CFWriteStreamCreateWithFile(NULL, url);
	if (ws == NULL || !CFWriteStreamOpen(ws) ||
	    CFPropertyListWrite(pl, ws, fmt ? fmt : kCFPropertyListBinaryFormat_v1_0, 0, &err) <= 0) {
		printf("mgtool: writing the cache failed\n");
		return 1;
	}
	CFWriteStreamClose(ws);
	if (unset)
		printf("mgtool: %s removed\n", argv[2]);
	else
		print_value(argv[2], nv);
	printf("mgtool: written (original in " CACHE ".sweet-orig)\n");
	return 0;
}
