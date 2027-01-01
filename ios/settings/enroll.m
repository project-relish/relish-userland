/*
 * Adding a finger on Apple's own Touch ID screens (BiometricKitUI.framework, still in iOS 27), for the sensor under the screen; in Settings (prefs.m) and in
 * the Relish app (finger.m). Apple's screen asks its "device" for two operations, one after the other, and draws what they report: Apple does the same with
 * made-up presses for its own tests (BKUIDebugEnrollDevice, BKUIDebugEnrollOperation). Here the device and both operations are ours and report what
 * relish-fpd says. The sensor's program knows one run of 32 steps: the first 20 are Apple's first part, the rest its second ("Adjust Your Grip").
 * Where a class is not as expected, our own plain screen (RelishAddFinger) comes instead. MIT.
 */
#import "relish.h"
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

enum { FIRST = 20 };
#define SEND(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)

@class RelishEnroll;

@interface RelishOperation : RelishQuiet
@property (nonatomic, weak) id delegate;
@property (nonatomic, weak) RelishEnroll *owner;
@property (nonatomic) BOOL second;
@property (nonatomic) long state;		/* 1 new, 2 runs, 4 over */
@property (nonatomic) unsigned userID;
@property (nonatomic, strong) id credentialSet, identity;
@end

@interface RelishDevice : RelishQuiet
@property (nonatomic, weak) RelishEnroll *owner;
@end

@interface RelishEnroll : NSObject
@property (nonatomic, weak) UIViewController *screen;
@property (nonatomic, strong) UIViewController *nav;
@property (nonatomic, strong) RelishDevice *device;
@property (nonatomic, strong) RelishOperation *first, *then;
@property (nonatomic, copy) NSString *passcode, *hint;
@property (nonatomic, copy) void (^done)(NSString *trouble);
@property (nonatomic, strong) dispatch_queue_t line;
@property (nonatomic) int run;			/* counts the runs: words of an older one do not matter */
@property (nonatomic) BOOL asking, added, closed;
@property (nonatomic) float from;		/* the second part began with so many to go */
- (void)begin:(RelishOperation *)o;
- (void)stopped:(RelishOperation *)o;
@end

static RelishEnroll *current;			/* one at a time */

@implementation RelishOperation
- (instancetype)init { if ((self = [super init])) _state = 1; return self; }
- (BOOL)startWithError:(NSError **)e
{
	self.state = 2;
	RelishEnroll *w = self.owner;
	dispatch_async(dispatch_get_main_queue(), ^{
		if (self.state == 2)
			SEND(void, id, long)(self.delegate, sel_registerName("operation:stateChanged:"), self, 2);
	});
	[w begin:self];
	return YES;
}
- (void)cancel
{
	if (self.state != 2)
		return;
	self.state = 4;
	[self.owner stopped:self];
	[self end:2];
}
- (void)end:(long)reason
{
	self.state = 4;
	dispatch_async(dispatch_get_main_queue(), ^{
		SEND(void, id, long)(self.delegate, sel_registerName("operation:finishedWithReason:"), self, reason);
	});
}
@end

@implementation RelishDevice
- (RelishOperation *)operation:(BOOL)second
{
	RelishOperation *o = [RelishOperation new];
	o.owner = self.owner;
	o.second = second;
	return o;
}
- (id)createEnrollOperationWithError:(NSError **)e { return self.owner.first = [self operation:NO]; }
- (id)createExtendEnrollTouchIDOperationWithError:(NSError **)e { return self.owner.then = [self operation:YES]; }
/* only counted. With a finger there already Apple leaves out the first page, whose picture is a Home button */
- (NSArray *)identitiesForUser:(unsigned)user error:(NSError **)e { return @[ @1 ]; }
- (BOOL)removeIdentity:(id)i error:(NSError **)e { return YES; }
- (void)removeIdentity:(id)i reply:(void (^)(BOOL, NSError *))reply { if (reply) reply(YES, nil); }
@end

@implementation RelishEnroll

- (void)title:(NSString *)t { SEND(void, id)(self.screen, sel_registerName("_animateHeaderTitle:"), t); }

