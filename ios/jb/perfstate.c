/*
 * perfstate: reads or sets powerlogd's "perfManagementState" (com.apple.powerlogd.plist in its system group
 * container), which Settings' Battery Health page reads before it shows anything (BatteryUsageUI
 * getManagementStateWithSync: notify com.apple.thermalmonitor.ageAwareMitigationState, else this preference;
 * 1..3 valid, anything else "Unknown current state" -> battery data "unavailable" -> endless spinner).
 * PerfPowerServices, which keeps it on an iPhone, is not part of this root. 1 = normal peak performance: this port
 * never throttles for battery age. 2026-11-27. MIT, as userland/.
 *   perfstate            print the current value in the file
 *   perfstate N          set it (1 normal; 2, 3: Apple's mitigation states), then restart cfprefsd yourself
 *                        (killall cfprefsd) so readers see it; exit 3 = already N, nothing written
 * Edits the plist file directly (cfprefsd does not accept this container's writes from a tool); keeps the owner
 * (mobile) and writes through a .new file + rename.
 * 2026-12-31: after the update to 27.3.1 there was no such file, and nothing here that would make one (on an iPhone PerfPowerServices does): with N it is
 * made now, in the container iOS keeps for systemgroup.com.apple.powerlog (looked for by its metadata, else asked for: perfstate-ents.plist).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GROUPS "/private/var/containers/Shared/SystemGroup/"
#define GROUP "systemgroup.com.apple.powerlog"
#define FILE_IN "/Library/Preferences/com.apple.powerlogd.plist"

static CFPropertyListRef
plist(const char *path)
{
	static char buf[1 << 16];
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	const size_t n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	CFDataRef d = CFDataCreate(NULL, (const UInt8 *)buf, (CFIndex)n);
	CFPropertyListRef p = CFPropertyListCreateWithData(NULL, d, kCFPropertyListImmutable, NULL, NULL);
	CFRelease(d);
	return p;
}

/* the group's container: by the name of its folder, by its metadata, or from the container service (which makes it) */
static int
container(char *out, size_t size)
{
	struct stat st;
	snprintf(out, size, GROUPS GROUP);
	if (stat(out, &st) == 0)
		return 0;
	glob_t g;
	if (glob(GROUPS "*/.com.apple.mobile_container_manager.metadata.plist", 0, NULL, &g) == 0)
		for (size_t i = 0; i < g.gl_pathc; i++) {
			CFDictionaryRef m = plist(g.gl_pathv[i]);
			if (!m || CFGetTypeID(m) != CFDictionaryGetTypeID())
				continue;
			CFTypeRef id = CFDictionaryGetValue(m, CFSTR("MCMMetadataIdentifier"));
			if (id && CFEqual(id, CFSTR(GROUP))) {
				snprintf(out, size, "%.*s", (int)(strrchr(g.gl_pathv[i], '/') - g.gl_pathv[i]), g.gl_pathv[i]);
				return 0;
			}
		}
	const char *(*ask)(const char *, void *, uint64_t *) = dlsym(RTLD_DEFAULT, "container_system_group_path_for_identifier");
	uint64_t e = 0;
	const char *p = ask ? ask(NULL, (void *)GROUP, &e) : NULL;
	if (!p) {
		fprintf(stderr, "perfstate: no container for " GROUP " (%s %llu)\n", ask ? "error" : "no such call", (unsigned long long)e);
		return 1;
	}
	snprintf(out, size, "%s", p);
	return 0;
}

/* a new, empty file there, as iOS has it; 0 done */
static int
make(char *path, size_t size)
{
	char dir[1024], sub[1100];
	struct stat st;
	if (container(dir, sizeof(dir)) || stat(dir, &st))
		return 1;
	static const char *const parts[] = { "/Library", "/Library/Preferences" };
	for (int i = 0; i < 2; i++) {
		struct stat s;
		snprintf(sub, sizeof(sub), "%s%s", dir, parts[i]);
		if (stat(sub, &s) && (mkdir(sub, 0755) || chown(sub, st.st_uid, st.st_gid))) {
			perror(sub);
			return 1;
		}
	}
	(void)stat(sub, &st);
	snprintf(path, size, "%s" FILE_IN, dir);
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDataRef d = CFPropertyListCreateData(NULL, none, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	FILE *f = fopen(path, "wx");
	if (!f || !d || fwrite(CFDataGetBytePtr(d), 1, (size_t)CFDataGetLength(d), f) != (size_t)CFDataGetLength(d)) {
		perror(path);
		return 1;
	}
	fclose(f);
	if (chown(path, st.st_uid, st.st_gid) || chmod(path, 0644))
		perror(path);
	printf("perfstate: made %s\n", path);
	return 0;
}

int
main(int argc, char **argv)
{
	glob_t g;
	static char made[1200];
	const char *path = made;
	if (glob("/private/var/containers/Shared/SystemGroup/*" FILE_IN, 0, NULL, &g) || g.gl_pathc == 0) {
		if (argc < 2) {
			fprintf(stderr, "perfstate: no com.apple.powerlogd.plist in a system group container\n");
			return 1;
		}
		if (make(made, sizeof(made)))
			return 1;
	} else {
		path = g.gl_pathv[0];
		if (g.gl_pathc > 1)
			fprintf(stderr, "perfstate: %zu files, using %s\n", g.gl_pathc, path);
	}
	struct stat st;
	if (stat(path, &st)) {
		perror(path);
		return 1;
	}
	FILE *f = fopen(path, "rb");
	if (!f) {
		perror(path);
		return 1;
	}
	char *buf = malloc((size_t)st.st_size + 1);
	size_t n = fread(buf, 1, (size_t)st.st_size, f);
	fclose(f);
	CFDataRef data = CFDataCreate(NULL, (const UInt8 *)buf, (CFIndex)n);
	CFPropertyListRef pl = CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainers, NULL, NULL);
	if (!pl || CFGetTypeID(pl) != CFDictionaryGetTypeID()) {
		fprintf(stderr, "perfstate: %s is not a dictionary plist\n", path);
		return 1;
	}
	CFMutableDictionaryRef d = (CFMutableDictionaryRef)pl;
	CFStringRef key = CFSTR("perfManagementState");
	int v = -1;
	CFTypeRef cur = CFDictionaryGetValue(d, key);
	if (cur && CFGetTypeID(cur) == CFNumberGetTypeID())
		CFNumberGetValue(cur, kCFNumberIntType, &v);
	printf("perfManagementState = %d in %s\n", v, path);
	if (argc < 2)
		return 0;
	int nv = atoi(argv[1]);
	if (nv == v) {
		printf("unchanged\n");
		return 3;                       /* nothing written: no cfprefsd restart needed */
	}
	CFNumberRef num = CFNumberCreate(NULL, kCFNumberIntType, &nv);
	CFDictionarySetValue(d, key, num);
	CFDataRef out = CFPropertyListCreateData(NULL, d, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	char tmp[1100];
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	f = fopen(tmp, "wb");
	if (!out || !f || fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), f) != (size_t)CFDataGetLength(out)) {
		fprintf(stderr, "perfstate: write failed\n");
		return 1;
	}
	fclose(f);
	if (chown(tmp, st.st_uid, st.st_gid) || chmod(tmp, st.st_mode & 07777) || rename(tmp, path)) {
		perror("perfstate: install");
		return 1;
	}
	printf("perfManagementState = %d written (restart cfprefsd: killall cfprefsd)\n", nv);
	return 0;
}
