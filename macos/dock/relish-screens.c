/*
 * relish-screens list | join | phone on|off | monitor on|off     (macOS, in the session of the user who is logged in; relish-dockd runs "join")
 * The phone's screen and the dock's monitor are two displays, arranged, mirrored and sized in System Settings > Displays as on any Mac.
 *   join      a display that macOS keeps out of the desktop is put into it (exit 0: the monitor is in, 2: not yet)
 *   phone, monitor    switch one of them off or on in macOS: System Settings has no switch for that (a MacBook does it with its lid). Never the last one.
 * SLSConfigureDisplayEnabled and SLSConfigureDisplayIndependentOutput are private, but they are what there is (display tools for Macs use the first).
 */
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAXD 16
typedef CGError (*configure)(CGDisplayConfigRef, CGDirectDisplayID, uint32_t);

static void *sky(const char *name)
{
	static void *h;
	if (!h)
		h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
	return h ? dlsym(h, name) : NULL;
}

static CGError change(const char *what, CGDirectDisplayID id, uint32_t v, CGConfigureOption how)
{
	configure set = (configure)sky(what);
	CGDisplayConfigRef c = NULL;
	if (!set)
		return kCGErrorNotImplemented;
	CGError e = CGBeginDisplayConfiguration(&c);
	if (e)
		return e;
	if ((e = set(c, id, v)) != 0)
		CGCancelDisplayConfiguration(c);
	else
		e = CGCompleteDisplayConfiguration(c, how);
	return e;
}

static CGDirectDisplayID on[MAXD];
static uint32_t n_on;
static bool is_on(CGDirectDisplayID id)
{
	for (uint32_t i = 0; i < n_on; i++)
		if (on[i] == id)
			return true;
	return false;
}

/* a real monitor, not the stand-in macOS makes when it has no display at all */
static bool monitor(CGDirectDisplayID id)
{
	return !CGDisplayIsBuiltin(id) && CGDisplayVendorNumber(id) != 0;
}

/* a display that is off is in no list: its number is kept, the phone's and the monitor's */
static const char *saved(bool phone)
{
	return phone ? "/tmp/relish-panel-display" : "/tmp/relish-monitor-display";
}

/* relish122: "independent" displays, a television or projector macOS wants to ask about first, and any it remembers as one, are in no list of
 * CoreGraphics'. SkyLight's own list has them; the numbers macOS gives out first are tried too */
static void join(void)
{
	CGError (*all)(uint32_t, CGDirectDisplayID *, uint32_t *) = (CGError (*)(uint32_t, CGDirectDisplayID *, uint32_t *))sky("SLSGetDisplayList");
	CGDirectDisplayID id[MAXD + 4];
	uint32_t n = 0;
	if (!all || all(MAXD, id, &n))
		n = 0;
	printf("displays SkyLight has:");
	for (uint32_t i = 0; i < n; i++)
		printf(" %u%s", id[i], is_on(id[i]) ? "" : " (not in the desktop)");
	printf("\n");
	for (CGDirectDisplayID more = 2; more <= 5; more++) {
		bool there = false;
		for (uint32_t i = 0; i < n; i++)
			there |= id[i] == more;
		if (!there)
			id[n++] = more;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (!id[i] || is_on(id[i]) || CGDisplayIsBuiltin(id[i]))
			continue;
		CGError e = change("SLSConfigureDisplayIndependentOutput", id[i], 0, kCGConfigurePermanently);
		if (e != kCGErrorIllegalArgument)		/* that: no such display */
			printf("display %u: into the desktop: %d\n", id[i], e);
	}
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "list", *to = argc > 2 ? argv[2] : "";
	CGError e = CGGetOnlineDisplayList(MAXD, on, &n_on);
	if (e) {
		printf("relish-screens: no displays (%d)\n", e);
		return 1;
	}
	CGDirectDisplayID phone = 0, ext = 0;
	for (uint32_t i = 0; i < n_on; i++) {
		if (CGDisplayIsBuiltin(on[i]))
			phone = on[i];
		else if (monitor(on[i]))
			ext = on[i];
	}
	if (!strcmp(what, "list")) {
		for (uint32_t i = 0; i < n_on; i++) {
			const CGRect r = CGDisplayBounds(on[i]);
			printf("display %u: %s%s%s, %zux%zu at %.0f,%.0f, vendor %u product %u\n", on[i], on[i] == phone ? "the phone's" : "external",
			    CGDisplayIsMain(on[i]) ? ", main" : "", CGDisplayIsInMirrorSet(on[i]) ? ", mirrored" : "", CGDisplayPixelsWide(on[i]),
			    CGDisplayPixelsHigh(on[i]), r.origin.x, r.origin.y, CGDisplayVendorNumber(on[i]), CGDisplayModelNumber(on[i]));
		}
		return 0;
	}
	if (!strcmp(what, "join")) {
		if (ext)
			return 0;
		join();
		return 2;			/* looked at again in a second */
	}
	const bool p = !strcmp(what, "phone"), off = !strcmp(to, "off");
	if ((!p && strcmp(what, "monitor")) || (!off && strcmp(to, "on"))) {
		printf("relish-screens list | join | phone on|off | monitor on|off\n");
		return 1;
	}
	CGDirectDisplayID id = p ? phone : ext;
	if (off) {
		if (!id)
			return 0;
		if (!(p ? ext : phone)) {
			printf("relish-screens: the only display stays on\n");
			return 1;
		}
		FILE *f = fopen(saved(p), "w");
		if (f) {
			fprintf(f, "%u\n", id);
			fclose(f);
		}
		e = change("SLSConfigureDisplayEnabled", id, 0, kCGConfigureForSession);
	} else {
		if (!id) {
			FILE *f = fopen(saved(p), "r");
			if (!f || fscanf(f, "%u", &id) != 1)
				id = p ? 1 : 2;
			if (f)
				fclose(f);
			e = change("SLSConfigureDisplayEnabled", id, 1, kCGConfigureForSession);
		}
		if (!e)
			unlink(saved(p));
	}
	if (e)
		printf("relish-screens %s %s: display %u: error %d\n", what, to, id, e);
	return e ? 1 : 0;
}