- (void)begin:(RelishOperation *)o
{
	if (o.second)				/* the same run goes on */
		return;
	[self stopped:nil];
	const int run = ++self.run;
	self.hint = nil;
	self.added = NO;
	self.asking = YES;
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	NSString *ask = self.passcode ? [@"finger add " stringByAppendingString:self.passcode] : @"finger add";
	dispatch_async(self.line, ^{		/* one after the other: after a cancel the old one has to be over */
		NSString *why = nil;
		if (run != self.run)
			return;
		const BOOL ok = relish_ask(ask, 90, ^(NSString *s) {
			dispatch_async(dispatch_get_main_queue(), ^{ if (run == self.run) [self heard:s]; });
		}, &why) != nil;
		dispatch_async(dispatch_get_main_queue(), ^{ if (run == self.run) [self over:ok why:why]; });
	});
}

/* Apple's screen cancels: also what is over already */
- (void)stopped:(RelishOperation *)o
{
	if (!self.asking)
		return;
	self.asking = NO;
	self.run++;
	UIApplication.sharedApplication.idleTimerDisabled = NO;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ (void)relish_ask(@"finger cancel", 20, nil, NULL); });
}

- (RelishOperation *)now { return self.then.state == 2 ? self.then : self.first; }

- (void)taken
{
	id info = [objc_getClass("BiometricKitEnrollProgressInfo") new];
	if (info) {
		SEND(void, unsigned)(info, sel_registerName("setMessage:"), 2);
		SEND(void, id)(info, sel_registerName("setMessageDetails:"), @{});
		SEND(void, id, id)(self.screen, sel_registerName("enrollOperation:progressedWithTouchIDInfo:"), self.first, info);
	}
	SEND(void, id, long)(self.screen, sel_registerName("operation:stateChanged:"), self.now, 5);		/* "Lift your finger", if it stays */
}

- (void)heard:(NSString *)line
{
	NSArray<NSString *> *w = [line componentsSeparatedByString:@" "];
	UIViewController *v = self.screen;
	if (!v || w.count == 0)
		return;
	if ([w[0] isEqualToString:@"down"]) {
		self.hint = nil;
		SEND(void, id, BOOL)(v, sel_registerName("operation:presenceStateChanged:"), self.now, YES);
	} else if ([w[0] isEqualToString:@"up"]) {
		SEND(void, id, BOOL)(v, sel_registerName("operation:presenceStateChanged:"), self.now, NO);
		if (self.hint)
			[self title:self.hint];
		self.hint = nil;
	} else if ([w[0] isEqualToString:@"hint"] && w.count == 2) {
		self.hint = [w[1] isEqualToString:@"same"] ? @"Move Your Finger Slightly" : [w[1] isEqualToString:@"part"] ? @"Cover the Fingerprint" : @"Press a Little Firmer";
		if (![w[1] isEqualToString:@"same"])
			SEND(void, id, long)(v, sel_registerName("fingerprintCaptureOperation:encounteredCaptureError:"), self.now, [w[1] isEqualToString:@"part"] ? 2 : 3);
	} else if ([w[0] isEqualToString:@"anew"]) {
		if (self.then.state == 2)
			self.from = 32;
		else
			SEND(void, id, long)(v, sel_registerName("enrollOperation:percentCompleted:"), self.first, 0);
		[self title:@"Let’s Start Again"];
	} else if ([w[0] isEqualToString:@"left"] && w.count == 3) {
		const float left = w[1].floatValue, all = MAX(w[2].floatValue, FIRST + 1);
		if (left >= all)
			return;
		if (self.then.state == 2) {
			id phase = SEND(id)(v, sel_registerName("enrollmentControlller")), lines = SEND(id)(phase, sel_registerName("mesaSecondEnrollView"));
			if (left > 0) {			/* the last bit when it is really there */
				SEND(void, float, id)(phase, sel_registerName("setEnrollProgress:enrollView:"), fminf(fmaxf((self.from - left) / self.from, 0), 0.97f), lines);
				[self taken];
			}
			return;
		}
		SEND(void, id, long)(v, sel_registerName("enrollOperation:percentCompleted:"), self.first, lroundf(fminf((all - left) * 100 / FIRST, 100)));
		[self taken];
		if (all - left >= FIRST)
			[self half:fmaxf(left, 1)];
	}
}

