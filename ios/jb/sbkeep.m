/*
 * sbkeep.dylib (2026-12-07): no home-screen stutter from SpringBoard building pages mid-swipe. Loaded into
 * SpringBoard (an LC_LOAD_DYLIB in its executable: ProjectRelish/scripts/ios/sbkeep-install.sh).
 *
 * tsample of SpringBoard's main thread while swiping (outputs/sb-swipe.txt, symbolicated with
 * tools/dsc-sym-report.py): the 120-245 ms stalls are -[SBIconListView _addIconViewsForIcons:metrics:] and widget
 * stacks being created (-[SBHWidgetStackViewController _createViewControllerForWidgetIfNecessary:...]) as a page comes
 * into view, plus -[SBFolderView _prefetchNextIconIfPossible:] chunks run from -[SBFolderView _updateCycleIdleUntil:]
 * in the middle of the swipe. iOS 27.2 SpringBoardHome (read with tools/dsc-dis.py):
 *   -[SBFolderView effectiveMaximumPrefetchedCellCount] = (isScrolling || allowsPrefetchingIconsWhileSettled) &&
 *     content visible ? maximumPrefetchedCellCount : 0
 *   -[SBFolderView maximumPrefetchedCellCount] = 2 x the list's rows x columns (two pages ahead)
 * so icons are prefetched only while scrolling and only two pages ahead, and each page is built (and later torn down)
 * during swipes. Here:
 *   1. maximumPrefetchedCellCount x 16: every page of the home screen stays built once it has been.
 *   2. allowsPrefetchingIconsWhileSettled = YES: that building happens while the home screen sits still, one icon per
 *      idle slot of the update cycle, not during a swipe.
 *   3. _updateCycleIdleUntil: does nothing while the folder view is scrolling: no prefetch chunk lands in a swipe.
 * Widget center (the Today view, outputs/today-swipe.txt): -[SBHTodayViewController _updateVisibleRowRangeForListView:]
 * gives its list view only the rows on screen (-[SBIconListView setVisibleRowRange:]), so widget stacks are created
 * (-[SBHWidgetStackViewController _createViewControllerForWidgetIfNecessary:...]) and torn down as it scrolls and as
 * it is swiped in and out: 4. a row range set from there becomes -[SBIconListView showAllIcons], the state Apple uses
 * for a home page that is fully on screen, so the Today view's widgets stay built.
 * 2026-12-24 (ProjectRelish/research/hitch/1224-072944, the kernel's slow-frame recorder):
 *   4 used to set a range of every row. SpringBoard then counted every grid cell in -visibleRowRange up to four times a
 *   scroll step, found its own range different each time and asked for a layout: 9 late frames, 412 ms, in 30 s of use.
 *   With all icons shown -visibleRowRange is a constant, and the layout is asked for only when something changed.
 *   6. The Today view's widgets also stay built when it is swiped away (-[SBHTodayViewController viewDidDisappear:]
 *      ends in -[SBIconListView hideAllIcons], which removes every view). The list is hidden first, so the widgets are
 *      paused as on any page off screen; if it is not hidden, the icons go as before.
 *   7. The home screen stays built behind an app: with the content hidden effectiveMaximumPrefetchedCellCount is 0, so
 *      -[SBFolderView _updateVisibleColumnRangePrefetchingNextIconIfPossible:] emptied every page when an app opened
 *      and built it again on the way home (17 late frames, 1171 ms, worst 194). There it is maximumPrefetchedCellCount:
 *      the pages become prefetched ones, hidden and paused. Nothing new is built while hidden (that path still gets 0).
 *   8. The App Library's icons stay built once they have been (-[SBHLibraryViewController updateIconVisibility] removed
 *      and rebuilt every category each time the page next to it came or went: 30-98 ms).
 * 2026-12-29 (hitch 1229-052339): each swipe to the widget page froze SpringBoard for 100-135 ms, and home pages with widgets took 10-40 ms.
 *   The icon views stayed, but -[SBHWidgetStackViewController _updateWidgetViewsWithAnimationUpdateMode:] lets go of the widgets inside
 *   a stack that is off screen (-_appearState 0) and makes them again as it appears.
 *   9. It keeps them if -forcesVisible is YES, Apple's own way out: YES while the stack is in an icon list on screen or one that stays built
 *      (the Today view's may leave the window). So widgets of pages built ahead (1, 2) are made ahead too. They are still told that
 *      they are hidden, so they do not draw. An icon view taken out of its list lets go of them as before.
 *   6b. The Today view's icons also stay when its list was not marked hidden yet, or when its controller leaves its parent
 *      (-removeFromParentViewController clears the views too): the list is marked hidden here.
 *   6c. (hitch 1229-054113: 6 and 9 were not enough) -[SBIconListView willMoveToWindow:] clears a list that leaves the window
 *      (-removeAllIconViews), as the Today view's does when it is swiped away. Not for the Today view's lists; and those are not hidden
 *      by anyone else either (-hideAllIcons outside its own viewDidDisappear:).
 *   10. (played swipes, 1229-062244: SpringBoard's main thread had no pause from 20 to 230 ms of a swipe) As a page with widgets comes, goes and settles, every
 *      widget is told so in up to five messages (transitioning, settled, animations, bounds, eviction priority), each an update of its scene of 1-3 ms, 15 of
 *      58 ms while a page settles, and WidgetRenderer then works on the same cores. All go through -[CHUISWidgetHostViewController modifySceneSettings:], which keeps
 *      them for one update inside Apple's own -performBatchUpdate:. While a page moves they are kept here, and 130 ms after the last movement each widget gets
 *      its own in one batch, in their order, one widget after the other. Nothing is left out; whatever else a widget is told meanwhile comes after them.
 *   11. -[SBRootFolderView _scrollViewBoundsSize] works out the whole layout of the Home Screen (3 KB of code, the dock, buttons, window coordinates) for one size,
 *      and every step of a swipe asks several times (page width, page index, a page's rectangle): 6 of 80 ms (1229-062244). Kept for one frame, for the same bounds.
 *      The first 300 kept answers are compared with a new one; if one is wrong this is off until the next respring (a line in gl.log says so).
 *   12. -[_UIScreenBasedWindowScene _synthesizedSettings] makes the scene's settings anew, two copies and class look-ups by name, for every point of a touch that is
 *      turned into window coordinates (3 of 62 ms). While a page moves the last ones are used again, as long as the screen's orientation and traits are the same.
 *      (Tried and taken out: the App Library told that it appears only when the page stands. The first frame got 8 ms cheaper, the frames at the end dearer, no gain;
 *      and before its first appearance it has no icons, so it slid in as empty boxes.)
 *   13. (2027-01-01, wanted: it moved too much and too often) The icons do not move with the phone: -[SBFolderView isParallaxEnabled] is NO, Apple's own way with
 *      Reduce Motion, which leaves the whole page of icons where it is; and a badge does not move on its icon. The wallpaper keeps its movement.
 *      With /var/local/icon-motion there they move as on an iPhone.
 * App snapshots (ported from OneiOS userland/metal/SnapshotFormat.inc, MIT; itself from ios-garnet's inject_sb.c,
 * the HakiOS authors): +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] (SplashBoard, iOS 27.2: 3 JPEG
 * for an opaque picture, else 1 = ATX, an ASTC texture) picks the file format of the picture SpringBoard takes of an
 * app leaving the screen; ATX is compressed on the CPU, fast with Apple's vector code, seconds a picture here, while
 * the app waits. 5. JPEG for an opaque picture, PNG (0) otherwise; hooked when SplashBoard loads.
 * Each hook is installed only if the method exists with the expected return type; a line per hook goes to
 * /var/local/gl.log when that file exists. Off without reinstalling: touch /var/local/sbkeep.off and respring.
 * MIT, as userland/.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach-o/dyld.h>

#define KEEP_FACTOR 16

static void
note(const char *fmt, const char *a, const char *b)
{
	int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		char text[200], line[300];
		snprintf(text, sizeof(text), fmt, a ? a : "", b ? b : "");
		int n = snprintf(line, sizeof(line), "SBK[%d]: %s\n", getpid(), text);
		write(fd, line, n > 0 && n < (int)sizeof(line) ? (size_t)n : sizeof(line) - 1);
		close(fd);
	}
}

/* The method, if it returns one of the types in ret and takes args arguments (self and _cmd included). */
static Method
method_with(Class cls, const char *sel, const char *ret, unsigned args)
{
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(sel)) : NULL;
	if (m == NULL) {
		note("%s: not found, not hooked", sel, NULL);
		return NULL;
	}
	char type[16] = {0};
	method_getReturnType(m, type, sizeof(type));
	if (type[0] == 0 || strchr(ret, type[0]) == NULL || method_getNumberOfArguments(m) != args) {
		note("%s: unexpected type %s, not hooked", sel, method_getTypeEncoding(m));
		return NULL;
	}
	return m;
}

