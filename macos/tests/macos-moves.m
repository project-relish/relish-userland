/*
 * macos-moves SECONDS [plain|glass|server|drag]: a window of its own that goes round in a circle, as one dragged by hand, the same way every time; for
 * ProjectRelish scripts/macos/move-prof.sh. "plain": an opaque window; "glass": one that shows the blurred desktop, as a sidebar or menu.
 * "server": the window stands still and a glass pane circles in it, moved by WindowServer alone (one animation, no work of the program per frame): what is smooth
 * here and not in "glass" is lost between the program and WindowServer.
 * "drag": its title bar is dragged round by a played mouse, as by hand (WindowServer moves the window then); only where macOS lets it post events, it never asks.
 * MOVES_SCREEN=3840: on the monitor of that width.
 * Says at the end how many places it gave its window. In the user's session: launchctl asuser UID sudo -u "#UID" macos-moves 6 glass
 *   xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -O2 -Wall -fobjc-arc -framework AppKit -framework QuartzCore -o macos-moves macos-moves.m
 */
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>
#include <pthread/qos.h>

@interface Mover : NSObject
@property NSWindow *w;
@property NSScreen *on;
@property double from, secs;
@property int n;
@end
@implementation Mover
- (void)tick:(CADisplayLink *)l
{
	const double t = CACurrentMediaTime() - self.from;
	if (t > self.secs) {
		printf("moved %d times in %.1f s\n", self.n, t);
		fflush(stdout);
		exit(0);
	}
	const NSRect s = self.on.frame;
	[self.w setFrameOrigin:NSMakePoint(s.origin.x + s.size.width * 0.3 + 260 * cos(t * 2.2), s.origin.y + s.size.height * 0.3 + 180 * sin(t * 2.2))];
	self.n++;
}
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		/* started over SSH its main thread has priority 31 and half its time on the small cores; an app started from the Dock draws at 46/47 */
		if (getenv("MOVES_PLAIN_PRIORITY") == NULL) {
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		}
		NSApplication *a = NSApplication.sharedApplication;
		a.activationPolicy = NSApplicationActivationPolicyAccessory;
		const BOOL glass = argc > 2 && strcmp(argv[2], "glass") == 0;
		NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(600, 400, 900, 560) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
		                                            backing:NSBackingStoreBuffered defer:NO];
		w.title = @"macos-moves";
		if (glass) {
			NSVisualEffectView *v = [[NSVisualEffectView alloc] initWithFrame:w.contentView.bounds];
			v.material = NSVisualEffectMaterialSidebar, v.blendingMode = NSVisualEffectBlendingModeBehindWindow, v.state = NSVisualEffectStateActive;
			w.contentView = v;
		}
		const BOOL server = argc > 2 && strcmp(argv[2], "server") == 0;
		if (server) {
			[w setFrame:NSMakeRect(300, 100, 1000, 560) display:YES];
			w.contentView.wantsLayer = YES;
			CAGradientLayer *g = [CAGradientLayer layer];
			g.frame = w.contentView.bounds, g.colors = @[(id)NSColor.systemRedColor.CGColor, (id)NSColor.systemYellowColor.CGColor, (id)NSColor.systemBlueColor.CGColor];
			[w.contentView.layer addSublayer:g];
			NSVisualEffectView *v = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(300, 120, 400, 300)];
			v.material = NSVisualEffectMaterialSidebar, v.blendingMode = NSVisualEffectBlendingModeWithinWindow, v.state = NSVisualEffectStateActive, v.wantsLayer = YES;
			[w.contentView addSubview:v];
		}
		[w orderFrontRegardless];
		Mover *m = [Mover new];
		/* MOVES_SCREEN=WIDTH: on the screen of that width in points (or pixels); else on the main one */
		m.on = NSScreen.screens[0];
		const double want = getenv("MOVES_SCREEN") ? atof(getenv("MOVES_SCREEN")) : 0;
		for (NSScreen *q in NSScreen.screens) {
			if (want > 0 && (q.frame.size.width == want || q.frame.size.width * q.backingScaleFactor == want)) {
				m.on = q;
			}
		}
		printf("on the screen %.0f x %.0f, one of %lu; ", m.on.frame.size.width, m.on.frame.size.height, (unsigned long)NSScreen.screens.count);
		m.w = w, m.secs = argc > 1 ? atof(argv[1]) : 6, m.from = CACurrentMediaTime();
		if (argc > 2 && strcmp(argv[2], "drag") == 0) {
			if (!CGPreflightPostEventAccess()) {
				printf("not allowed to post events\n");
				return 4;
			}
			[w setFrame:NSMakeRect(500, 100, 500, 300) display:YES];
			const double secs = m.secs;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
				const double top = NSScreen.screens[0].frame.size.height - 400 + 14, x0 = 750;
				void (^post)(CGEventType, double, double) = ^(CGEventType t, double x, double y) {
					CGEventRef e = CGEventCreateMouseEvent(NULL, t, CGPointMake(x, y), kCGMouseButtonLeft);
					CGEventPost(kCGHIDEventTap, e);
					CFRelease(e);
				};
				post(kCGEventMouseMoved, x0, top), usleep(50000), post(kCGEventLeftMouseDown, x0, top), usleep(50000);
				const double from = CACurrentMediaTime();
				for (double t; (t = CACurrentMediaTime() - from) < secs; usleep(7000)) {
					post(kCGEventLeftMouseDragged, x0 + 220 * sin(t * 2.2), top + 110 * (1 - cos(t * 2.2)) - 0);
				}
				post(kCGEventLeftMouseUp, x0 + 220 * sin(secs * 2.2), top + 110 * (1 - cos(secs * 2.2)));
				usleep(300000);
				dispatch_async(dispatch_get_main_queue(), ^{
					printf("dragged; the window ended at %s\n", NSStringFromRect(w.frame).UTF8String);
					fflush(stdout);
					exit(0);
				});
			});
			[a run];
		}
		if (server) {
			CAKeyframeAnimation *k = [CAKeyframeAnimation animationWithKeyPath:@"transform.translation"];
			NSMutableArray *at = [NSMutableArray array];
			for (int i = 0; i <= 64; i++) {
				[at addObject:[NSValue valueWithSize:NSMakeSize(220 * cos(i * M_PI / 32), 90 * sin(i * M_PI / 32))]];
			}
			k.values = at, k.duration = 2.86, k.repeatCount = HUGE_VALF;
			[w.contentView.subviews.lastObject.layer addAnimation:k forKey:@"circle"];
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(m.secs * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ exit(0); });
			[a run];
		}
		[[w displayLinkWithTarget:m selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
		[a run];
	}
	return 0;
}
