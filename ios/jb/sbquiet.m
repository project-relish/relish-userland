/*
 * sbquiet.dylib (2026-11-27): no notification permission prompt, for any app. Loaded into SpringBoard (an
 * LC_LOAD_DYLIB in its executable: tools/sbquiet-install.sh).
 *
 * SpringBoard keeps no notification settings for apps on this port ("Do not register notification settings for an app
 * that is using a custom data provider" ... "Authorization granted: 0"), so each request showed the prompt again
 * (YouTube about 30 times a launch, system apps too). Every request goes through
 * -[UNSNotificationAuthorizationService _queue_requestAuthorizationWithOptions:forNotificationSourceDescription:
 * withExpirationDate:completionHandler:] (UserNotificationsServer), which already has its own way out without a prompt:
 * options bit 16 ("[%@] Suppress user authorization prompt for disabled request": the request is answered as denied
 * and the app's completion handler is called by the server itself, iOS 27.2). The replacement sets that bit and calls
 * the original method; nothing else changes. Read off research/ios27.2's UserNotificationsServer (outputs/uns-request.s).
 * A line goes to /var/local/gl.log when that file exists. MIT, as userland/.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SUPPRESS_PROMPT_OPTION (1ul << 16)

typedef void (*request_imp)(id, SEL, NSUInteger, id, id, id);
static request_imp original;

static void
note(const char *text)
{
	int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		char line[256];
		int n = snprintf(line, sizeof(line), "SBQ[%d %s]: %s\n", getpid(), getprogname(), text);
		write(fd, line, n > 0 && n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
		close(fd);
	}
}

static void
quiet_request(id self, SEL selector, NSUInteger options, id source, id expiration, id completion)
{
	original(self, selector, options | SUPPRESS_PROMPT_OPTION, source, expiration, completion);
}

static void
install(void)
{
	static const char *const name =
	    "_queue_requestAuthorizationWithOptions:forNotificationSourceDescription:withExpirationDate:completionHandler:";
	Class cls = objc_getClass("UNSNotificationAuthorizationService");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	if (m == NULL) {
		note("UNSNotificationAuthorizationService request method not found: nothing changed");
		return;
	}
	original = (request_imp)method_setImplementation(m, (IMP)quiet_request);
	note("notification permission prompts suppressed (requests answered as denied)");
}

__attribute__((constructor)) static void
sbquiet_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	dlopen("/System/Library/PrivateFrameworks/UserNotificationsServer.framework/UserNotificationsServer", RTLD_LAZY);
	install();
}
