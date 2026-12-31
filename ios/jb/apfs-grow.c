/*
 * apfs-grow: iOS's root container takes all the room of the disk it lies on, while it is in use. For a root file that was made larger from Android
 * (ProjectRelish scripts/ios/root-grow.sh).
 *   apfs-grow           what there is, nothing changes
 *   apfs-grow --grow    grow
 * It asks Apple's APFS.framework, as diskutil does on a Mac: APFSContainerResizeEx(CONTAINER, BYTES, &BYTES_NOW); BYTES 0 means the whole disk
 * (AppleAPFSUserClient's containerResize reads the disk's size then). APFS never shrinks here: with nothing to gain the tool stops before asking. MIT.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define GB(x) ((double)(x) / (1 << 30))

int main(int argc, char **argv)
{
	struct statfs s;
	if (statfs("/", &s) != 0 || strcmp(s.f_fstypename, "apfs") != 0) {
		fprintf(stderr, "apfs-grow: the root is %s, not APFS\n", s.f_fstypename);
		return 1;
	}
	char c[64];                                     /* /dev/disk1s1 -> disk1 */
	const char *d = strrchr(s.f_mntfromname, '/');
	snprintf(c, sizeof(c), "%s", d ? d + 1 : s.f_mntfromname);
	char *v = strncmp(c, "disk", 4) == 0 ? strchr(c + 4, 's') : NULL;
	if (v == NULL) {
		fprintf(stderr, "apfs-grow: do not know the container of %s\n", s.f_mntfromname);
		return 1;
	}
	*v = 0;
	uint64_t now = (uint64_t)s.f_blocks * s.f_bsize, file = 0;
	size_t n = sizeof(file);
	if (sysctlbyname("kern.sweet_root_bytes", &file, &n, NULL, 0) != 0)
		file = 0;
	printf("%s on %s: %.2f GiB, %.2f free\n", s.f_mntfromname, c, GB(now), GB((uint64_t)s.f_bavail * s.f_bsize));
	if (file)
		printf("the disk under it: %.2f GiB\n", GB(file));
	if (argc < 2 || strcmp(argv[1], "--grow") != 0)
		return 0;
	if (file == 0) {
		fprintf(stderr, "apfs-grow: this kernel does not say how large the disk is (needs relish132): nothing done\n");
		return 1;
	}
	if (file < now + (64ull << 20)) {
		printf("nothing to gain: is the boot image built with the new map?\n");
		return 1;
	}
	void *h = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS", RTLD_NOW);
	int (*resize)(const char *, uint64_t, uint64_t *) = h ? (int (*)(const char *, uint64_t, uint64_t *))dlsym(h, "APFSContainerResizeEx") : NULL;
	if (resize == NULL) {
		fprintf(stderr, "apfs-grow: %s\n", dlerror());
		return 1;
	}
	sync();
	uint64_t got = 0;
	int e = resize(c, 0, &got);
	sync();
	printf("APFSContainerResizeEx(%s, 0) -> %#x (%llu)\n", c, (unsigned)e, (unsigned long long)got);
	if (statfs("/", &s) == 0)
		printf("now: %.2f GiB, %.2f free\n", GB((uint64_t)s.f_blocks * s.f_bsize), GB((uint64_t)s.f_bavail * s.f_bsize));
	return e != 0;
}
