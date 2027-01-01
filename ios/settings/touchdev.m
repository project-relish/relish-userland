/*
 * The sensor under the screen as iOS's own Touch ID device. Everything in iOS that wants to know about one asks BiometricKit: +[BKDeviceManager
 * availableDevices], then +[BKDevice deviceWithDescriptor:error:] and the object that gives (27.3.1). In the program this is loaded into, both answer with the
 * device below, whose fingers are relish-fpd's. So Apple's page "Touch ID & Passcode" lists, renames and removes them as on an iPhone. What it may ask
 * beyond that is noted and answered with nothing.
 * Only programs with this in them may be told that the phone has Touch ID. Said to all of iOS (MobileGestalt's "touch-id"), SpringBoard asked Apple's service,
 * com.apple.biometrickitd, for the sensor at each wake and waited for ever, with the display off: there is no such service here (2027-01-01). For the
 * same reason the older way in, +[BiometricKit manager], is answered here too. MIT.
 */
#import "relish.h"
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <string.h>

#define SEND(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define NAMES @"org.relish.fingers"		/* finger's number -> name, in the user's preferences */
enum { TOUCH_ID = 1, MOST = 5 };

@interface RelishTouchDevice : RelishQuiet
@property (nonatomic, weak) id delegate;
@property (nonatomic, strong) id queue;
@property (nonatomic, strong) NSArray<NSString *> *fingers;
@property (nonatomic) NSTimeInterval at;
@property (nonatomic) BOOL on;			/* the switch for unlocking */
@end

static NSMutableDictionary *
names(void)
{
	return [[NSUserDefaults.standardUserDefaults persistentDomainForName:NAMES] mutableCopy] ?: [NSMutableDictionary dictionary];
}

static NSUUID *
uuid_of(NSString *finger)
{
	uuid_t u = { 'R', 'e', 'l', 'i', 's', 'h', 0x40, 0, 0x80 };
	const uint32_t n = (uint32_t)finger.longLongValue;
	memcpy(u + 12, &n, 4);
	return [[NSUUID alloc] initWithUUIDBytes:u];
}

static NSString *
finger_of(id identity)
{
	NSUUID *u = SEND(id)(identity, sel_registerName("uuid"));
	uuid_t b;
	uint32_t n = 0;
	if (![u isKindOfClass:NSUUID.class])
		return nil;
	[u getUUIDBytes:b];
	memcpy(&n, b + 12, 4);
	return [NSString stringWithFormat:@"%u", n];
}

void (*relish_look_failed)(void);		/* touchid.m: coreauthd keeps the first answer, so it must come later */

@implementation RelishTouchDevice

+ (RelishTouchDevice *)only
{
	static RelishTouchDevice *d;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ d = [RelishTouchDevice new]; });
	return d;
}

- (void)look
{
	NSMutableArray *f = [NSMutableArray array];
	NSArray<NSString *> *l = relish_ask(@"finger status", 2, nil, NULL);
	self.at = NSDate.timeIntervalSinceReferenceDate;
	if (!l) {				/* busy: what was known stays */
		if (relish_look_failed)
			relish_look_failed();
		return;
	}
	for (NSString *s in l)
		if ([s hasPrefix:@"finger="])
			[f addObject:[s substringFromIndex:7]];
	self.fingers = f;
	self.on = [l containsObject:@"on=1"];
}

- (NSArray *)identities
{
	@synchronized (self) {
		if (NSDate.timeIntervalSinceReferenceDate - self.at > 3)
			[self look];
		NSMutableArray *all = [NSMutableArray array];
		NSMutableDictionary *n = names();
		BOOL new = NO;
		for (NSString *f in self.fingers) {
			if (![n[f] isKindOfClass:NSString.class]) {	/* as iOS: the first number that is free */
				for (int i = 1; i <= MOST; i++) {
					NSString *t = [NSString stringWithFormat:@"Finger %d", i];
					BOOL taken = NO;
					for (NSString *g in self.fingers)
						taken |= [n[g] isEqual:t];
					if (!taken) {
						n[f] = t;
						new = YES;
						break;
					}
				}
			}
			id i = [objc_getClass("BKIdentity") new];
			SEND(void, id)(i, sel_registerName("setUuid:"), uuid_of(f));
			SEND(void, unsigned)(i, sel_registerName("setUserID:"), 501);
			SEND(void, long)(i, sel_registerName("setType:"), TOUCH_ID);
			SEND(void, id)(i, sel_registerName("setName:"), n[f] ?: @"Finger");
			SEND(void, id)(i, sel_registerName("setDevice:"), self);
			[all addObject:i];
		}
		if (new && !relish_look_failed)		/* coreauthd does not choose names */
			[NSUserDefaults.standardUserDefaults setPersistentDomain:n forName:NAMES];
		return all;
	}
}

