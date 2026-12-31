/*
 * relish-storaged: Settings > General > iPhone Storage. Stands in for Apple's spaceattributiond, which launchd leaves out on this phone (its job asks for a device
 * tree entry, "filesystems: e-apfs", that ours has not), so that the page counted for ever. Apple's would be wrong here anyway: it takes iOS, the apps and their
 * data to lie on volumes of their own; here all is one volume, HFS+ on the 7 Pro. This speaks its protocol (SpaceAttribution.framework) and measures by itself:
 *   an app        its bundle, its containers (with those of its extensions and its app groups), and the folders /System/Library/SpaceAttribution names for it
 *   iOS           everything outside /private/var, and the apps of /Applications that the Home Screen does not show; kept for a day (STATE)
 *   System Data   what is left of the used space
 * launchd starts it when Settings asks (job com.apple.spaceattributiond; ProjectRelish scripts/ios/storage-install.sh).
 *   relish-storaged                the service
 *   relish-storaged print [ROOT]   measure and print; nothing else
 * MIT.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fts.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#define STATE "/private/var/local/relish-storage.plist"
#define DAY 86400
typedef unsigned long long u64;

static NSString *root = @"";	/* for tests */
static void say(NSString *f, ...) NS_FORMAT_FUNCTION(1, 2);
static void say(NSString *f, ...)
{
	va_list a; va_start(a, f);
	NSString *s = [[NSString alloc] initWithFormat:f arguments:a];
	va_end(a);
	char t[32]; time_t n = time(NULL); struct tm m;
	strftime(t, sizeof(t), "%m-%d %H:%M:%S", localtime_r(&n, &m));
	fprintf(stderr, "%s %s\n", t, s.UTF8String);
}

