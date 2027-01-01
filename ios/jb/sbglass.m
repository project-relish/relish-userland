/*
 * The fingerprint in a bubble of Liquid Glass over the sensor under the screen; built into sbkeep.dylib (sbkeep-install.sh), so it is in SpringBoard and lies
 * over the lock screen and over apps (adding a finger in Settings). relish-fpd says through the state of org.relish.fp.ring what is to be seen and where:
 *   bits 0-7: 0 nothing, 1 waits for a finger, 2 a finger is there, 3 known, 4 refused; 8-23 x, 24-39 y, 40-55 radius, in the panel's pixels.
 * The state 1 of org.relish.fp.glass tells it that somebody draws here: then the kernel leaves its plain ring out (relish139). The light under the finger
 * stays the kernel's. On the lock screen it is the very button the flashlight and the camera have there (CSProminentButtonControl, with their glass and its
 * luminance), over apps the glass of their bars (UIGlassEffect). The glass and the picture are iOS's own (UIGlassEffect, the symbol "touchid"). Off: touch /var/local/sbglass.off and respring. MIT.
 */
#import <UIKit/UIKit.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { NOTHING, WAITS, TOUCHED, KNOWN, REFUSED };
#define PANEL_W 1440.0
#define PANEL_H 3120.0

static void
note(NSString *what)
{
	const int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		NSData *d = [[NSString stringWithFormat:@"SBK[%d]: finger: bubble: %@\n", getpid(), what] dataUsingEncoding:NSUTF8StringEncoding];
		(void)!write(fd, d.bytes, d.length);
		close(fd);
	}
}

/* seen while the phone is locked, never touched */
@interface RelishGlassWindow : UIWindow
@end
@implementation RelishGlassWindow
+ (BOOL)_isSecure { return YES; }
- (BOOL)_isSecure { return YES; }
- (BOOL)_shouldCreateContextAsSecure { return YES; }
- (BOOL)_canShowWhileLocked { return YES; }
- (BOOL)_canBecomeKeyWindow { return NO; }
- (UIView *)hitTest:(CGPoint)p withEvent:(UIEvent *)e { return nil; }
@end

@interface RelishGlassPage : UIViewController
@end
@implementation RelishGlassPage
- (BOOL)_canShowWhileLocked { return YES; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskPortrait; }
- (BOOL)shouldAutorotate { return NO; }
@end

static RelishGlassWindow *window;
static UIView *glass;			/* the bubble: BUTTON or PANE */
static UIControl *button;
static UIVisualEffectView *pane;
static UIImageView *lines;
static UIVisualEffect *effect;
static int shown;
static unsigned turn;			/* counts what was asked for: an older one's end must not hide a newer one */

static UIVisualEffect *
liquid(void)
{
	Class c = objc_getClass("UIGlassEffect");
	if (c && class_getClassMethod(c, sel_registerName("effectWithStyle:")))
		return ((id (*)(id, SEL, long))objc_msgSend)((id)c, sel_registerName("effectWithStyle:"), 0);
	return [UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemThinMaterial];
}

static UIWindowScene *
scene(void)
{
	UIWindowScene *any = nil;
	for (UIScene *s in UIApplication.sharedApplication.connectedScenes) {
		if (![s isKindOfClass:UIWindowScene.class] || ((UIWindowScene *)s).screen != UIScreen.mainScreen)
			continue;
		any = any ?: (UIWindowScene *)s;
		if (s.activationState == UISceneActivationStateForegroundActive)
			return (UIWindowScene *)s;
	}
	return any;
}

static BOOL
make(void)
{
	if (window.windowScene)
		return YES;
	UIWindowScene *s = scene();
	if (!s)
		return NO;
	window.hidden = YES;
	window = [[RelishGlassWindow alloc] initWithWindowScene:s];
	window.frame = s.coordinateSpace.bounds;
	window.windowLevel = UIWindowLevelAlert + 100;	/* over the lock screen's own */
	window.userInteractionEnabled = NO;
	window.backgroundColor = UIColor.clearColor;
	window.rootViewController = [RelishGlassPage new];
	window.rootViewController.view.backgroundColor = UIColor.clearColor;
	window.rootViewController.view.userInteractionEnabled = NO;
	effect = liquid();
	shown = NOTHING;
	note([NSString stringWithFormat:@"made, %@, %@, in %@", NSStringFromClass(effect.class), NSStringFromCGRect(window.frame), s.session.persistentIdentifier]);
	return YES;
}

