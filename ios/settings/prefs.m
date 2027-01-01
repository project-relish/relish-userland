/*
 * Fingers for the sensor under the screen, in iOS's own Settings: a section on the page "Passcode", above the passcode's rows. Built into
 * /usr/lib/relish-prefs.dylib, which Settings loads (ProjectRelish/scripts/ios/prefs-install.sh). That page asks for the passcode before it opens, so
 * nobody is asked again here; relish-settingsd takes "finger add" without one only from Settings itself.
 * iOS 27.3.1 (and 27.2): -[PABSPasscodeLockController specifiers] makes the passcode's rows; the Face ID page (PABSPearlPasscodeController) puts its own
 * before them. Ours go in front of what that method returns. Nothing else of the page is changed, and nothing at all without /var/local/bin/relish-fpd.
 * Since 2027-01-01 Settings shows Apple's own page "Touch ID & Passcode" instead (PABSTouchIDPasscodeController): iOS knows of no
 * sensor here and asks for the plain page; it gets that one, and the row in Settings' list takes Apple's name and icon for it. Only Settings is told so
 * (touchdev.m says why). Its fingers come from touchdev.m, "Add a Fingerprint" from enroll.m, and its switch for unlocking is passed on to relish-fpd; then our section stays away.
 * Off without reinstalling: touch /var/local/relish-prefs.off and close Settings. MIT.
 */
#import "relish.h"
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <unistd.h>

enum { GROUP = 0, SWITCH = 6, BUTTON = 13 };		/* PSCellType */
#define OURS @"RELISH_FINGERS"

static void
note(const char *what)
{
	const int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		char line[200];
		const int n = snprintf(line, sizeof(line), "PREFS[%d]: %s\n", getpid(), what);
		(void)write(fd, line, n > 0 && n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
		close(fd);
	}
}

@interface RelishFingers : NSObject
@property (nonatomic, weak) UIViewController *page;
@property (nonatomic, strong) NSArray<NSString *> *fingers;
@property (nonatomic, copy) NSString *trouble;
@property (nonatomic) BOOL known, passcode, on;
@property (nonatomic) NSTimeInterval at;			/* when it was asked last */
@end

@implementation RelishFingers

+ (RelishFingers *)only
{
	static RelishFingers *f;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ f = [RelishFingers new]; });
	return f;
}

- (void)take:(NSArray<NSString *> *)lines why:(NSString *)why
{
	NSMutableArray *f = [NSMutableArray array];
	self.trouble = lines ? nil : why;
	self.at = NSDate.timeIntervalSinceReferenceDate;
	if (!lines)
		return;
	for (NSString *s in lines) {
		if ([s hasPrefix:@"finger="])
			[f addObject:[s substringFromIndex:7]];
		else if ([s hasPrefix:@"passcode="])
			self.passcode = [s hasSuffix:@"1"];
		else if ([s hasPrefix:@"on="])
			self.on = [s hasSuffix:@"1"];
		else if ([s isEqualToString:@"sensor=broken"])
			self.trouble = @"The sensor did not start. Restart the phone and look again.";
	}
	self.fingers = f;
	self.known = YES;
}