/* ---------------------------------------------------------------- measuring */
/* what PATH takes on the disk, without what is mounted below it and without SKIP (whole paths); a file with several names counts once */
static u64 size_of(NSString *path, NSSet<NSString *> *skip, u64 *files)
{
	char *p[2] = { strdup([root stringByAppendingString:path].fileSystemRepresentation), NULL };
	FTS *f = fts_open(p, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
	u64 sum = 0;
	NSMutableSet *seen = nil;
	for (FTSENT *e; f != NULL && (e = fts_read(f)) != NULL; ) {
		if (e->fts_info == FTS_DP || e->fts_info == FTS_NS || e->fts_info == FTS_ERR || e->fts_info == FTS_DNR)
			continue;
		if (e->fts_info == FTS_D && skip != nil && e->fts_level <= 3) {
			@autoreleasepool {
				if ([skip containsObject:[@(e->fts_path) substringFromIndex:root.length]]) {
					fts_set(f, e, FTS_SKIP);
					continue;
				}
			}
		}
		if (e->fts_info != FTS_D && e->fts_statp->st_nlink > 1) {
			@autoreleasepool {
				NSNumber *i = @((u64)e->fts_statp->st_ino);
				if (seen == nil) seen = [NSMutableSet set];
				if ([seen containsObject:i]) continue;
				[seen addObject:i];
			}
		}
		sum += (u64)e->fts_statp->st_blocks * 512;
		if (files) ++*files;
	}
	if (f) fts_close(f);
	free(p[0]);
	return sum;
}

static NSArray<NSString *> *names(NSString *dir)
{
	return [[NSFileManager.defaultManager contentsOfDirectoryAtPath:[root stringByAppendingString:dir] error:NULL] sortedArrayUsingSelector:@selector(compare:)] ?: @[];
}

static NSDictionary *plist(NSString *path)
{
	NSData *d = [NSData dataWithContentsOfFile:[root stringByAppendingString:path]];
	id p = d ? [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:NULL] : nil;
	return [p isKindOfClass:NSDictionary.class] ? p : nil;
}

static NSArray *strings(id v)
{
	NSMutableArray *r = [NSMutableArray array];
	if ([v isKindOfClass:NSArray.class])
		for (id s in v) if ([s isKindOfClass:NSString.class]) [r addObject:s];
	return r;
}

@interface App : NSObject
@property NSString *bid, *bundle;
@property BOOL shown;
@property NSMutableArray<NSString *> *data;	/* folders */
@property u64 fixed, docs;
@end
@implementation App
@end

/* the apps on the phone: those of /Applications and those installed as a user's */
static NSMutableDictionary<NSString *, App *> *find_apps(void)
{
	NSMutableDictionary *r = [NSMutableDictionary dictionary];
	NSMutableArray *dirs = [NSMutableArray arrayWithObject:@"/Applications"];
	for (NSString *u in names(@"/private/var/containers/Bundle/Application"))
		[dirs addObject:[@"/private/var/containers/Bundle/Application/" stringByAppendingString:u]];
	for (NSString *d in dirs) for (NSString *n in names(d)) {
		if (![n hasSuffix:@".app"]) continue;
		NSString *b = [d stringByAppendingFormat:@"/%@", n];
		NSDictionary *i = plist([b stringByAppendingString:@"/Info.plist"]);
		NSString *bid = i[@"CFBundleIdentifier"];
		if (![bid isKindOfClass:NSString.class] || r[bid.lowercaseString]) continue;
		App *a = [App new];
		a.bid = bid;
		a.bundle = b;
		a.data = [NSMutableArray array];
		id no = i[@"LSApplicationLaunchProhibited"];
		a.shown = ![strings(i[@"SBAppTags"]) containsObject:@"hidden"] && !([no respondsToSelector:@selector(boolValue)] && [no boolValue]);
		r[bid.lowercaseString] = a;
	}
	return r;
}

/* whose is "com.maker.app.extension" (an extension) or "group.com.maker.app" (GROUP)? The app whose name begins it; for a group also the one with the longest common
 * beginning, of three parts or more, or of two (com.maker) if it is that maker's only app */
static App *owner(NSDictionary<NSString *, App *> *apps, NSString *name, BOOL group)
{
	NSString *n = name.lowercaseString;
	for (NSString *t = n; t.length; t = [t rangeOfString:@"."].length ? [t substringToIndex:[t rangeOfString:@"." options:NSBackwardsSearch].location] : @"")
		if (apps[t]) return apps[t];
	if (!group) return nil;
	NSArray *w = [n componentsSeparatedByString:@"."];
	NSUInteger from = 0;	/* "group.", "TEAMID1234.", "TEAMID1234.group." */
	while (from < 2 && from + 1 < w.count && ([w[from] isEqual:@"group"] || [w[from] length] == 10)) from++;
	if (from) {
		App *a = owner(apps, [[w subarrayWithRange:NSMakeRange(from, w.count - from)] componentsJoinedByString:@"."], NO);
		if (a) return a;
	}
	App *best = nil;
	NSUInteger most = 0, same = 0;
	for (NSString *k in [apps.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
		NSArray *q = [k componentsSeparatedByString:@"."];
		NSUInteger c = 0;
		while (c < q.count && from + c < w.count && [q[c] isEqual:w[from + c]]) c++;
		if (c > most) { most = c; same = 1; best = apps[k]; }
		else if (c == most) same++;
	}
	if (best == nil || most < 2 || [best.bid.lowercaseString hasPrefix:@"com.apple."] || (most == 2 && same > 1)) return nil;
	return best;
}

static void find_data(NSDictionary<NSString *, App *> *apps)
{
	NSString *C = @"/private/var/mobile/Containers/";
	for (NSString *kind in @[@"Data/Application", @"Data/PluginKitPlugin", @"Shared/AppGroup"]) {
		NSString *d = [C stringByAppendingString:kind];
		for (NSString *u in names(d)) @autoreleasepool {
			NSString *c = [d stringByAppendingFormat:@"/%@", u];
			NSString *id_ = plist([c stringByAppendingString:@"/.com.apple.mobile_container_manager.metadata.plist"])[@"MCMMetadataIdentifier"];
			if ([id_ isKindOfClass:NSString.class])
				[owner(apps, id_, [kind hasPrefix:@"Shared"]).data addObject:c];
		}
	}
	/* Photos, Messages, Mail and the like keep their things elsewhere; iOS has lists of where */
	NSString *L = @"/System/Library/SpaceAttribution";
	for (NSString *n in names(L)) {
		NSDictionary *p = plist([L stringByAppendingFormat:@"/%@", n]);
		id who = p[@"SPACE_ATTRIBUTION_OWNER"];
		App *a = [who isKindOfClass:NSString.class] ? apps[[who lowercaseString]] : nil;
		if (a == nil) continue;
		for (NSString *q in [strings(p[@"SPACE_ATTRIBUTION_PATHS"]) arrayByAddingObjectsFromArray:strings(p[@"SPACE_ATTRIBUTION_SHARED"])]) {
			NSString *t = q;
			if ([t hasPrefix:@"~/"]) t = [@"/private/var/mobile" stringByAppendingString:[t substringFromIndex:1]];
			if (![t hasPrefix:@"/"]) t = [@"/" stringByAppendingString:t];
			if ([t hasPrefix:@"/var/"] || [t hasPrefix:@"/tmp/"]) t = [@"/private" stringByAppendingString:t];
			while (t.length > 1 && [t hasSuffix:@"/"]) t = [t substringToIndex:t.length - 1];
			BOOL in = ![t hasPrefix:@"/private/var/"] || [t hasPrefix:C];
			for (App *o in apps.allValues) for (NSString *h in o.data)
				if ([t isEqual:h] || [t hasPrefix:[h stringByAppendingString:@"/"]]) in = YES;	/* counted already */
			if (!in) [a.data addObject:t];
		}
	}
}

@interface Sizes : NSObject
@property NSArray<App *> *apps;
@property u64 used, capacity, system, rest;
@property BOOL last;	/* no better one is coming */
@end
@implementation Sizes
@end

static NSString *build(void) { return [plist(@"/System/Library/CoreServices/SystemVersion.plist")[@"ProductBuildVersion"] description] ?: @"?"; }

/* iOS itself: slow (some 100000 files), and it does not change */
static u64 measure_system(void)
{
	u64 files = 0;
	NSDate *t = [NSDate date];
	u64 s = size_of(@"/", [NSSet setWithObjects:@"/private/var", @"/Applications", nil], &files);
	say(@"iOS: %.2f GB in %llu files, %.1f s", s / 1e9, files, -t.timeIntervalSinceNow);
	if (s) [@{ @"build": build(), @"size": @(s), @"at": @((long long)time(NULL)) } writeToFile:[root stringByAppendingString:@STATE] atomically:YES];
	return s;
}

/* EACH gets the sizes: at once with the remembered size of iOS, where there is one, and again when that was measured anew */
static void measure(void (^each)(Sizes *))
{
	NSDate *start = [NSDate date];
	NSMutableDictionary<NSString *, App *> *apps = find_apps();
	find_data(apps);
	NSArray<App *> *all = [apps.allValues sortedArrayUsingComparator:^NSComparisonResult(App *a, App *b) { return [a.bid compare:b.bid]; }];
	dispatch_apply(all.count, dispatch_get_global_queue(0, 0), ^(size_t i) {
		@autoreleasepool {
			App *a = all[i];
			a.fixed = size_of(a.bundle, nil, NULL);
			for (NSString *d in a.data) a.docs += size_of(d, nil, NULL);
		}
	});
	NSMutableArray *shown = [NSMutableArray array];
	u64 sum = 0, hidden = 0;
	for (App *a in all) {
		if (a.shown) { [shown addObject:a]; sum += a.fixed + a.docs; }
		else if ([a.bundle hasPrefix:@"/Applications/"]) hidden += a.fixed;
	}
	say(@"%lu apps, %lu of them on the Home Screen: %.2f GB, %.1f s", (unsigned long)all.count, (unsigned long)shown.count, sum / 1e9, -start.timeIntervalSinceNow);
	void (^give)(u64, BOOL) = ^(u64 system, BOOL last) {
		struct statvfs v = { 0 };
		statvfs([root stringByAppendingString:@"/"].fileSystemRepresentation, &v);
		Sizes *s = [Sizes new];
		s.apps = shown;
		s.capacity = (u64)v.f_blocks * v.f_frsize;
		s.used = (u64)(v.f_blocks - v.f_bavail) * v.f_frsize;
		s.system = system + hidden;
		s.rest = s.used > sum + s.system ? s.used - sum - s.system : 0;
		s.last = last;
		say(@"used %.2f of %.2f GB: apps %.2f, iOS %.2f, System Data %.2f%s", s.used / 1e9, s.capacity / 1e9, sum / 1e9, s.system / 1e9, s.rest / 1e9, last ? "" : " (iOS from before)");
		each(s);
	};
	NSDictionary *was = plist(@STATE);
	BOOL known = [was[@"build"] isEqual:build()] && [was[@"size"] respondsToSelector:@selector(unsignedLongLongValue)];
	long long age = time(NULL) - [was[@"at"] longLongValue];
	if (known && age >= 0 && age < DAY) { give([was[@"size"] unsignedLongLongValue], YES); return; }
	if (known) give([was[@"size"] unsignedLongLongValue], NO);
	give(measure_system(), YES);
}

/* ---------------------------------------------------------------- the service: SpaceAttribution.framework's two protocols (iOS 27.2), every method, as NSXPC wants it */
@class SAAppSizerResults, SAURLSizerResults, SAVolumeSizeInfo;
@protocol SAReplyProtocol
- (void)callAppSizerHandlerWithResults:(SAAppSizerResults *)r error:(NSError *)e withHandlerResultBlock:(void (^)(BOOL done))b;
- (void)callURLSizerHandlerWithResults:(SAURLSizerResults *)r error:(NSError *)e withHandlerResultsBlock:(void (^)(BOOL done))b;
@end
@protocol SpaceAttribProtocol
- (void)pingWithReply:(void (^)(NSString *, NSError *))r;
- (void)runAppSizer:(void (^)(NSError *))r;
- (void)runAppSizerWithScanOptions:(NSUInteger)o reply:(void (^)(NSError *))r;
- (void)addAppSizerHandler:(id<SAReplyProtocol>)h reply:(void (^)(NSUUID *))r;
- (void)addURLSizerHandler:(id<SAReplyProtocol>)h withURLs:(NSArray *)u reply:(void (^)(NSUUID *))r;
- (void)removeAppSizerHandler:(NSUUID *)i;
- (void)runURLSizerWithID:(NSUUID *)i reply:(void (^)(NSError *))r;
- (void)removeURLSizerHandler:(NSUUID *)i;
- (void)registerPaths:(NSArray *)p reply:(void (^)(NSError *))r;
- (void)unregisterPaths:(NSArray *)p reply:(void (^)(NSError *))r;
- (void)getAppPaths:(NSURL *)u options:(int)o reply:(void (^)(NSArray *, NSError *))r;
- (void)runAppSizerWithHandler:(id<SAReplyProtocol>)h options:(NSUInteger)o reply:(void (^)(NSError *))r;
- (void)getPurgeableInfo:(NSURL *)u options:(NSUInteger)o reply:(void (^)(NSDictionary *, NSError *))r;
- (void)computeSizeOfSystemVolume:(void (^)(SAVolumeSizeInfo *, NSError *))r;
- (void)setAppSizerResultsFilteringOptionsToDefaultWithReply:(void (^)(NSError *))r;
- (void)disableAppSizerResultsFilteringWithReply:(void (^)(NSError *))r;
- (void)setForceTelemetry:(void (^)(NSError *))r;
- (void)setForceSDAAbort:(void (^)(NSError *))r;
- (void)adjustDenomAgeBy:(NSUInteger)n reply:(void (^)(NSError *))r;
- (void)computeSizeOfVolumeAtURL:(NSURL *)u options:(NSUInteger)o completionHandler:(void (^)(SAVolumeSizeInfo *, NSError *))r;
- (void)setForceTTR:(BOOL)b reply:(void (^)(NSError *))r;
- (void)setEnableTTR:(BOOL)b reply:(void (^)(NSError *))r;
- (void)setAppSizerMaxRerunTimeout:(unsigned)t reply:(void (^)(NSError *))r;
- (void)getLastTelemetryData:(void (^)(NSDictionary *, NSError *))r;
- (void)importFromPlist:(NSString *)p reply:(void (^)(NSError *))r;
- (void)clearLastTelemetryData:(void (^)(NSError *))r;
- (void)setAppPathListPathOnDisk:(NSString *)p reply:(void (^)(NSError *))r;
- (void)setAppPathListPathOnDisktoDefaultWithReply:(void (^)(NSError *))r;
@end

#ifndef NO_SERVICE
/* the framework's classes, found when it is loaded */
@protocol Fields
- (void)setFixedSize:(u64)v;
- (void)setDataSize:(u64)v;
- (void)setPhysicalSize:(u64)v;
- (void)setAppData:(NSDictionary *)d;	/* NSSet of bundle identifiers -> SAAppSize */
- (void)setDiskUsed:(u64)v;
- (void)setDiskCapacity:(u64)v;
- (void)setStatus:(NSInteger)v;	/* 1: more is coming */
- (void)setTime:(NSInteger)v;
- (void)setUsed:(u64)v;
- (void)setCapacity:(u64)v;
- (void)addURL:(NSURL *)u withSizeInfo:(id)s;
@end
@interface NSObject (URLSize)
+ (id)newWithSize:(u64)v;
@end
static id make(NSString *cls) { return [NSClassFromString(cls) new]; }

static id app_size(u64 fixed, u64 data)
{
	id<Fields> s = make(@"SAAppSize");
	[s setFixedSize:fixed];
	[s setDataSize:data];
	[s setPhysicalSize:fixed + data];
	return s;
}

static SAAppSizerResults *results(Sizes *s)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	for (App *a in s.apps) d[[NSSet setWithObject:a.bid]] = app_size(a.fixed, a.docs);
	d[[NSSet setWithObject:@"com.apple.fakeapp.System"]] = app_size(0, s.system);
	d[[NSSet setWithObject:@"com.apple.fakeapp.SystemData"]] = app_size(0, s.rest);
	id<Fields> r = make(@"SAAppSizerResults");
	[r setAppData:d];
	[r setDiskUsed:s.used];
	[r setDiskCapacity:s.capacity];
	[r setStatus:s.last ? 0 : 1];
	[r setTime:time(NULL)];
	return (SAAppSizerResults *)r;
}

static dispatch_queue_t work;		/* one measurement at a time */
static Sizes *recent;			/* on it */
static NSDate *recent_at;

@interface Peer : NSObject <SpaceAttribProtocol>	/* one connection */
@property NSMutableDictionary<NSUUID *, id> *apps, *urls;	/* handlers; [handler, URLs] */
@property (weak) NSXPCConnection *conn;
@end
@implementation Peer
- (instancetype)init
{
	if ((self = [super init])) { _apps = [NSMutableDictionary dictionary]; _urls = [NSMutableDictionary dictionary]; }
	return self;
}

- (void)give:(Sizes *)s to:(id<SAReplyProtocol>)h key:(NSUUID *)k
{
	__weak Peer *me = self;
	[h callAppSizerHandlerWithResults:results(s) error:nil withHandlerResultBlock:^(BOOL done) {
		Peer *p = me;
		if (done && k && p) @synchronized (p) { [p.apps removeObjectForKey:k]; }
	}];
}

- (void)give:(Sizes *)s
{
	NSDictionary *now;
	@synchronized (self) { now = [self.apps copy]; }
	for (NSUUID *k in now) [self give:s to:now[k] key:k];
}

- (void)run:(void (^)(Sizes *))each reply:(void (^)(NSError *))r
{
	dispatch_async(work, ^{ @autoreleasepool {
		if (recent != nil && -recent_at.timeIntervalSinceNow < 15) each(recent);
		else measure(^(Sizes *s) {
			if (s.last) { recent = s; recent_at = [NSDate date]; }
			each(s);
		});
		r(nil);
	} });
}

- (void)pingWithReply:(void (^)(NSString *, NSError *))r { r(@"relish-storaged", nil); }
- (void)runAppSizer:(void (^)(NSError *))r { [self runAppSizerWithScanOptions:0 reply:r]; }
- (void)runAppSizerWithScanOptions:(NSUInteger)o reply:(void (^)(NSError *))r
{
	say(@"asked by pid %d (%s)", self.conn.processIdentifier, "all apps");
	[self run:^(Sizes *s) { [self give:s]; } reply:r];
}
- (void)runAppSizerWithHandler:(id<SAReplyProtocol>)h options:(NSUInteger)o reply:(void (^)(NSError *))r
{
	[self run:^(Sizes *s) { [self give:s to:h key:nil]; } reply:r];
}
- (void)addAppSizerHandler:(id<SAReplyProtocol>)h reply:(void (^)(NSUUID *))r
{
	NSUUID *k = [NSUUID UUID];
	if (h) @synchronized (self) { self.apps[k] = h; }
	r(k);
}
- (void)removeAppSizerHandler:(NSUUID *)i { if (i) @synchronized (self) { [self.apps removeObjectForKey:i]; } }
- (void)addURLSizerHandler:(id<SAReplyProtocol>)h withURLs:(NSArray *)u reply:(void (^)(NSUUID *))r
{
	NSUUID *k = [NSUUID UUID];
	if (h) @synchronized (self) { self.urls[k] = @[h, u ?: @[]]; }
	r(k);
}
- (void)removeURLSizerHandler:(NSUUID *)i { if (i) @synchronized (self) { [self.urls removeObjectForKey:i]; } }
- (void)runURLSizerWithID:(NSUUID *)i reply:(void (^)(NSError *))r
{
	NSArray *e = nil;
	if (i) @synchronized (self) { e = self.urls[i]; }
	if (e == nil) { r([NSError errorWithDomain:NSPOSIXErrorDomain code:ENOENT userInfo:nil]); return; }
	dispatch_async(dispatch_get_global_queue(0, 0), ^{ @autoreleasepool {
		id<Fields> out = make(@"SAURLSizerResults");
		for (NSURL *u in e[1])
			if ([u isKindOfClass:NSURL.class] && u.isFileURL)
				[out addURL:u withSizeInfo:[NSClassFromString(@"SAURLSize") newWithSize:size_of(u.path, nil, NULL)]];
		[(id<SAReplyProtocol>)e[0] callURLSizerHandlerWithResults:(SAURLSizerResults *)out error:nil withHandlerResultsBlock:^(BOOL done) {
			if (done) [self removeURLSizerHandler:i];
		}];
		r(nil);
	} });
}
- (void)computeSizeOfSystemVolume:(void (^)(SAVolumeSizeInfo *, NSError *))r
{
	__block BOOL told = NO;
	[self run:^(Sizes *s) {
		if (told) return;
		told = YES;
		id<Fields> v = make(@"SAVolumeSizeInfo");
		[v setUsed:s.system];
		[v setCapacity:s.capacity];
		r((SAVolumeSizeInfo *)v, nil);
	} reply:^(NSError *e) { }];
}
- (void)computeSizeOfVolumeAtURL:(NSURL *)u options:(NSUInteger)o completionHandler:(void (^)(SAVolumeSizeInfo *, NSError *))r
{
	struct statvfs f;
	if (u.path == nil || statvfs(u.path.fileSystemRepresentation, &f) != 0) { r(nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:u.path ? errno : EINVAL userInfo:nil]); return; }
	id<Fields> v = make(@"SAVolumeSizeInfo");
	[v setUsed:(u64)(f.f_blocks - f.f_bavail) * f.f_frsize];
	[v setCapacity:(u64)f.f_blocks * f.f_frsize];
	r((SAVolumeSizeInfo *)v, nil);
}
/* nothing here is purgeable by name, and telemetry goes nowhere */
- (void)getPurgeableInfo:(NSURL *)u options:(NSUInteger)o reply:(void (^)(NSDictionary *, NSError *))r { r(@{}, nil); }
- (void)getAppPaths:(NSURL *)u options:(int)o reply:(void (^)(NSArray *, NSError *))r { r(@[], nil); }
- (void)getLastTelemetryData:(void (^)(NSDictionary *, NSError *))r { r(@{}, nil); }
- (void)registerPaths:(NSArray *)p reply:(void (^)(NSError *))r { r(nil); }
- (void)unregisterPaths:(NSArray *)p reply:(void (^)(NSError *))r { r(nil); }
- (void)setAppSizerResultsFilteringOptionsToDefaultWithReply:(void (^)(NSError *))r { r(nil); }
- (void)disableAppSizerResultsFilteringWithReply:(void (^)(NSError *))r { r(nil); }
- (void)setForceTelemetry:(void (^)(NSError *))r { r(nil); }
- (void)setForceSDAAbort:(void (^)(NSError *))r { r(nil); }
- (void)adjustDenomAgeBy:(NSUInteger)n reply:(void (^)(NSError *))r { r(nil); }
- (void)setForceTTR:(BOOL)b reply:(void (^)(NSError *))r { r(nil); }
- (void)setEnableTTR:(BOOL)b reply:(void (^)(NSError *))r { r(nil); }
- (void)setAppSizerMaxRerunTimeout:(unsigned)t reply:(void (^)(NSError *))r { r(nil); }
- (void)importFromPlist:(NSString *)p reply:(void (^)(NSError *))r { r(nil); }
- (void)clearLastTelemetryData:(void (^)(NSError *))r { r(nil); }
- (void)setAppPathListPathOnDisk:(NSString *)p reply:(void (^)(NSError *))r { r(nil); }
- (void)setAppPathListPathOnDisktoDefaultWithReply:(void (^)(NSError *))r { r(nil); }
@end