- (id)descriptor { return SEND(id, long)((id)objc_getClass("BKDeviceDescriptor"), sel_registerName("deviceDescriptorForType:"), TOUCH_ID); }
- (id)dispatchQueue { return self.queue ?: dispatch_get_main_queue(); }
- (NSArray *)identitiesWithError:(NSError **)e { return self.identities; }
- (NSArray *)identitiesForUser:(unsigned)u error:(NSError **)e { return self.identities; }
- (NSArray *)identitiesForUser:(unsigned)u accessoryGroup:(id)g error:(NSError **)e { return self.identities; }
- (NSNumber *)maxIdentityCountWithError:(NSError **)e { return @(MOST); }
- (NSNumber *)freeIdentityCountForUser:(unsigned)u error:(NSError **)e { return @(MOST - (int)self.identities.count); }

/* ---- for apps (touchid.m, in coreauthd) ---- */
- (id)createMatchOperationWithError:(NSError **)e { return [objc_getClass("RelishMatch") new]; }
- (id)createPresenceDetectOperationWithError:(NSError **)e { return [objc_getClass("RelishPresence") new]; }
- (BOOL)extendedBioLockoutState:(long *)state forUser:(unsigned)u error:(NSError **)e { if (state) *state = 0; return YES; }
- (BOOL)bioLockoutState:(long *)state forUser:(unsigned)u error:(NSError **)e { if (state) *state = 1; return YES; }	/* 1: none */

- (id)identityForUUID:(NSUUID *)u error:(NSError **)e
{
	for (id i in self.identities)
		if ([SEND(id)(i, sel_registerName("uuid")) isEqual:u])
			return i;
	return nil;
}

- (id)effectiveProtectedConfigurationForUser:(unsigned)u error:(NSError **)e
{
	id c = [objc_getClass("BKUserProtectedConfiguration") new];
	(void)self.identities;			/* asks when it is long ago */
	for (NSString *s in @[ @"setUnlockEnabled:", @"setIdentificationEnabled:", @"setApplePayEnabled:" ])
		if ([c respondsToSelector:NSSelectorFromString(s)])
			SEND(void, id)(c, NSSelectorFromString(s), @([s hasPrefix:@"setUnlock"] ? self.on : ![s hasPrefix:@"setApple"]));
	return c;
}

- (id)protectedConfigurationForUser:(unsigned)u error:(NSError **)e { return [self effectiveProtectedConfigurationForUser:u error:e]; }

/* another value when a finger was added or removed: apps compare it */
- (NSData *)identitiesDatabaseHashForUser:(unsigned)u error:(NSError **)e
{
	(void)self.identities;
	NSArray *f = [self.fingers sortedArrayUsingSelector:@selector(compare:)];
	if (!f.count)
		return nil;
	NSData *d = [[@"relish " stringByAppendingString:[f componentsJoinedByString:@" "]] dataUsingEncoding:NSUTF8StringEncoding];
	unsigned char h[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(d.bytes, (CC_LONG)d.length, h);
	return [NSData dataWithBytes:h length:sizeof(h)];
}

- (NSUUID *)identitiesDatabaseUUIDForUser:(unsigned)u error:(NSError **)e
{
	NSData *h = [self identitiesDatabaseHashForUser:u error:e];
	return h ? [[NSUUID alloc] initWithUUIDBytes:h.bytes] : nil;
}

- (BOOL)updateIdentity:(id)i error:(NSError **)e
{
	NSString *f = finger_of(i), *t = SEND(id)(i, sel_registerName("name"));
	if (!f || !t.length)
		return NO;
	NSMutableDictionary *n = names();
	n[f] = t;
	[NSUserDefaults.standardUserDefaults setPersistentDomain:n forName:NAMES];
	return YES;
}

- (BOOL)removeIdentity:(id)i error:(NSError **)e
{
	NSString *f = finger_of(i), *why = nil;
	if (f && relish_ask([@"finger remove " stringByAppendingString:f], 60, nil, &why)) {
		NSMutableDictionary *n = names();
		[n removeObjectForKey:f];
		[NSUserDefaults.standardUserDefaults setPersistentDomain:n forName:NAMES];
		self.at = 0;
		return YES;
	}
	if (e)
		*e = [NSError errorWithDomain:@"org.relish.finger" code:1 userInfo:@{ NSLocalizedDescriptionKey: why ?: @"It was not removed." }];
	return NO;
}

- (void)updateIdentity:(id)i reply:(void (^)(BOOL, NSError *))r { const BOOL ok = [self updateIdentity:i error:NULL]; if (r) r(ok, nil); }
- (void)updateIdentity:(id)i async:(BOOL)a reply:(void (^)(BOOL, NSError *))r { [self updateIdentity:i reply:r]; }
- (void)removeIdentity:(id)i async:(BOOL)a reply:(void (^)(BOOL, NSError *))r { [self removeIdentity:i reply:r]; }

- (void)removeIdentity:(id)i reply:(void (^)(BOOL, NSError *))r
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSError *e = nil;
		const BOOL ok = [self removeIdentity:i error:&e];
		if (r)
			dispatch_async(dispatch_get_main_queue(), ^{ r(ok, e); });
	});
}