- (id)row:(NSString *)name cell:(long)cell set:(SEL)set get:(SEL)get name:(NSString *)ident
{
	id s = ((id (*)(id, SEL, id, id, SEL, SEL, Class, long, Class))objc_msgSend)(objc_getClass("PSSpecifier"),
	    sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:"), name, self, set, get, Nil, cell, Nil);
	((void (*)(id, SEL, id))objc_msgSend)(s, sel_registerName("setIdentifier:"), ident);
	return s;
}

static void
property(id s, id value, NSString *key)
{
	((void (*)(id, SEL, id, id))objc_msgSend)(s, sel_registerName("setProperty:forKey:"), value, key);
}

- (id)button:(NSString *)name does:(SEL)what name:(NSString *)ident
{
	id s = [self row:name cell:BUTTON set:NULL get:NULL name:ident];
	((void (*)(id, SEL, SEL))objc_msgSend)(s, sel_registerName("setButtonAction:"), what);
	return s;
}

- (NSArray *)rows
{
	if (NSDate.timeIntervalSinceReferenceDate - self.at > 3) {	/* the page opens: a moment; the helper is on this phone */
		NSString *why = nil;
		NSArray *l = relish_ask(@"finger status", 1, nil, &why);
		[self take:l why:why];
		if (!l)
			[self look:3];
	}
	NSMutableArray *r = [NSMutableArray array];
	id g = ((id (*)(id, SEL, id, id))objc_msgSend)(objc_getClass("PSSpecifier"), sel_registerName("groupSpecifierWithID:name:"), OURS, @"Fingerprints");
	property(g, self.trouble ?: !self.passcode ? @"Turn on the passcode to add a finger." :
	    @"Touch the fingerprint on the Lock Screen to unlock. The passcode is still needed after a restart and after five fingers that are not known. Tap a finger to remove it.",
	    @"footerText");
	[r addObject:g];
	if (self.known) {
		id s = [self row:@"Unlock with Fingerprint" cell:SWITCH set:@selector(setOn:specifier:) get:@selector(isOn:) name:@"RELISH_FINGER_ON"];
		[r addObject:s];
		for (NSUInteger i = 0; i < self.fingers.count; i++) {
			id f = [self button:[NSString stringWithFormat:@"Finger %lu", (unsigned long)i + 1] does:@selector(finger:) name:[@"RELISH_FINGER_" stringByAppendingString:self.fingers[i]]];
			property(f, self.fingers[i], @"relishFinger");
			[r addObject:f];
		}
		id a = [self button:@"Add a Fingerprint…" does:@selector(add:) name:@"RELISH_FINGER_ADD"];
		property(a, @(self.passcode && self.fingers.count < 5), @"enabled");
		[r addObject:a];
	}
	return r;
}

- (void)again
{
	UIViewController *p = self.page;
	if ([p respondsToSelector:sel_registerName("reloadSpecifiers")])
		((void (*)(id, SEL))objc_msgSend)(p, sel_registerName("reloadSpecifiers"));
}

/* ask anew and show it; TRIES: the helper may be busy starting the sensor */
- (void)look:(int)tries
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray *l = relish_ask(@"finger status", 10, nil, &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			[self take:l why:why];
			if (l)
				[self again];			/* only then: the rows would ask again at once */
			else if (tries > 1)
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self look:tries - 1]; });
		});
	});
}

- (void)tell:(NSString *)title why:(NSString *)why
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self.page presentViewController:a animated:YES completion:nil];
}

- (void)send:(NSString *)line
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		const BOOL ok = relish_ask(line, 60, nil, &why) != nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!ok)
				[self tell:@"That did not work" why:why];
			[self look:1];
		});
	});
}

- (id)isOn:(id)specifier { return @(self.on); }

- (void)setOn:(id)value specifier:(id)specifier
{
	self.on = [value boolValue];
	[self send:self.on ? @"finger on" : @"finger off"];
}

- (void)finger:(id)specifier
{
	NSString *f = ((id (*)(id, SEL, id))objc_msgSend)(specifier, sel_registerName("propertyForKey:"), @"relishFinger");
	const NSUInteger i = [self.fingers indexOfObject:f ?: @""];
	if (i == NSNotFound)
		return;
	UIAlertController *a = [UIAlertController alertControllerWithTitle:[NSString stringWithFormat:@"Remove Finger %lu?", (unsigned long)i + 1]
	    message:@"It will no longer unlock this phone." preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[a addAction:[UIAlertAction actionWithTitle:@"Remove" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) {
		[self send:[@"finger remove " stringByAppendingString:f]];
	}]];
	[self.page presentViewController:a animated:YES completion:nil];
}

- (void)add:(id)specifier
{
	if (!self.passcode || self.fingers.count >= 5)
		return;
	relish_add_finger(self.page, nil, ^(NSString *trouble) {
		if (trouble.length)
			[self tell:@"No finger added" why:trouble];
		[self look:1];
	});
}

@end

static id (*specifiers_orig)(id, SEL);