static BOOL
locked(void)
{
	Class c = objc_getClass("SBLockScreenManager");
	const SEL s = sel_registerName("sharedInstanceIfExists"), l = sel_registerName("isUILocked");
	id m = class_getClassMethod(c, s) ? ((id (*)(id, SEL))objc_msgSend)((id)c, s) : nil;
	return [m respondsToSelector:l] && ((BOOL (*)(id, SEL))objc_msgSend)(m, l);
}

static UIView *
find(UIView *v, Class c, int depth)
{
	if ([v isKindOfClass:c])
		return v;
	for (UIView *k in depth > 0 ? v.subviews : @[]) {
		UIView *f = find(k, c, depth - 1);
		if (f)
			return f;
	}
	return nil;
}

/* how bright iOS makes the glass of its two buttons on this wallpaper */
static double
luminance(void)
{
	const SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), value = sel_registerName("glassLuminanceValue");
	Class c = objc_getClass("CSQuickActionsView");
	if (!c || !class_getInstanceMethod(c, value) || !class_getClassMethod(UIWindow.class, all))
		return 0;
	for (UIWindow *w in ((NSArray *(*)(id, SEL, BOOL, BOOL))objc_msgSend)((id)UIWindow.class, all, YES, YES)) {
		UIView *v = find(w, c, 14);
		if (v)
			return ((double (*)(id, SEL))objc_msgSend)(v, value);
	}
	return 0;
}

static UIControl *
lock_button(CGRect f)
{
	Class c = objc_getClass("CSProminentButtonControl");
	static const char *const need[] = { "setUsesGlassMaterial:", "setGlassLuminanceValue:", "setGlyphView:" };
	for (size_t i = 0; i < sizeof(need) / sizeof(need[0]); i++)
		if (!c || !class_getInstanceMethod(c, sel_registerName(need[i])))
			return nil;
	UIControl *b = [[c alloc] initWithFrame:f];
	if (![b isKindOfClass:UIControl.class])
		return nil;
	const double l = luminance();
	((void (*)(id, SEL, double))objc_msgSend)(b, sel_registerName("setGlassLuminanceValue:"), l);
	((void (*)(id, SEL, BOOL))objc_msgSend)(b, sel_registerName("setUsesGlassMaterial:"), YES);
	static BOOL said;
	if (!said)
		note([NSString stringWithFormat:@"the lock screen's own button, luminance %.3f", l]);
	said = YES;
	return b;
}

/* there or not; called inside an animation */
static void
look(BOOL on)
{
	if (button)
		button.alpha = on;
	else {
		pane.effect = on ? effect : nil;
		lines.alpha = on;
	}
}

static void
place(double x, double y, double r)
{
	const CGSize b = window.bounds.size;
	const double k = b.width / PANEL_W, d = 2 * (r + 14) * k;	/* a little more than what the light covers */
	const CGRect f = CGRectMake(0, 0, d, d);
	[glass removeFromSuperview];
	button = nil;
	pane = nil;
	lines = [UIImageView new];
	lines.contentMode = UIViewContentModeCenter;
	if (locked())
		button = lock_button(f);
	if (button) {
		lines.tintColor = UIColor.whiteColor;
		((void (*)(id, SEL, id))objc_msgSend)(button, sel_registerName("setGlyphView:"), lines);
		glass = button;
	} else {
		pane = [[UIVisualEffectView alloc] initWithEffect:nil];
		lines.tintColor = UIColor.labelColor;
		[pane.contentView addSubview:lines];
		glass = pane;
	}
	glass.userInteractionEnabled = NO;
	glass.isAccessibilityElement = YES;
	glass.accessibilityLabel = @"Fingerprint sensor";
	[window.rootViewController.view addSubview:glass];
	glass.bounds = f;
	glass.center = CGPointMake(x * k, y * b.height / PANEL_H);
	Class round = objc_getClass("UICornerConfiguration");
	if (button)
		;				/* it is round by itself */
	else if (round && [glass respondsToSelector:sel_registerName("setCornerConfiguration:")] && class_getClassMethod(round, sel_registerName("capsuleConfiguration")))
		((void (*)(id, SEL, id))objc_msgSend)(glass, sel_registerName("setCornerConfiguration:"),
		    ((id (*)(id, SEL))objc_msgSend)((id)round, sel_registerName("capsuleConfiguration")));
	else {
		glass.layer.cornerRadius = d / 2;
		glass.clipsToBounds = YES;
	}
	lines.frame = f;
	lines.image = [UIImage systemImageNamed:@"touchid" withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:d * 0.5 weight:UIImageSymbolWeightLight]];
}