- (void)half:(float)left
{
	if (self.first.state != 2)
		return;
	self.from = left;
	self.first.state = 4;
	SEND(void, id, id)(self.screen, sel_registerName("enrollOperation:finishedWithIdentity:"), self.first, nil);
	[self.first end:1];
}

/* Apple's screen counts the second part itself and ends it when it is full */
- (void)full:(int)tries
{
	UIViewController *v = self.screen;
	if (!v || self.then.state != 2)
		return;
	if (!SEND(BOOL)(v, sel_registerName("isEnrollmentViewVisible")))
		SEND(void)(v, sel_registerName("_stopTutorialTransitionToEnrollView"));
	for (int i = 0; i < 100 && self.then.state == 2 && SEND(BOOL)(v, sel_registerName("isEnrollmentViewVisible")); i++)
		SEND(void, id, BOOL)(v, sel_registerName("extendEnroll:hasUpdated:"), self.then, YES);
	if (self.then.state != 2)
		return;
	if (tries > 0)
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * (int64_t)NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self full:tries - 1]; });
	else {
		relish_note(@"Apple's screen did not end by itself");
		[self close:nil];
	}
}

- (void)over:(BOOL)ok why:(NSString *)why
{
	self.asking = NO;
	UIApplication.sharedApplication.idleTimerDisabled = NO;
	if (ok) {
		self.added = YES;
		[self half:1];
		[self full:20];
		return;
	}
	relish_note([@"not added: " stringByAppendingString:why ?: @"?"]);
	RelishOperation *o = self.now;
	if (o.state != 2)
		return;
	if (o.second)
		[o end:2];
	else {
		o.state = 4;
		SEND(void, id, long)(self.screen, sel_registerName("enrollOperation:failedWithReason:"), o, 1);
	}
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"No Finger Added" message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	if (!self.nav.presentedViewController)
		[self.nav presentViewController:a animated:YES completion:nil];
}

/* to the delegate of Apple's screen. 4: its last button, or given up */
- (void)enrollResult:(int)result bkIdentity:(id)identity
{
	relish_note([NSString stringWithFormat:@"Apple's screen says %d", result]);
	if (result == 4)
		[self close:self.added ? nil : @""];
}

- (void)cancel { [self close:self.added ? nil : @""]; }

- (void)close:(NSString *)trouble
{
	if (self.closed)
		return;
	self.closed = YES;
	[self stopped:nil];
	[self.nav dismissViewControllerAnimated:YES completion:^{
		if (self.done)
			self.done(trouble);
		self.done = nil;
		self.passcode = nil;
		if (current == self)
			current = nil;
	}];
}

@end

/* ---- Apple's words and pictures ---- */
static NSBundle *theirs;
static NSString *(*words_orig)(id, SEL, NSString *, NSString *, NSString *);

/* this phone has no Home button; the words come from the framework's own table */
static NSString *
words(id self, SEL s, NSString *key, NSString *value, NSString *table)
{
	NSString *t = words_orig(self, s, key, value, table);
	if (self != theirs || !current || ![t isKindOfClass:NSString.class])
		return t;
	for (NSString *name in @[ @"Home button", @"Home Button", @"home button" ])
		t = [t stringByReplacingOccurrencesOfString:name withString:@"fingerprint"];
	return t;
}

static UIImage *
picture(id self, SEL s)
{
	UIImageSymbolConfiguration *c = [UIImageSymbolConfiguration configurationWithPointSize:120 weight:UIImageSymbolWeightThin];
	return [[UIImage systemImageNamed:@"touchid" withConfiguration:c] imageWithTintColor:UIColor.systemPinkColor renderingMode:UIImageRenderingModeAlwaysOriginal];
}

static void nothing(id self, SEL s) { }		/* Apple's moving Home button over that picture */