@protocol ByName	/* iOS has it, only the SDK's header says it has not */
- (instancetype)initWithMachServiceName:(NSString *)n;
@end
@interface Door : NSObject <NSXPCListenerDelegate>
@end
@implementation Door
- (BOOL)listener:(NSXPCListener *)l shouldAcceptNewConnection:(NSXPCConnection *)c
{
	NSXPCInterface *i = [NSXPCInterface interfaceWithProtocol:@protocol(SpaceAttribProtocol)], *back = [NSXPCInterface interfaceWithProtocol:@protocol(SAReplyProtocol)];
	[i setInterface:back forSelector:@selector(addAppSizerHandler:reply:) argumentIndex:0 ofReply:NO];
	[i setInterface:back forSelector:@selector(addURLSizerHandler:withURLs:reply:) argumentIndex:0 ofReply:NO];
	[i setInterface:back forSelector:@selector(runAppSizerWithHandler:options:reply:) argumentIndex:0 ofReply:NO];
	[i setClasses:[NSSet setWithObjects:NSArray.class, NSURL.class, nil] forSelector:@selector(addURLSizerHandler:withURLs:reply:) argumentIndex:1 ofReply:NO];
	NSSet *paths = [NSSet setWithObjects:NSArray.class, NSClassFromString(@"SAPathInfo"), nil];
	[i setClasses:paths forSelector:@selector(registerPaths:reply:) argumentIndex:0 ofReply:NO];
	[i setClasses:paths forSelector:@selector(unregisterPaths:reply:) argumentIndex:0 ofReply:NO];
	Peer *p = [Peer new];
	p.conn = c;
	c.exportedInterface = i;
	c.exportedObject = p;
	[c resume];
	return YES;
}
@end
#endif

