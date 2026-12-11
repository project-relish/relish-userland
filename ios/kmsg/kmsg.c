/*
 * kmsg: the kernel's message buffer, as dmesg (there is no dmesg on the iOS root). Root only.
 *   kmsg [-f] [TEXT]   lines containing TEXT (all without); -f keeps printing new ones every second.
 * Example, the display's frame rate: kmsg -f "SWEET FB: 5s:"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/sysctl.h>

int proc_kmsgbuf(void *buffer, uint32_t buffersize);

static char *read_buf(size_t *len)
{
	int size = 0;
	size_t sl = sizeof(size);
	if (sysctlbyname("kern.msgbuf", &size, &sl, NULL, 0) != 0 || size <= 0)
		size = 128 * 1024;
	char *b = malloc((size_t)size + 1);
	if (!b)
		return NULL;
	int n = proc_kmsgbuf(b, (uint32_t)size);
	if (n <= 0) {
		free(b);
		return NULL;
	}
	b[n] = 0;
	*len = (size_t)n;
	return b;
}

/* "[  253.295120]: ..." -> 253.295120 s; lines without one go by -1 (printed once, in the first read only) */
static double stamp(const char *line)
{
	const char *p = line;
	if (*p != '[')
		return -1;
	return strtod(p + 1, NULL);
}

int main(int argc, char **argv)
{
	int follow = 0, first = 1;
	const char *want = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-f"))
			follow = 1;
		else
			want = argv[i];
	}
	/* The buffer comes back as the kernel's ring, so a line seen before can come again: only lines newer than the newest
	 * printed one (by their uptime stamp) are new. */
	double newest = -1;
	for (;;) {
		size_t len = 0;
		char *b = read_buf(&len);
		if (!b) {
			fprintf(stderr, "kmsg: cannot read the kernel message buffer (root?)\n");
			return 1;
		}
		double top = newest;
		char *line = b, *nl;
		while ((nl = strchr(line, '\n'))) {
			*nl = 0;
			double t = stamp(line);
			if (*line && (first ? 1 : t > newest)) {
				if (!want || strstr(line, want))
					printf("%s\n", line);
			}
			if (t > top)
				top = t;
			line = nl + 1;
		}
		newest = top;
		first = 0;
		fflush(stdout);
		free(b);
		if (!follow)
			return 0;
		sleep(1);
	}
}
