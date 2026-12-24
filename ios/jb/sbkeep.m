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
static count_imp effective_orig;
static BOOL (*update_pages_orig)(id, SEL, BOOL);
static __thread int in_today, rows_unchanged, in_today_gone, in_library, in_update_pages;
static SEL cell_visibility_sel, content_visibility_sel, show_all_sel, max_cells_sel;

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
library_icons(id self, SEL sel)
{
	in_library++;
	library_orig(self, sel);
	in_library--;
}

static void
hide_icons(id self, SEL sel)
{
	if (in_library > 0 || (in_today_gone > 0 && get_long(self, content_visibility_sel) == HIDDEN)) {
		return;
	}
	hide_orig(self, sel);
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
	if (hide && method_with(list, "contentVisibility", "qQ", 2)) {
		hide_orig = (void (*)(id, SEL))method_setImplementation(hide, (IMP)hide_icons);
		/* viewDidDisappear: must be the Today view's own, not UIViewController's */
		if (gone && gone != class_getInstanceMethod(class_getSuperclass(today), sel_registerName("viewDidDisappear:"))) {
			today_gone_orig = (void (*)(id, SEL, BOOL))method_setImplementation(gone, (IMP)today_gone);
			note("widget center: stays built when swiped away", NULL, NULL);
		}
		if (icons) {
			library_orig = (void (*)(id, SEL))method_setImplementation(icons, (IMP)library_icons);
			note("App Library: icons stay built", NULL, NULL);
		}
	}

	Method pages = method_with(folder, "_updateVisibleColumnRangePrefetchingNextIconIfPossible:", "Bv", 3);
	Method effective = method_with(folder, "effectiveMaximumPrefetchedCellCount", "Qq", 2);
	if (pages && effective && max_cells_orig) {
		effective_orig = (count_imp)method_setImplementation(effective, (IMP)effective_cells);
		update_pages_orig = (BOOL (*)(id, SEL, BOOL))method_setImplementation(pages, (IMP)update_pages);
		note("home pages stay built behind an app", NULL, NULL);
	}
}