static void print(Sizes *s)
{
	for (App *a in [s.apps sortedArrayUsingComparator:^NSComparisonResult(App *a, App *b) { return a.fixed + a.docs < b.fixed + b.docs ? NSOrderedDescending : NSOrderedAscending; }])
		printf("%10.1f MB app %10.1f MB data  %s (%lu)\n", a.fixed / 1e6, a.docs / 1e6, a.bid.UTF8String, (unsigned long)a.data.count);
	printf("%10.1f MB iOS\n%10.1f MB System Data\n%10.1f MB used of %.1f\n", s.system / 1e6, s.rest / 1e6, s.used / 1e6, s.capacity / 1e6);
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stderr, NULL, _IOLBF, 0);
		if (argc > 1) {
			if (strcmp(argv[1], "print")) { fprintf(stderr, "usage: relish-storaged [print [ROOT]]\n"); return 2; }
			if (argc > 2) root = @(argv[2]);
			measure(^(Sizes *s) { if (s.last) print(s); });
			return 0;
		}
#ifndef NO_SERVICE
		if (dlopen("/System/Library/PrivateFrameworks/SpaceAttribution.framework/SpaceAttribution", RTLD_NOW) == NULL || make(@"SAAppSizerResults") == nil || make(@"SAAppSize") == nil) {
			say(@"no SpaceAttribution.framework: %s", dlerror() ?: "its classes are missing");
			return 1;
		}
		work = dispatch_queue_create("storage", DISPATCH_QUEUE_SERIAL);
		static Door *door;
		static NSMutableArray *open;
		door = [Door new];
		open = [NSMutableArray array];
		for (NSString *n in @[@"com.apple.spaceattributiond", @"com.apple.spaceattributiond.public"]) {
			NSXPCListener *l = (NSXPCListener *)[(id<ByName>)[NSXPCListener alloc] initWithMachServiceName:n];
			l.delegate = door;
			[l resume];
			[open addObject:l];
		}
		say(@"ready");
		dispatch_main();
#endif
	}
	return 0;
}
