/* shot FILE [N] [MS]: what is on the panel, N pictures MS apart, as FILE (or FILE.0, .1 ...): "width height\n", then RGB rows, half size. Read from the
 * panel's own buffer (0x9c000000; as big as kern.sweet_fb_size says, the display controller scales it; rows of 64 bytes' multiple) through /dev/pmem, reading only; with three buffers it can be a frame or two old. ProjectRelish scripts/ios/shot.sh
 * makes PNGs. (CARenderServerRenderDisplay gives an old progress picture here.) MIT. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>
int main(int argc, char **argv)
{
	const int n = argc > 2 ? atoi(argv[2]) : 1, ms = argc > 3 ? atoi(argv[3]) : 200, m = open("/dev/pmem", O_RDONLY);
	static unsigned row[1600];
	static unsigned char out[2400];
	int W = 828, H = 1792;
	char b[64] = "";
	size_t l = sizeof(b) - 1;
	if (sysctlbyname("kern.sweet_fb_size", b, &l, NULL, 0) == 0)
		sscanf(b, "%dx%d", &W, &H);
	const int stride = getenv("STRIDE") ? atoi(getenv("STRIDE")) : (W * 4 + 63) & ~63;
	if (W > 1440 || H > 3120)
		return 2;
	if (argc < 2 || m < 0)
		return perror("shot FILE [N] [MS]: /dev/pmem"), 2;
	for (int i = 0; i < n; i++) {
		char path[512];
		snprintf(path, sizeof(path), n > 1 ? "%s.%d" : "%s", argv[1], i);
		FILE *f = fopen(path, "w");
		if (!f)
			return perror(path), 1;
		fprintf(f, "%d %d\n", W / 2, H / 2);
		for (int y = 0; y < H; y += 2) {
			if (pread(m, row, (size_t)W * 4, (off_t)(0x9c000000ull + (unsigned long long)y * (unsigned)stride)) != (ssize_t)W * 4)
				return perror("pread"), 1;
			for (int x = 0; x < W / 2; x++) {
				const unsigned p = row[2 * x];
				out[3 * x] = (unsigned char)(p >> 16), out[3 * x + 1] = (unsigned char)(p >> 8), out[3 * x + 2] = (unsigned char)p;
			}
			fwrite(out, 3, (size_t)(W / 2), f);
		}
		fclose(f);
		if (i + 1 < n)
			usleep((useconds_t)ms * 1000);
	}
	return 0;
}
