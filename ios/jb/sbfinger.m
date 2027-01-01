/*
 * The fingerprint sensor's part in SpringBoard; built into sbkeep.dylib (sbkeep-install.sh). relish-fpd (ios/fp/serve.c) has the sensor.
 *   - It says when a finger is wanted: the phone locked, the display on, the lock screen's main page in front, no passcode keypad (the ring would lie
 *     on its keys), not the camera. That is the state of the notification org.relish.fp.want. Looked at every 150 ms, but only while the phone is locked
 *     with the display on; what starts it: lock, display on or off.
 *   - On org.relish.fp.match the kernel has unlocked the passcode store already. Then SpringBoard does what it does for Touch ID:
 *     -[SBLockScreenManager _attemptUnlockWithPasscode:mesa:finishUIUnlock:] (iOS 27.2, 27.3.1: a "biometric" request is good if the store is unlocked:
 *     -[SBFUserAuthenticationController _evaluateBiometricAttempt:]). So the notification alone opens nothing.
 * Nothing happens without /var/local/bin/relish-fpd (not /var/local/fp: that folder is root's alone, and SpringBoard runs as mobile). Off without reinstalling: touch /var/local/sbfinger.off and respring. MIT, as userland/.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int want_token, wanted = -1;
static dispatch_source_t timer;
static Class manager_class;
static SEL shared_sel, locked_sel, keypad_sel, sheet_sel, page_sel, attempt_sel, authenticated_sel;
static Ivar auth_ivar;

static void
note(const char *what)
{
	const int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		char line[200];
		const int n = snprintf(line, sizeof(line), "SBK[%d]: finger: %s\n", getpid(), what);
		(void)write(fd, line, n > 0 && n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
		close(fd);
	}
}

static BOOL yes(id o, SEL s) { return o != nil && ((BOOL (*)(id, SEL))objc_msgSend)(o, s); }
static id manager(void) { return ((id (*)(id, SEL))objc_msgSend)((id)manager_class, shared_sel); }

static BOOL
display_on(void)
{
	int off = 0;
	size_t n = sizeof(off);
	return sysctlbyname("kern.sweet_display_off", &off, &n, NULL, 0) != 0 || off == 0;
}

static BOOL
authenticated(id m)
{
	id c = m ? object_getIvar(m, auth_ivar) : nil;
	return [c respondsToSelector:authenticated_sel] && yes(c, authenticated_sel);
}

static void
say_wanted(int w)
{
	if (w == wanted)
		return;
	wanted = w;
	(void)notify_set_state(want_token, (uint64_t)w);
	(void)notify_post("org.relish.fp.want");
}

static void
look(void)
{
	id m = manager();
	const BOOL waits = m && display_on() && yes(m, locked_sel);
	if (!waits) {
		say_wanted(0);
		if (timer) {
			dispatch_source_cancel(timer);
			timer = nil;
		}
		return;
	}
	id sheet = ((id (*)(id, SEL))objc_msgSend)(m, sheet_sel);
	say_wanted(!yes(m, keypad_sel) && [sheet respondsToSelector:page_sel] && yes(sheet, page_sel) && !authenticated(m));
	if (!timer) {
		timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), 150 * NSEC_PER_MSEC, 40 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(timer, ^{ look(); });
		dispatch_resume(timer);
	}
}

/* the store's new state comes to SpringBoard by a way of its own, a moment before or after */
static void
open_up(int left)
{
	id m = manager();
	if (!m || !yes(m, locked_sel))
		return;
	if (authenticated(m)) {
		const BOOL r = ((BOOL (*)(id, SEL, id, BOOL, BOOL))objc_msgSend)(m, attempt_sel, nil, YES, YES);
		note(r ? "unlocked" : "SpringBoard did not take it");
		return;
	}
	if (left <= 0) {
		note("the passcode store is still locked for SpringBoard");
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ open_up(left - 1); });
}

static BOOL
has(Class c, SEL s, const char *ret, unsigned args)
{
	Method m = c ? class_getInstanceMethod(c, s) : NULL;
	char t[16] = { 0 };
	if (m)
		method_getReturnType(m, t, sizeof(t));
	if (m && t[0] && strchr(ret, t[0]) && method_getNumberOfArguments(m) == args)
		return YES;
	note([[NSString stringWithFormat:@"%s is not as expected (%s): off", sel_getName(s), m ? method_getTypeEncoding(m) : "missing"] UTF8String]);
	return NO;
}

static void
begin(void)
{
	static const char *const when[] = { "com.apple.springboard.lockstate", "com.apple.iokit.hid.displayStatus", "org.relish.fp.look" };
	int t;
	manager_class = objc_getClass("SBLockScreenManager");
	shared_sel = sel_registerName("sharedInstanceIfExists");
	locked_sel = sel_registerName("isUILocked");
	keypad_sel = sel_registerName("isPasscodeEntryVisible");
	sheet_sel = sel_registerName("coverSheetViewController");
	page_sel = sel_registerName("isMainPageVisible");
	authenticated_sel = sel_registerName("isAuthenticated");
	attempt_sel = sel_registerName("_attemptUnlockWithPasscode:mesa:finishUIUnlock:");
	auth_ivar = manager_class ? class_getInstanceVariable(manager_class, "_userAuthController") : NULL;
	if (!auth_ivar || !class_getClassMethod(manager_class, shared_sel)) {
		note("SBLockScreenManager is not as expected: off");
		return;
	}
	if (!has(manager_class, locked_sel, "Bc", 2) || !has(manager_class, keypad_sel, "Bc", 2) || !has(manager_class, sheet_sel, "@", 2) ||
	    !has(manager_class, attempt_sel, "Bc", 5))
		return;
	if (notify_register_check("org.relish.fp.want", &want_token) != NOTIFY_STATUS_OK)
		return;
	for (size_t i = 0; i < sizeof(when) / sizeof(when[0]); i++)
		(void)notify_register_dispatch(when[i], &t, dispatch_get_main_queue(), ^(int token) { wanted = -1; look(); });
	(void)notify_register_dispatch("org.relish.fp.match", &t, dispatch_get_main_queue(), ^(int token) { open_up(60); });
	look();
	note("the lock screen asks for one");
}

/*
 * Apple's own biometric services (com.apple.biometrickitd, com.apple.pearld) do not run here. -[BiometricKitXPCClient connect] asks with a synchronous
 * message, which is never answered, and holds the client's lock; SpringBoard's main thread then waits for that lock when the display goes off (both
 * freezes of 2027-01-01). Each caller of -initializeConnection takes anything but 0 as "no connection" and goes on.
 */
static int no_service(id self, SEL s) { return (int)0xe00002c0; }	/* kIOReturnNoDevice */

static void
no_waiting(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_LAZY);
	Method m = class_getInstanceMethod(objc_getClass("BiometricKitXPCClient"), sel_registerName("initializeConnection"));
	char t[8] = { 0 };
	if (m)
		method_getReturnType(m, t, sizeof(t));
	if (t[0] != 'i' && t[0] != 'I')
		return note("BiometricKitXPCClient is not as expected: not changed");
	(void)method_setImplementation(m, (IMP)no_service);
	note("nobody waits for Apple's biometric services");
}

__attribute__((constructor)) static void
sbfinger_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0)
		return;
	no_waiting();
	if (access("/var/local/bin/relish-fpd", F_OK) != 0 || access("/var/local/sbfinger.off", F_OK) == 0)
		return;
	dispatch_async(dispatch_get_main_queue(), ^{ begin(); });	/* SpringBoard's classes are there, its lock screen soon */
}