static id
specifiers(id self, SEL sel)
{
	id all = specifiers_orig(self, sel);
	if (![all isKindOfClass:NSArray.class])
		return all;
	for (id s in all)
		if ([((id (*)(id, SEL))objc_msgSend)(s, sel_registerName("identifier")) isEqual:OURS])
			return all;
	Class touch = objc_getClass("PABSTouchIDPasscodeController");
	RelishFingers *f = RelishFingers.only;
	f.page = self;
	if (touch && [self isKindOfClass:touch] && relish_touch_device())	/* Apple's page has them itself */
		return all;
	NSArray *ours = nil;
	@try {
		ours = f.rows;
	} @catch (NSException *e) {
		note([NSString stringWithFormat:@"no rows: %@", e].UTF8String);
		return all;
	}
	if ([all isKindOfClass:NSMutableArray.class]) {		/* the controller's own: it is kept */
		[all insertObjects:ours atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, ours.count)]];
		return all;
	}
	NSMutableArray *both = [ours mutableCopy];
	[both addObjectsFromArray:all];
	Ivar v = class_getInstanceVariable(object_getClass(self), "_specifiers");
	if (v)
		object_setIvarWithStrongDefault(self, v, both);
	return both;
}

static void (*unlock_orig)(id, SEL, id, id);

static void
set_unlock(id self, SEL s, id value, id specifier)
{
	unlock_orig(self, s, value, specifier);
	[RelishFingers.only send:[value boolValue] ? @"finger on" : @"finger off"];
}

static void
add_one(id self, SEL s, id x)
{
	relish_add_finger(self, nil, ^(NSString *trouble) {
		RelishFingers.only.page = self;
		if (trouble.length)
			[RelishFingers.only tell:@"No Finger Added" why:trouble];
		relish_fingers_changed();
		[RelishFingers.only again];
	});
}

/* the row that leads there */
static NSString *(*text_orig)(id, SEL, NSString *, NSString *, NSString *);

static NSString *
text(id self, SEL s, NSString *key, NSString *value, NSString *table)
{
	NSString *t = text_orig(self, s, key, value, table);
	if (![t isKindOfClass:NSString.class] || ![t isEqualToString:@"Passcode"])
		return t;
	/* the page's own title and the list's; not, say, Screen Time's "Passcode" */
	return self == NSBundle.mainBundle || [[self bundlePath] containsString:@"PasscodeAndBiometrics"] ? @"Touch ID & Passcode" : t;
}

/* +allocWithZone: of the plain page, which the others inherit */
typedef id (*alloc_f)(id, SEL, void *) __attribute__((ns_returns_retained));
static alloc_f alloc_orig;
static Class plain_page, touch_class;

__attribute__((ns_returns_retained)) static id
touch_page(id self, SEL s, void *zone)
{
	note([NSString stringWithFormat:@"page asked for: %@", self].UTF8String);
	return alloc_orig((id)touch_class, s, zone);	/* whichever of its kinds: this phone has Touch ID */
}

/*
 * The list's row: Settings' program asks libMobileGestalt, MobileGestalt_get_touchIDCapability(), for the name and the icon (27.3.1). Its own pointer
 * to that function is set to this one; the rest of iOS and the other libraries in Settings ask as before.
 */
static bool has_touch(id device) { return true; }

