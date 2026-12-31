/*
 * screen-pixels DIR (2026-12-30, macOS, root): the pixels the display controller reads, as they are in memory: DIR/phone.bgra (1440 x 3120, the panel's
 * upright rows) and, with a monitor on, DIR/monitor-WxH.bgra. For corruption: what is wrong here was drawn wrong, what is right here goes wrong on
 * the way to the glass. macOS's screencapture gives nothing over SSH. Reads only, and only the bootloader's display memory (0x9c000000, 36 MB).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define FROM 0x9c000000ull
#define END 0x9e400000ull

static int copy(int pm, unsigned long long pa, size_t bytes, const char *dir, const char *name)
{
	char path[300];
	if (pa < FROM || bytes > END - pa || (pa & 3) || (bytes & 3))
		return printf("  * %s: not in the display's memory (%#llx)\n", name, pa), 1;
	char *b = malloc(bytes);
	for (size_t at = 0; b && at < bytes;) {
		ssize_t n = pread(pm, b + at, bytes - at < 1u << 20 ? bytes - at : 1u << 20, (off_t)(pa + at));
		if (n <= 0)
			return printf("  * %s: %s\n", name, strerror(errno)), 1;
		at += (size_t)n;
	}
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE *f = b ? fopen(path, "w") : NULL;
	if (!f || fwrite(b, 1, bytes, f) != bytes)
		return printf("  * %s: not written\n", path), 1;
	fclose(f);
	free(b);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	int pm = open("/dev/pmem", O_RDONLY), bad;
	if (pm < 0)
		return printf("  * /dev/pmem: %s\n", strerror(errno)), 1;
	bad = copy(pm, FROM, 1440u * 3120 * 4, dir, "phone.bgra");
	char s[512] = "";
	size_t l = sizeof(s) - 1;
	unsigned mode, w, h, pitch, on = 0;
	unsigned long long a, b;
	if (!sysctlbyname("kern.sweet_fb_dp", s, &l, NULL, 0) &&
	    sscanf(s, "mode %u w %u h %u pitch %u pa0 %llx pa1 %llx on %u", &mode, &w, &h, &pitch, &a, &b, &on) == 7 && on && pitch == w * 4) {
		char name[64];
		snprintf(name, sizeof(name), "monitor-%ux%u.bgra", w, h);
		bad |= copy(pm, a, (size_t)pitch * h, dir, name);
	}
	return bad;
}