@end

/* the older interface */
@interface RelishTouchManager : RelishQuiet
@end
@implementation RelishTouchManager
- (BOOL)isTouchIDCapable { return YES; }
- (NSArray *)identities:(id)filter { return RelishTouchDevice.only.identities; }
- (long)getMaxIdentityCount:(id)x { return MOST; }
- (int)updateIdentity:(id)i { return [RelishTouchDevice.only updateIdentity:i error:NULL] ? 0 : 1; }
- (int)removeIdentity:(id)i { return [RelishTouchDevice.only removeIdentity:i error:NULL] ? 0 : 1; }
@end

static id
manager(id self, SEL s)
{
	static RelishTouchManager *m;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ m = [RelishTouchManager new]; });
	return m;
}

static id (*device_orig)(id, SEL, id, NSError **);

static id devices(id self, SEL s) { return @[ RelishTouchDevice.only.descriptor ]; }
static id devices_why(id self, SEL s, int *failure) { if (failure) *failure = 0; return devices(self, s); }
static BOOL there(id self, SEL s, int *failure) { if (failure) *failure = 0; return YES; }
static BOOL not_there(id self, SEL s, int *failure) { if (failure) *failure = 0; return NO; }

static id
device(id self, SEL s, id descriptor, NSError **e)
{
	if ([descriptor respondsToSelector:sel_registerName("type")] && SEND(long)(descriptor, sel_registerName("type")) == TOUCH_ID)
		return RelishTouchDevice.only;
	return device_orig(self, s, descriptor, e);
}

id relish_the_device(void) { return RelishTouchDevice.only; }
void relish_fingers_changed(void) { RelishTouchDevice.only.at = 0; }

BOOL
relish_touch_device(void)
{
	static int is = -1;
	if (is >= 0)
		return is;
	(void)dlopen("/System/Library/PrivateFrameworks/BiometricKit.framework/BiometricKit", RTLD_LAZY);
	Class m = objc_getClass("BKDeviceManager"), d = objc_getClass("BKDevice"), t = objc_getClass("BKDeviceTouchID"), p = objc_getClass("BKDevicePearl"), i = objc_getClass("BKIdentity");
	const SEL av = sel_registerName("availableDevices"), why = sel_registerName("availableDevicesWithFailure:"), with = sel_registerName("deviceWithDescriptor:error:"),
	    one = sel_registerName("deviceAvailableWithFailure:");
	Method a = class_getClassMethod(m, av), b = class_getClassMethod(m, why), c = class_getClassMethod(d, with);
	if (!a || !b || !c || !class_getInstanceMethod(i, sel_registerName("setUuid:")) || !class_getInstanceMethod(i, sel_registerName("setDevice:")) ||
	    !class_getClassMethod(objc_getClass("BKDeviceDescriptor"), sel_registerName("deviceDescriptorForType:"))) {
		relish_note(@"BiometricKit is not as expected: no Touch ID here");
		return is = 0;
	}
	device_orig = (id (*)(id, SEL, id, NSError **))method_getImplementation(c);
	(void)method_setImplementation(c, (IMP)device);
	(void)method_setImplementation(a, (IMP)devices);
	(void)method_setImplementation(b, (IMP)devices_why);
	(void)class_replaceMethod(object_getClass(t), one, (IMP)there, "c24@0:8^i16");
	(void)class_replaceMethod(object_getClass(p), one, (IMP)not_there, "c24@0:8^i16");
	Method old = class_getClassMethod(objc_getClass("BiometricKit"), sel_registerName("manager"));
	if (old)
		(void)method_setImplementation(old, (IMP)manager);
	relish_note(@"the sensor is iOS's Touch ID device here");
	return is = 1;
}
