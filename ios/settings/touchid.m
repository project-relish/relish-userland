/*
 * Touch ID in apps: locked notes, locked apps, passwords, whatever asks LocalAuthentication. Every such request ends in Apple's coreauthd, whose plug-in
 * MechTouchId takes the sensor from BiometricKit; in there BiometricKit's device is ours (touchdev.m). This file has that device's two operations. Built
 * into /usr/lib/relish-touchid.dylib, which coreauthd loads (ProjectRelish/scripts/ios/touchid-install.sh).
 * A match: relish-fpd (ios/fp/serve.c) shows the ring and looks; when it finds a finger it tells the kernel's credential manager itself, for the context
 * coreauthd gives here, and coreauthd then asks the kernel. So nothing that this library says opens anything.
 * Off without reinstalling: touch /var/local/touchid.off and killall coreauthd. MIT.
 */
#import "relish.h"
#include <dispatch/dispatch.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SEND(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
enum { NEW = 1, RUNS = 2, OVER = 4 };		/* BKOperation's states */

@interface RelishPresence : RelishQuiet
@property (nonatomic, weak) id delegate;
@property (nonatomic, strong) id queue;
@property (nonatomic) long state, priority;
@end

@implementation RelishPresence
- (instancetype)init { if ((self = [super init])) _state = NEW; return self; }
- (id)device { return relish_the_device(); }
- (BOOL)startWithError:(NSError **)e { self.state = RUNS; return YES; }
- (void)cancel { self.state = OVER; }
- (NSNumber *)userPresentWithError:(NSError **)e { return @NO; }	/* the sensor knows only while it looks */
@end

@interface RelishMatch : RelishPresence
@property (nonatomic, strong) NSData *credentialSet;
@property (nonatomic, strong) NSArray *selectedIdentities;
@property (nonatomic) BOOL stopOnSuccess, requireFingerOff;
@property (nonatomic) unsigned userID;
@property (nonatomic) long purpose, useCase;
@end

@implementation RelishMatch {
	int _s;
	dispatch_queue_t _line;			/* what the delegate hears, in order */
}

- (void)say:(void (^)(id delegate))what
{
	dispatch_async(_line, ^{
		id d = self.delegate;
		if (d)
			what(d);
	});
}

- (void)change:(long)state
{
	self.state = state;
	[self say:^(id d) {
		if ([d respondsToSelector:sel_registerName("operation:stateChanged:")])
			SEND(void, id, long)(d, sel_registerName("operation:stateChanged:"), self, state);
	}];
}

- (void)end:(long)reason
{
	[self say:^(id d) {
		if ([d respondsToSelector:sel_registerName("operation:finishedWithReason:")])
			SEND(void, id, long)(d, sel_registerName("operation:finishedWithReason:"), self, reason);
	}];
}

/* FINGER nil: one it does not know */
- (void)result:(NSString *)finger
{
	id r = [objc_getClass("BKMatchResultInfo") new], known = nil;
	if (finger) {
		uuid_t b;
		for (id i in [relish_the_device() valueForKey:@"identities"]) {
			uint32_t n = 0;
			[(NSUUID *)[i valueForKey:@"uuid"] getUUIDBytes:b];
			memcpy(&n, b + 12, 4);
			if (!known || n == (uint32_t)finger.longLongValue)
				known = i;
		}
		SEND(void, id)(r, sel_registerName("setIdentity:"), known);
		SEND(void, BOOL)(r, sel_registerName("setCredentialAdded:"), YES);
	}
	SEND(void, long)(r, sel_registerName("setLockoutState:"), 1);	/* none */
	[self say:^(id d) { SEND(void, id, id)(d, sel_registerName("matchOperation:matchedWithResult:"), self, r); }];
}

- (void)presence:(BOOL)on
{
	[self say:^(id d) {
		if ([d respondsToSelector:sel_registerName("operation:presenceStateChanged:")])
			SEND(void, id, BOOL)(d, sel_registerName("operation:presenceStateChanged:"), self, on);
	}];
}