static void
begin_row(void)
{
	const struct mach_header_64 *h = NULL;
	for (uint32_t i = 0; i < _dyld_image_count() && !h; i++) {
		const struct mach_header_64 *x = (const void *)_dyld_get_image_header(i);
		if (x->filetype == MH_EXECUTE)
			h = x;
	}
	const uintptr_t mask = 0xfffffffffULL, want = (uintptr_t)dlsym(RTLD_DEFAULT, "MobileGestalt_get_touchIDCapability") & mask;
	int found = 0, sealed = 0;
	static const char *const lists[] = { "__auth_got", "__got" };
	for (int k = 0; k < 2 && h && want; k++) {
		unsigned long size = 0;
		uintptr_t *p = (uintptr_t *)getsectiondata(h, "__DATA_CONST", lists[k], &size);
		for (unsigned long i = 0; p && i < size / sizeof(*p); i++) {
			if ((p[i] & mask) != want)
				continue;
			if (p[i] != (p[i] & mask)) {		/* signed: cannot be replaced like this */
				sealed++;
				continue;
			}
			const vm_address_t page = (vm_address_t)&p[i] & ~(vm_address_t)0x3fff;
			if (vm_protect(mach_task_self(), page, 0x4000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
				continue;
			p[i] = (uintptr_t)has_touch & mask;
			(void)vm_protect(mach_task_self(), page, 0x4000, 0, VM_PROT_READ);
			found++;
		}
	}
	note([NSString stringWithFormat:@"the list's row: %d set, %d signed", found, sealed].UTF8String);
}

static void
begin_page(Class touch)
{
	Method t = class_getInstanceMethod(NSBundle.class, @selector(localizedStringForKey:value:table:));
	plain_page = objc_getClass("PABSPasscodeLockController");
	touch_class = touch;
	if (plain_page) {
		alloc_orig = (alloc_f)method_getImplementation(class_getClassMethod(plain_page, sel_registerName("allocWithZone:")));
		(void)class_replaceMethod(object_getClass(plain_page), sel_registerName("allocWithZone:"), (IMP)touch_page, "@24@0:8^{_NSZone=}16");
	}
	text_orig = (NSString *(*)(id, SEL, NSString *, NSString *, NSString *))method_setImplementation(t, (IMP)text);
}

/* Apple's own asks the model first whether there is a sensor at all, and then greys out "Add a Fingerprint" */
static BOOL room(id self, SEL s) { return [[relish_the_device() valueForKey:@"identities"] count] < 5; }

/* Apple's page for Touch ID */
static void
begin_touch(void)
{
	Class t = objc_getClass("PABSTouchIDPasscodeController");
	Method add = class_getInstanceMethod(t, sel_registerName("proceedToAddEnrollment:")), un = class_getInstanceMethod(t, sel_registerName("setBiometricUnlockEnabled:specifier:"));
	if (!add || !un || !relish_touch_device())
		return note("Apple's Touch ID page is not as expected");
	(void)method_setImplementation(add, (IMP)add_one);
	unlock_orig = (void (*)(id, SEL, id, id))method_setImplementation(un, (IMP)set_unlock);
	if (class_getInstanceMethod(t, sel_registerName("isEnrollmentAvailable")))
		(void)class_replaceMethod(t, sel_registerName("isEnrollmentAvailable"), (IMP)room, "B16@0:8");
	begin_page(t);
	note("Apple's Touch ID page");
}

static void
begin(void)
{
	(void)dlopen("/System/Library/PrivateFrameworks/PasscodeAndBiometricsSettings.framework/PasscodeAndBiometricsSettings", RTLD_LAZY);
	Class c = objc_getClass("PABSPasscodeLockController"), s = objc_getClass("PSSpecifier");
	Method m = c ? class_getInstanceMethod(c, sel_registerName("specifiers")) : NULL;
	char t[8] = { 0 };
	if (m)
		method_getReturnType(m, t, sizeof(t));
	if (!m || t[0] != '@' || m == class_getInstanceMethod(class_getSuperclass(c), sel_registerName("specifiers")) ||
	    !class_getClassMethod(s, sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:")) ||
	    !class_getClassMethod(s, sel_registerName("groupSpecifierWithID:name:")) || !class_getInstanceMethod(s, sel_registerName("setButtonAction:"))) {
		note("the passcode page is not as expected: no fingerprints there");
		return;
	}
	specifiers_orig = (id (*)(id, SEL))method_setImplementation(m, (IMP)specifiers);
	begin_touch();
	note("fingerprints on the passcode page");
}

__attribute__((constructor)) static void
prefs_init(void)
{
	if (strcmp(getprogname(), "Preferences") != 0 || access("/var/local/bin/relish-fpd", F_OK) != 0 || access("/var/local/relish-prefs.off", F_OK) == 0)
		return;
	begin_row();
	(void)relish_touch_device();		/* before Settings asks for the first time, and keeps the answer */
	/* first thing in its run loop: the list is not drawn yet */
	dispatch_async(dispatch_get_main_queue(), ^{ begin(); });
}