static BOOL
ready(void)
{
	static int is = -1;
	if (is >= 0)
		return is;
	is = 0;
	(void)dlopen("/System/Library/PrivateFrameworks/BiometricKitUI.framework/BiometricKitUI", RTLD_LAZY);
	Class e = objc_getClass("BKUIFingerprintEnrollViewController"), t = objc_getClass("BKUIFingerPrintEnrollTutorialViewController"), p = objc_getClass("BKUIFingerPrintEnrollmentPhaseViewController");
	static const char *const need[] = { "setBkDevice:", "setDelegate:", "enrollmentControlller", "_animateHeaderTitle:", "operation:stateChanged:", "operation:finishedWithReason:",
		"operation:presenceStateChanged:", "enrollOperation:percentCompleted:", "enrollOperation:finishedWithIdentity:", "enrollOperation:failedWithReason:",
		"enrollOperation:progressedWithTouchIDInfo:", "fingerprintCaptureOperation:encounteredCaptureError:", "extendEnroll:hasUpdated:", "isEnrollmentViewVisible",
		"_stopTutorialTransitionToEnrollView" };
	for (size_t i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
		if (!e || !class_getInstanceMethod(e, sel_registerName(need[i]))) {
			relish_note([NSString stringWithFormat:@"Apple's screen has no %s: ours instead", need[i]]);
			return NO;
		}
	}
	Method image = class_getInstanceMethod(t, sel_registerName("tutorialImage")), moving = class_getInstanceMethod(t, sel_registerName("_setupTouchIDAnimation")),
	    w = class_getInstanceMethod(NSBundle.class, @selector(localizedStringForKey:value:table:));
	if (!image || !moving || !w || !class_getInstanceMethod(p, sel_registerName("mesaSecondEnrollView")) || !class_getInstanceMethod(p, sel_registerName("setEnrollProgress:enrollView:"))) {
		relish_note(@"Apple's pages are not as expected: ours instead");
		return NO;
	}
	theirs = [NSBundle bundleForClass:e];
	words_orig = (NSString *(*)(id, SEL, NSString *, NSString *, NSString *))method_getImplementation(w);
	(void)method_setImplementation(w, (IMP)words);
	(void)method_setImplementation(image, (IMP)picture);
	(void)method_setImplementation(moving, (IMP)nothing);
	return is = 1;
}

/* where Apple's pictures and the glass bubble are, for the log */
static void
where(UIView *v, int depth, NSMutableString *s)
{
	if (depth > 7 || v.hidden || s.length > 1500)
		return;
	NSString *n = NSStringFromClass(v.class);
	if ([n hasPrefix:@"BKUI"] || [v isKindOfClass:UILabel.class] || [v isKindOfClass:UIButton.class])
		[s appendFormat:@" %@%@", n, NSStringFromCGRect([v convertRect:v.bounds toView:nil])];
	for (UIView *k in v.subviews)
		where(k, depth + 1, s);
}

void
relish_add_finger(UIViewController *page, NSString *passcode, void (^done)(NSString *trouble))
{
	@try {
		if (!current && ready()) {
			UIViewController *v = [[objc_getClass("BKUIFingerprintEnrollViewController") alloc] initWithNibName:nil bundle:nil];
			RelishEnroll *w = [RelishEnroll new];
			w.line = dispatch_queue_create("org.relish.enroll", DISPATCH_QUEUE_SERIAL);
			w.passcode = passcode;
			w.done = done;
			w.device = [RelishDevice new];
			w.device.owner = w;
			w.screen = v;
			current = w;
			UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:v];
			n.modalPresentationStyle = UIModalPresentationFullScreen;
			w.nav = n;
			SEND(void, id)(v, sel_registerName("setDelegate:"), w);
			[v loadViewIfNeeded];
			SEND(void, id)(v, sel_registerName("setBkDevice:"), w.device);		/* it looked for Apple's sensor and found none */
			v.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemCancel target:w action:@selector(cancel)];
			[page presentViewController:n animated:YES completion:^{
				NSMutableString *s = [NSMutableString string];
				where(v.view, 0, s);
				relish_note([NSString stringWithFormat:@"screen %@:%@", NSStringFromCGRect(v.view.bounds), s]);
			}];
			return;
		}
	} @catch (NSException *e) {
		relish_note([NSString stringWithFormat:@"Apple's screen: %@: ours instead", e]);
		current = nil;
	}
	RelishAddFinger *v = [RelishAddFinger new];
	v.passcode = passcode;
	v.modalPresentationStyle = UIModalPresentationFullScreen;
	v.done = done;
	[page presentViewController:v animated:YES completion:nil];
}
