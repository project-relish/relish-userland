/*
 * sbkeep.dylib (2026-12-07): no home-screen stutter from SpringBoard building pages mid-swipe. Loaded into
 * SpringBoard (an LC_LOAD_DYLIB in its executable: tools/sbkeep-install.sh).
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
 * it is swiped in and out: 4. a row range set from there is widened to every row of the list (its grid size), so the
 * Today view's widgets stay built; done once, later updates find the range unchanged and return at once.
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

static Method
method_with(Class cls, const char *sel, char ret, unsigned args)
{
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(sel)) : NULL;
	if (m == NULL) {
		note("%s: not found, not hooked", sel, NULL);
		return NULL;
	}
	char type[16] = {0};
	method_getReturnType(m, type, sizeof(type));
	if (type[0] != ret || method_getNumberOfArguments(m) != args) {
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
static __thread int in_today;
static SEL grid_size_sel, visible_rows_sel;

static void
today_rows(id self, SEL sel, id list)
{
	in_today++;
	today_rows_orig(self, sel, list);
	in_today--;
}

static void
set_rows(id self, SEL sel, row_range range)
{
	if (in_today > 0) {
		uint32_t grid = ((uint32_t (*)(id, SEL))objc_msgSend)(self, grid_size_sel);
		unsigned long rows = grid >> 16;
		row_range all = { 0, rows ? rows : 512 };
		row_range now = ((row_range (*)(id, SEL))objc_msgSend)(self, visible_rows_sel);
		if (now.location == all.location && now.length == all.length) {
			return;
		}
		range = all;
	}
	set_rows_orig(self, sel, range);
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
	Method m = method_with(folder, "maximumPrefetchedCellCount", 'Q', 2);
	if (m == NULL) {
		m = method_with(folder, "maximumPrefetchedCellCount", 'q', 2);
	}
	if (m) {
		max_cells_orig = (count_imp)method_setImplementation(m, (IMP)max_cells);
		note("maximumPrefetchedCellCount x16: pages stay built", NULL, NULL);
	}
	m = method_with(folder, "allowsPrefetchingIconsWhileSettled", 'B', 2);
	if (m) {
		method_setImplementation(m, (IMP)yes);
		note("allowsPrefetchingIconsWhileSettled = YES: pages built while the screen is still", NULL, NULL);
	}
	is_scrolling = sel_registerName("isScrolling");
	m = class_getInstanceMethod(folder, is_scrolling) ? method_with(folder, "_updateCycleIdleUntil:", 'v', 3) : NULL;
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
	grid_size_sel = sel_registerName("gridSizeForCurrentOrientation");
	visible_rows_sel = sel_registerName("visibleRowRange");
	Method setter = method_with(list, "setVisibleRowRange:", 'v', 3);
	Method updater = method_with(today, "_updateVisibleRowRangeForListView:", 'v', 3);
	char rtype[64] = {0}, gtype[16] = {0};
	if (setter) {
		method_getArgumentType(setter, 2, rtype, sizeof(rtype));
	}
	Method grid = list ? class_getInstanceMethod(list, grid_size_sel) : NULL;
	if (grid) {
		method_getReturnType(grid, gtype, sizeof(gtype));
	}
	if (setter && updater && strncmp(rtype, "{_NSRange=QQ}", 13) == 0 && list &&
	    class_getInstanceMethod(list, visible_rows_sel) && grid && (gtype[0] == 'I' || gtype[0] == '{')) {
		set_rows_orig = (range_imp)method_setImplementation(setter, (IMP)set_rows);
		today_rows_orig = (void (*)(id, SEL, id))method_setImplementation(updater, (IMP)today_rows);
		note("widget center: every row kept built (grid type %s)", gtype, NULL);
	} else {
		note("widget center rows not hooked (range type %s, grid type %s)", rtype, gtype);
	}
}