static void
spring(double seconds, double bounce, void (^what)(void), void (^then)(void))
{
	[UIView animateWithDuration:seconds delay:0 usingSpringWithDamping:1 - bounce initialSpringVelocity:0
	    options:UIViewAnimationOptionBeginFromCurrentState | UIViewAnimationOptionAllowUserInteraction animations:what completion:^(BOOL f) { if (then) then(); }];
}

static void
gone(unsigned t)
{
	if (t == turn && window)
		window.hidden = YES;
}

static void
show(uint64_t v)
{
	const int now = (int)(v & 0xff), was = shown;
	if (now == was || (now == KNOWN && was == NOTHING))
		return;
	if (!make())
		return note(@"no scene of SpringBoard's to be in");
	const unsigned t = ++turn;
	shown = now;
	if (now == NOTHING) {
		if (was == KNOWN)
			turn--;			/* that one goes by itself */
		else
			spring(0.25, 0, ^{ look(NO); glass.transform = CGAffineTransformMakeScale(0.8, 0.8); }, ^{ gone(t); });
		return;
	}
	if (window.hidden || was == NOTHING || was == KNOWN) {
		place(v >> 8 & 0xffff, v >> 24 & 0xffff, v >> 40 & 0xffff);
		look(NO);
		[glass layoutIfNeeded];
		glass.transform = CGAffineTransformMakeScale(0.6, 0.6);
		window.hidden = NO;
	}
	if (now == KNOWN) {
		spring(0.3, 0.2, ^{ glass.transform = CGAffineTransformMakeScale(1.15, 1.15); look(NO); }, ^{ gone(t); });
		return;
	}
	spring(0.45, 0.3, ^{
		look(YES);
		glass.transform = now == TOUCHED ? CGAffineTransformMakeScale(0.93, 0.93) : CGAffineTransformIdentity;
	}, nil);
	if (now == REFUSED) {			/* as the passcode's dots */
		CAKeyframeAnimation *a = [CAKeyframeAnimation animationWithKeyPath:@"position.x"];
		a.values = @[ @0, @-12, @10, @-7, @4, @0 ];
		a.duration = 0.4;
		a.additive = YES;
		[glass.layer addAnimation:a forKey:@"no"];
	}
}

static void
begin(void)
{
	static int state, mine;
	if (notify_register_check("org.relish.fp.glass", &mine) != NOTIFY_STATUS_OK)
		return;
	(void)notify_register_dispatch("org.relish.fp.ring", &state, dispatch_get_main_queue(), ^(int token) {
		uint64_t v = 0;
		if (notify_get_state(token, &v) != NOTIFY_STATUS_OK)
			return;
		@try {
			show(v);
		} @catch (NSException *e) {	/* then the kernel's ring again */
			(void)notify_set_state(mine, 0);
			window.hidden = YES;
			note([NSString stringWithFormat:@"%@", e]);
		}
	});
	(void)notify_set_state(mine, 1);
	uint64_t v = 0;
	if (notify_get_state(state, &v) == NOTIFY_STATUS_OK && (v & 0xff) == WAITS)	/* it was faster */
		show(v);
	note(@"drawn here");
}

__attribute__((constructor)) static void
sbglass_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0 || access("/var/local/bin/relish-fpd", F_OK) != 0 || access("/var/local/sbglass.off", F_OK) == 0)
		return;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{ begin(); });
}