typedef unsigned long (*count_imp)(id, SEL);
static count_imp max_cells_orig;
static unsigned long
max_cells(id self, SEL sel)
{
	return max_cells_orig(self, sel) * KEEP_FACTOR;
}

static BOOL
yes(id self, SEL sel)
{
	return YES;
}

typedef void (*idle_imp)(id, SEL, unsigned long long);
static idle_imp idle_orig;
static SEL is_scrolling;
static void
idle_until(id self, SEL sel, unsigned long long until)
{
	if (((BOOL (*)(id, SEL))objc_msgSend)(self, is_scrolling)) {
		return;
	}
	idle_orig(self, sel, until);
}

typedef struct { unsigned long location, length; } row_range;
typedef void (*range_imp)(id, SEL, row_range);
static range_imp set_rows_orig;
static void (*today_rows_orig)(id, SEL, id);
static void (*layout_orig)(id, SEL, long, unsigned long);
static void (*today_gone_orig)(id, SEL, BOOL);
static void (*library_orig)(id, SEL);
static void (*hide_orig)(id, SEL);
static void (*today_out_orig)(id, SEL);
static BOOL (*forces_orig)(id, SEL);
static void (*window_orig)(id, SEL, id);
static void (*remove_all_orig)(id, SEL);
static __thread int leaving_window;
static Class list_class;
static char today_list_key;             /* set on the Today view's icon lists */
static count_imp effective_orig;
static BOOL (*update_pages_orig)(id, SEL, BOOL);
static __thread int in_today, rows_unchanged, in_today_gone, in_library, in_update_pages;
static SEL cell_visibility_sel, content_visibility_sel, show_all_sel, max_cells_sel;
static SEL set_content_visibility_sel, view_loaded_sel, view_sel, superview_sel, window_sel;