/* 1: over, all is said */
- (int)line:(const char *)l
{
	if (!strcmp(l, "down") || !strcmp(l, "up"))
		[self presence:l[0] == 'd'];
	else if (!strcmp(l, "no"))
		[self result:nil];
	else if (!strncmp(l, "found ", 6))
		[self result:@(l + 6)];
	else if (!strcmp(l, "ok"))
		return 1;
	else if (!strncmp(l, "error", 5)) {
		relish_note([NSString stringWithFormat:@"no match: %s", l]);
		[self end:3];			/* it failed: then the passcode */
		return 1;
	}
	return 0;
}

- (void)run:(int)s
{
	char b[400];
	size_t n = 0;
	ssize_t r;
	int over = 0;
	while (!over && n < sizeof(b) - 1 && (r = read(s, b + n, sizeof(b) - 1 - n)) > 0) {
		char *p = b, *e;
		n += (size_t)r;
		b[n] = 0;
		while (!over && (e = strchr(p, '\n'))) {
			*e = 0;
			over = self.state == RUNS ? [self line:p] : 1;
			p = e + 1;
		}
		n -= (size_t)(p - b);
		memmove(b, p, n + 1);
	}
	@synchronized (self) {
		_s = -1;
		close(s);
	}
	if (!over && self.state == RUNS)
		[self end:3];
	if (self.state == RUNS)
		self.state = OVER;
}

- (BOOL)startWithError:(NSError **)e
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	NSData *c = self.credentialSet;
	char q[80] = "finger match ";
	_line = dispatch_queue_create("org.relish.touchid", DISPATCH_QUEUE_SERIAL);
	_s = -1;
	if ([c isKindOfClass:NSData.class] && c.length == 16) {
		for (NSUInteger i = 0; i < 16; i++)
			snprintf(q + 13 + 2 * i, 3, "%02x", ((const unsigned char *)c.bytes)[i]);
		strlcat(q, "\n", sizeof(q));
		strlcpy(a.sun_path, "/var/run/relish-settings.sock", sizeof(a.sun_path));
		_s = socket(AF_UNIX, SOCK_STREAM, 0);
		if (_s >= 0 && (connect(_s, (struct sockaddr *)&a, sizeof(a)) != 0 || write(_s, q, strlen(q)) != (ssize_t)strlen(q))) {
			close(_s);
			_s = -1;
		}
	}
	if (_s < 0) {
		relish_note([NSString stringWithFormat:@"no match begun: context of %lu bytes", (unsigned long)([c isKindOfClass:NSData.class] ? c.length : 0)]);
		if (e)
			*e = [NSError errorWithDomain:@"org.relish.finger" code:2 userInfo:@{ NSLocalizedDescriptionKey: @"The fingerprint helper does not answer." }];
		return NO;
	}
	const int one = 1, s = _s;
	(void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	[self change:RUNS];
	[NSThread detachNewThreadWithBlock:^{ [self run:s]; }];
	return YES;
}

- (void)startWithReply:(void (^)(BOOL, NSError *))r
{
	NSError *e = nil;
	const BOOL ok = [self startWithError:&e];
	if (r)
		r(ok, e);
}

- (void)cancel
{
	if (self.state != RUNS)
		return;
	[self change:OVER];
	[self end:2];
	@synchronized (self) {
		if (_s >= 0)
			(void)shutdown(_s, SHUT_RDWR);		/* relish-fpd takes the ring away */
	}
}
@end

/* the helper was not there yet (coreauthd starts early): apps would hear "no finger" until the next change */
static void
later(void)
{
	static int times;
	if (times++ > 20)
		return;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		if (relish_ask(@"finger status", 2, nil, NULL)) {
			times = 0;
			relish_fingers_changed();
			(void)notify_post("com.apple.BiometricKit.enrollmentChanged");
		} else
			later();
	});
}

__attribute__((constructor)) static void
touchid_init(void)
{
	if (strcmp(getprogname(), "coreauthd") != 0 || access("/var/local/bin/relish-fpd", F_OK) != 0 || access("/var/local/touchid.off", F_OK) == 0)
		return;
	relish_look_failed = later;
	(void)relish_touch_device();
}