enum { ALL_ICONS = 0, HIDDEN = 2 };     /* SBIconListView cellVisibility; content visibility */

static long
get_long(id object, SEL sel)
{
	return ((long (*)(id, SEL))objc_msgSend)(object, sel);
}

static void
today_rows(id self, SEL sel, id list)
{
	in_today++;
	rows_unchanged = 0;
	if (list && objc_getAssociatedObject(list, &today_list_key) == nil) {
		objc_setAssociatedObject(list, &today_list_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	today_rows_orig(self, sel, list);
	rows_unchanged = 0;
	in_today--;
}

static void
set_rows(id self, SEL sel, row_range range)
{
	if (in_today == 0) {
		set_rows_orig(self, sel, range);
	} else if (get_long(self, cell_visibility_sel) == ALL_ICONS) {
		rows_unchanged = 1;
	} else {
		((void (*)(id, SEL))objc_msgSend)(self, show_all_sel);
	}
}

/* Called right after setVisibleRowRange:, only when SpringBoard saw the range change. It never matches "all icons". */
static void
layout_icons(id self, SEL sel, long animation, unsigned long options)
{
	if (in_today > 0 && rows_unchanged) {
		return;
	}
	layout_orig(self, sel, animation, options);
}

static void
today_gone(id self, SEL sel, BOOL animated)
{
	in_today_gone++;
	today_gone_orig(self, sel, animated);
	in_today_gone--;
}

static void
today_out(id self, SEL sel)
{
	in_today_gone++;
	today_out_orig(self, sel);
	in_today_gone--;
}

static id
get_object(id object, SEL sel)
{
	return ((id (*)(id, SEL))objc_msgSend)(object, sel);
}

/* 9: a widget stack (its view controller): do its widgets stay while it is off screen? */
static BOOL
forces_visible(id self, SEL sel)
{
	if (forces_orig(self, sel)) {
		return YES;
	}
	if (!((BOOL (*)(id, SEL))objc_msgSend)(self, view_loaded_sel)) {
		return NO;
	}
	id v = get_object(self, view_sel);
	for (int i = 0; v && i < 12; i++, v = get_object(v, superview_sel)) {
		if ([v isKindOfClass:list_class]) {
			return get_object(v, window_sel) != nil || objc_getAssociatedObject(v, &today_list_key) != nil;
		}
	}
	return NO;
}

static void
library_icons(id self, SEL sel)
{
	in_library++;
	library_orig(self, sel);
	in_library--;
}

static void
hide_icons(id self, SEL sel)
{
	if (in_library > 0) {
		return;
	}
	if (in_today_gone > 0) {
		if (get_long(self, content_visibility_sel) != HIDDEN) {
			((void (*)(id, SEL, long))objc_msgSend)(self, set_content_visibility_sel, HIDDEN);
		}
		return;
	}
	if (objc_getAssociatedObject(self, &today_list_key) != nil) {
		return;
	}
	hide_orig(self, sel);
}

static void
list_to_window(id self, SEL sel, id window)
{
	const int leaves = window == nil && objc_getAssociatedObject(self, &today_list_key) != nil;
	leaving_window += leaves;
	window_orig(self, sel, window);
	leaving_window -= leaves;
}

static void
remove_all(id self, SEL sel)
{
	if (leaving_window > 0 && objc_getAssociatedObject(self, &today_list_key) != nil) {
		return;
	}
	remove_all_orig(self, sel);
}

static BOOL
update_pages(id self, SEL sel, BOOL prefetch)
{
	in_update_pages++;
	BOOL result = update_pages_orig(self, sel, prefetch);
	in_update_pages--;
	return result;
}

static unsigned long
effective_cells(id self, SEL sel)
{
	unsigned long n = effective_orig(self, sel);
	if (n == 0 && in_update_pages > 0) {
		n = (unsigned long)get_long(self, max_cells_sel);
	}
	return n;
}

/* 10: a widget's scene updates wait while a page moves */
#define STILL_MS 130            /* no movement for so long: the page stands */
#define NEXT_MS 25              /* between two widgets */
static void (*scrolled_orig)(id, SEL, id);
static void (*modify_orig)(id, SEL, id);
static void (*gone_orig)(id, SEL);
static double last_scroll;
static NSMutableArray *waiting; /* widgets (their controllers) with updates kept, the first told first */
static int flushing, flush_armed;
static char kept_key;
static SEL batch_sel;

static double
now_ms(void)
{
	return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static BOOL
page_moves(void)
{
	return now_ms() - last_scroll < STILL_MS;
}

static void
hand_over(id host)
{
	NSArray *kept = objc_getAssociatedObject(host, &kept_key);
	objc_setAssociatedObject(host, &kept_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	[waiting removeObjectIdenticalTo:host];
	if (kept.count == 0) {
		return;
	}
	flushing++;
	((void (*)(id, SEL, void (^)(void)))objc_msgSend)(host, batch_sel, ^{
		for (id update in kept) {
			modify_orig(host, sel_registerName("modifySceneSettings:"), update);
		}
	});
	flushing--;
}

static void
flush_later(int ms)
{
	if (flush_armed) {
		return;
	}
	flush_armed = 1;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ms * (int64_t)NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		flush_armed = 0;
		if (waiting.count == 0) {
			return;
		}
		if (page_moves()) {
			flush_later(STILL_MS / 2);
			return;
		}
		hand_over(waiting.firstObject);
		if (waiting.count) {
			flush_later(NEXT_MS);
		}
	});
}

static void
modify_scene(id self, SEL sel, id update)
{
	if (flushing || update == nil || !NSThread.isMainThread) {
		modify_orig(self, sel, update);
		return;
	}
	NSMutableArray *kept = objc_getAssociatedObject(self, &kept_key);
	if (!page_moves()) {
		if (kept) {
			hand_over(self);
		}
		modify_orig(self, sel, update);
		return;
	}
	if (kept == nil) {
		kept = [NSMutableArray array];
		objc_setAssociatedObject(self, &kept_key, kept, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[waiting addObject:self];
	}
	[kept addObject:[update copy]];
	flush_later(STILL_MS);
}

/* a widget that is thrown away has no scene to tell any more */
static void
widget_gone(id self, SEL sel)
{
	if (objc_getAssociatedObject(self, &kept_key)) {
		objc_setAssociatedObject(self, &kept_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[waiting removeObjectIdenticalTo:self];
	}
	gone_orig(self, sel);
}

static void
scrolled(id self, SEL sel, id view)
{
	last_scroll = now_ms();
	scrolled_orig(self, sel, view);
}

/* 11 */
typedef struct { double w, h; } size2;
typedef struct { double x, y, w, h; } rect4;
static size2 (*page_size_orig)(id, SEL);
static SEL bounds_sel;
static int size_checks, size_off;

static size2
page_size(id self, SEL sel)
{
	static __unsafe_unretained id of;
	static rect4 with;
	static double at;
	static size2 kept;
	if (size_off || !NSThread.isMainThread) {
		return page_size_orig(self, sel);
	}
	const rect4 b = ((rect4 (*)(id, SEL))objc_msgSend)(self, bounds_sel);
	const double now = now_ms();
	if (self == of && now - at < 8 && b.w == with.w && b.h == with.h) {
		if (size_checks < 300) {
			size_checks++;
			const size2 real = page_size_orig(self, sel);
			if (real.w != kept.w || real.h != kept.h) {
				size_off = 1;
				note("page size: a kept one was wrong: off", NULL, NULL);
			}
			return real;
		}
		return kept;
	}
	kept = page_size_orig(self, sel);
	of = self;
	with = b;
	at = now;
	return kept;
}

/* 12 */
static id (*settings_orig)(id, SEL);
static SEL screen_sel, orientation_sel, traits_sel;
static id
scene_settings(id self, SEL sel)
{
	static __unsafe_unretained id of;
	static id kept, traits;
	static long orientation;
	if (!NSThread.isMainThread || !page_moves()) {
		return settings_orig(self, sel);
	}
	id screen = get_object(self, screen_sel), t = get_object(screen, traits_sel);
	const long o = get_long(screen, orientation_sel);
	if (kept && self == of && t == traits && o == orientation) {
		return kept;
	}
	kept = settings_orig(self, sel);
	of = self;
	traits = t;
	orientation = o;
	return kept;
}

/* 13 */
static BOOL no_motion(id self, SEL sel) { return NO; }
static void no_badge_motion(id self, SEL sel) { }

static int snapshots_hooked;
static long
snapshot_format(id self, SEL sel, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");
	if (snapshot && class_getInstanceMethod(object_getClass(snapshot), opaque) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return 3;       /* JPEG */
	}
	return 0;               /* PNG */
}

static void
hook_snapshots(const struct mach_header *mh, intptr_t slide)
{
	if (snapshots_hooked) {
		return;
	}
	Class manifest = objc_getClass("XBApplicationSnapshotManifestImpl");
	Method m = manifest ? class_getClassMethod(manifest, sel_registerName("_outputFormatForSnapshot:")) : NULL;
	if (m == NULL) {
		return;
	}
	char type[16] = {0};
	method_getReturnType(m, type, sizeof(type));
	snapshots_hooked = 1;
	if (type[0] != 'q' && type[0] != 'Q') {
		note("_outputFormatForSnapshot: unexpected type %s, not hooked", method_getTypeEncoding(m), NULL);
		return;
	}
	method_setImplementation(m, (IMP)snapshot_format);
	note("app snapshots: JPEG or PNG, not ATX", NULL, NULL);
}

__attribute__((constructor)) static void
sbkeep_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	if (access("/var/local/sbkeep.off", F_OK) == 0) {
		note("off (/var/local/sbkeep.off)", NULL, NULL);
		return;
	}
	hook_snapshots(NULL, 0);
	if (!snapshots_hooked) {
		_dyld_register_func_for_add_image(hook_snapshots);   /* SplashBoard may load later */
	}
	Class folder = objc_getClass("SBFolderView");
	if (folder == NULL) {
		note("SBFolderView not found: nothing changed", NULL, NULL);
		return;
	}
	if (access("/var/local/icon-motion", F_OK) != 0) {
		Method parallax = method_with(folder, "isParallaxEnabled", "B", 2), badge = method_with(objc_getClass("SBIconBadgeView"), "_applyParallaxSettings", "v", 2);
		if (parallax) {
			method_setImplementation(parallax, (IMP)no_motion);
			note("icons do not move with the phone", NULL, NULL);
		}
		if (badge) {
			method_setImplementation(badge, (IMP)no_badge_motion);
		}
	}
	Method m = method_with(folder, "maximumPrefetchedCellCount", "Qq", 2);
	if (m) {
		max_cells_orig = (count_imp)method_setImplementation(m, (IMP)max_cells);
		note("maximumPrefetchedCellCount x16: pages stay built", NULL, NULL);
	}
	m = method_with(folder, "allowsPrefetchingIconsWhileSettled", "B", 2);
	if (m) {
		method_setImplementation(m, (IMP)yes);
		note("allowsPrefetchingIconsWhileSettled = YES: pages built while the screen is still", NULL, NULL);
	}
	is_scrolling = sel_registerName("isScrolling");
	m = class_getInstanceMethod(folder, is_scrolling) ? method_with(folder, "_updateCycleIdleUntil:", "v", 3) : NULL;
	char arg[16] = {0};
	if (m) {
		method_getArgumentType(m, 2, arg, sizeof(arg));
		if (arg[0] != 'Q' && arg[0] != 'q') {
			note("_updateCycleIdleUntil: argument type %s, not hooked", arg, NULL);
			m = NULL;
		}
	}
	if (m) {
		idle_orig = (idle_imp)method_setImplementation(m, (IMP)idle_until);
		note("_updateCycleIdleUntil: skipped while scrolling", NULL, NULL);
	}
	Class list = objc_getClass("SBIconListView"), today = objc_getClass("SBHTodayViewController");
	Class library = objc_getClass("SBHLibraryViewController");
	cell_visibility_sel = sel_registerName("cellVisibility");
	content_visibility_sel = sel_registerName("contentVisibility");
	show_all_sel = sel_registerName("showAllIcons");
	max_cells_sel = sel_registerName("maximumPrefetchedCellCount");
	set_content_visibility_sel = sel_registerName("setContentVisibility:");
	view_loaded_sel = sel_registerName("isViewLoaded");
	view_sel = sel_registerName("view");
	superview_sel = sel_registerName("superview");
	window_sel = sel_registerName("window");
	list_class = list;

	Method setter = method_with(list, "setVisibleRowRange:", "v", 3);
	Method updater = method_with(today, "_updateVisibleRowRangeForListView:", "v", 3);
	Method layout = method_with(list, "layoutIconsIfNeededWithAnimationType:options:", "v", 4);
	char rtype[64] = {0};
	if (setter) {
		method_getArgumentType(setter, 2, rtype, sizeof(rtype));
	}
	if (setter && updater && layout && strncmp(rtype, "{_NSRange=QQ}", 13) == 0 &&
	    method_with(list, "cellVisibility", "qQ", 2) && method_with(list, "showAllIcons", "v", 2)) {
		set_rows_orig = (range_imp)method_setImplementation(setter, (IMP)set_rows);
		layout_orig = (void (*)(id, SEL, long, unsigned long))method_setImplementation(layout, (IMP)layout_icons);
		today_rows_orig = (void (*)(id, SEL, id))method_setImplementation(updater, (IMP)today_rows);
		note("widget center: all icons shown, no row counting", NULL, NULL);
	} else {
		note("widget center rows not hooked (range type %s)", rtype, NULL);
	}

	Method hide = method_with(list, "hideAllIcons", "v", 2);
	Method gone = method_with(today, "viewDidDisappear:", "v", 3);
	Method icons = method_with(library, "updateIconVisibility", "v", 2);
	Method out = method_with(today, "removeFromParentViewController", "v", 2);
	if (hide && method_with(list, "contentVisibility", "qQ", 2) && method_with(list, "setContentVisibility:", "v", 3)) {
		hide_orig = (void (*)(id, SEL))method_setImplementation(hide, (IMP)hide_icons);
		/* viewDidDisappear: must be the Today view's own, not UIViewController's */
		if (gone && gone != class_getInstanceMethod(class_getSuperclass(today), sel_registerName("viewDidDisappear:"))) {
			today_gone_orig = (void (*)(id, SEL, BOOL))method_setImplementation(gone, (IMP)today_gone);
			note("widget center: stays built when swiped away", NULL, NULL);
			if (out && out != class_getInstanceMethod(class_getSuperclass(today), sel_registerName("removeFromParentViewController"))) {
				today_out_orig = (void (*)(id, SEL))method_setImplementation(out, (IMP)today_out);
			}
		}
		if (icons) {
			library_orig = (void (*)(id, SEL))method_setImplementation(icons, (IMP)library_icons);
			note("App Library: icons stay built", NULL, NULL);
		}
	}

	Method to_window = method_with(list, "willMoveToWindow:", "v", 3), remove = method_with(list, "removeAllIconViews", "v", 2);
	/* the list's own, not UIView's */
	if (to_window && remove && to_window != class_getInstanceMethod(class_getSuperclass(list), sel_registerName("willMoveToWindow:"))) {
		remove_all_orig = (void (*)(id, SEL))method_setImplementation(remove, (IMP)remove_all);
		window_orig = (void (*)(id, SEL, id))method_setImplementation(to_window, (IMP)list_to_window);
		note("widget center: stays built outside the window", NULL, NULL);
	}
	Method forces = method_with(objc_getClass("SBHWidgetStackViewController"), "forcesVisible", "B", 2);
	if (forces && list) {
		forces_orig = (BOOL (*)(id, SEL))method_setImplementation(forces, (IMP)forces_visible);
		note("widgets stay made off screen", NULL, NULL);
	}

	Class host = objc_getClass("CHUISWidgetHostViewController");
	Method modify = method_with(host, "modifySceneSettings:", "v", 3), invalidate = method_with(host, "invalidate", "v", 2);
	Method scroll = method_with(folder, "scrollViewDidScroll:", "v", 3);
	if (modify && invalidate && scroll && method_with(host, "performBatchUpdate:", "v", 3)) {
		batch_sel = sel_registerName("performBatchUpdate:");
		waiting = [NSMutableArray array];
		last_scroll = -1e9;
		modify_orig = (void (*)(id, SEL, id))method_setImplementation(modify, (IMP)modify_scene);
		gone_orig = (void (*)(id, SEL))method_setImplementation(invalidate, (IMP)widget_gone);
		scrolled_orig = (void (*)(id, SEL, id))method_setImplementation(scroll, (IMP)scrolled);
		note("widgets hear of a page's movement when it stands", NULL, NULL);
	}

	bounds_sel = sel_registerName("bounds");
	Method size = method_with(objc_getClass("SBRootFolderView"), "_scrollViewBoundsSize", "{", 2);
	char stype[64] = {0};
	if (size) {
		method_getReturnType(size, stype, sizeof(stype));
	}
	if (size && strncmp(stype, "{CGSize=dd}", 11) == 0) {
		page_size_orig = (size2 (*)(id, SEL))method_setImplementation(size, (IMP)page_size);
		note("page size: worked out once a frame", NULL, NULL);
	}

	Class scene = objc_getClass("_UIScreenBasedWindowScene");
	screen_sel = sel_registerName("screen");
	orientation_sel = sel_registerName("_interfaceOrientation");
	traits_sel = sel_registerName("traitCollection");
	Method settings = scroll ? method_with(scene, "_synthesizedSettings", "@", 2) : NULL;
	if (settings && method_with(scene, "screen", "@", 2) && method_with(objc_getClass("UIScreen"), "_interfaceOrientation", "q", 2) &&
	    method_with(objc_getClass("UIScreen"), "traitCollection", "@", 2)) {
		settings_orig = (id (*)(id, SEL))method_setImplementation(settings, (IMP)scene_settings);
		note("scene settings: made once while a page moves", NULL, NULL);
	}

	Method pages = method_with(folder, "_updateVisibleColumnRangePrefetchingNextIconIfPossible:", "Bv", 3);
	Method effective = method_with(folder, "effectiveMaximumPrefetchedCellCount", "Qq", 2);
	if (pages && effective && max_cells_orig) {
		effective_orig = (count_imp)method_setImplementation(effective, (IMP)effective_cells);
		update_pages_orig = (BOOL (*)(id, SEL, BOOL))method_setImplementation(pages, (IMP)update_pages);
		note("home pages stay built behind an app", NULL, NULL);
	}
}
