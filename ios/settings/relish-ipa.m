/*
 * relish-ipa: installs apps from IPA files without a Mac, for the Relish app (settings/apps.m asks relish-settingsd, which runs this as root).
 *   relish-ipa look FILE.ipa               what it is, and whether it can run here
 *   relish-ipa install MEMORY JIT FILE.ipa   MEMORY and JIT are 0 or 1
 *   relish-ipa list                        the apps in /Applications that are not Apple's
 *   relish-ipa set MEMORY JIT BUNDLEID     the two switches of an installed app
 *   relish-ipa remove BUNDLEID             only what this installed; the data of an app in /Applications stays, a user app's goes with it
 *   relish-ipa install-system MEMORY JIT FILE.ipa   the same, but as a system app: it stays in /Applications
 *   relish-ipa user BUNDLEID               an app this installed as a system app becomes a user app
 *   relish-ipa system BUNDLEID             the other way
 * Lines on stdout are the answer, the last one "ok" or "error WHY"; "progress PERCENT WHAT" on the way. What happened goes to stderr.
 *
 * iOS's installd wants an APFS /private/var and Apple's signatures to install, so an app goes to /Applications first, like the system's own:
 * LaunchServices takes it from there (lsreg). Then it becomes a user's app, which the Home Screen can delete: the container service makes
 * a folder for it (/private/var/containers/Bundle/Application/UUID), the app moves there, and LaunchServices asks installd what user apps
 * there are. When a step of that fails the app goes back to /Applications and works from there. Unpacked and signed beside it first, then moved into place whole; the old version is deleted last.
 * Every program in the app is signed anew, ad hoc (machosign.c). The main one and extensions keep their own entitlements (from embedded.mobileprovision, else
 * from the signature), made to fit as scripts/ios/resign-app.sh does.
 * The switches: Memory = Apple's increased-memory-limit and extended-virtual-addressing. JIT = org.relish.jit, for which the kernel starts the app as if
 * a debugger were attached (xnu sweet_amfi.c, relish100), and dynamic-codesigning, which some apps look for.
 * Apps still encrypted by the App Store are refused. MIT.
 */
#import <Foundation/Foundation.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <locale.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "machosign.h"

/* the system's libarchive; its header is not in the SDK */
struct archive;
struct archive_entry;
#define ARCHIVE_OK	0
#define ARCHIVE_EOF	1
#define ARCHIVE_WARN	(-20)
#define EXTRACT_UNLINK	0x0010
#define EXTRACT_SAFE	(0x0100 | 0x0200 | 0x10000)	/* no way out through links, .. or absolute paths */
extern struct archive *archive_read_new(void);
extern int archive_read_support_format_zip(struct archive *);
extern int archive_read_open_fd(struct archive *, int, size_t);
extern int archive_read_next_header(struct archive *, struct archive_entry **);
extern int archive_read_extract(struct archive *, struct archive_entry *, int);
extern ssize_t archive_read_data(struct archive *, void *, size_t);
extern int archive_read_free(struct archive *);
extern const char *archive_error_string(struct archive *);
extern const char *archive_entry_pathname(struct archive_entry *);
extern const char *archive_entry_pathname_utf8(struct archive_entry *);
extern void archive_entry_set_pathname(struct archive_entry *, const char *);
extern const char *archive_entry_hardlink(struct archive_entry *);
extern const char *archive_entry_symlink(struct archive_entry *);
extern int64_t archive_entry_size(struct archive_entry *);
extern mode_t archive_entry_filetype(struct archive_entry *);
extern void archive_entry_set_perm(struct archive_entry *, mode_t);

int proc_listallpids(void *buffer, int size);
int proc_pidpath(int pid, void *buffer, uint32_t size);

#ifndef APPS			/* a test build has its own */
#define APPS @"/Applications"
#define RECORDS @"/private/var/local/relish-apps"
#define LSREG "/var/local/bin/lsreg"
#endif

#ifndef USERS
#define USERS @"/private/var/containers/Bundle/Application"
#define INSTALLD_LOG @"/private/var/installd/Library/Logs/MobileInstallation/mobile_installation.log.0"
#endif

static NSString *const kMemory = @"com.apple.developer.kernel.increased-memory-limit";
static NSString *const kSpace = @"com.apple.developer.kernel.extended-virtual-addressing";
static NSString *const kJIT = @"org.relish.jit";
static NSString *const kDynamic = @"dynamic-codesigning";

static NSString *trash;		/* removed on the way out */

static void
line(NSString *f, ...)
{
	va_list a;
	va_start(a, f);
	NSString *s = [[NSString alloc] initWithFormat:f arguments:a];
	va_end(a);
	s = [[s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet] componentsJoinedByString:@" "];
	fprintf(stdout, "%s\n", s.UTF8String);
	fflush(stdout);
}

static void
throw_away(NSString *p)
{
	NSError *e = nil;
	struct stat st;
	if (p && lstat(p.fileSystemRepresentation, &st) == 0 && ![NSFileManager.defaultManager removeItemAtPath:p error:&e])
		fprintf(stderr, "relish-ipa: %s not deleted: %s\n", p.UTF8String, e.localizedDescription.UTF8String);
}

static void __attribute__((noreturn))
fail(NSString *f, ...)
{
	va_list a;
	va_start(a, f);
	NSString *s = [[NSString alloc] initWithFormat:f arguments:a];
	va_end(a);
	throw_away(trash);
	fprintf(stderr, "relish-ipa: %s\n", s.UTF8String);
	line(@"error %@", s);
	exit(0);			/* it was said; anything else is a crash to relish-settingsd */
}

static NSDictionary *
plist(NSData *d)
{
	id o = d.length ? [NSPropertyListSerialization propertyListWithData:d options:NSPropertyListImmutable format:NULL error:NULL] : nil;
	return [o isKindOfClass:NSDictionary.class] ? o : nil;
}

static NSString *
str(NSDictionary *d, NSString *k)
{
	id v = d[k];
	return [v isKindOfClass:NSString.class] && [v length] ? v : nil;
}

/* letters, digits, dot, dash (and underscore, which some have) */
static BOOL
good_id(NSString *s)
{
	static NSCharacterSet *bad;
	if (!bad)
		bad = [NSCharacterSet characterSetWithCharactersInString:@"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_"].invertedSet;
	return s.length > 2 && s.length < 156 && ![s hasPrefix:@"."] && [s rangeOfCharacterFromSet:bad].location == NSNotFound;
}

static BOOL
ours_or_apples(NSString *bid)
{
	NSString *l = bid.lowercaseString;
	return [l hasPrefix:@"com.apple."] || [l hasPrefix:@"org.relish."] || [l hasPrefix:@"com.sweet."];
}

/* ---- the archive ---- */

static struct archive *
open_ipa(int fd)
{
	struct archive *a = archive_read_new();
	(void)lseek(fd, 0, SEEK_SET);
	if (!a || archive_read_support_format_zip(a) != ARCHIVE_OK || archive_read_open_fd(a, fd, 1 << 17) != ARCHIVE_OK)
		fail(@"This is not an IPA file (%s).", a ? archive_error_string(a) : "no memory");
	return a;
}

static BOOL
next(struct archive *a, struct archive_entry **e)
{
	const int r = archive_read_next_header(a, e);
	if (r == ARCHIVE_EOF)
		return NO;
	if (r < ARCHIVE_WARN)
		fail(@"The file is damaged: %s.", archive_error_string(a));
	return YES;
}

static NSString *
entry_path(struct archive_entry *e)
{
	const char *p = archive_entry_pathname(e);
	if (!p)
		p = archive_entry_pathname_utf8(e);
	return p ? [NSString stringWithUTF8String:p] : nil;
}

/* "Payload/Name.app/what" -> "Name.app" and "what" ("" for the app itself); nil: not a part of an app */
static NSString *
inside(NSString *p, NSString **app)
{
	NSArray<NSString *> *c = [p componentsSeparatedByString:@"/"];
	if (c.count < 2 || ![c[0] isEqualToString:@"Payload"] || ![c[1] hasSuffix:@".app"] || c[1].length < 5 || [c[1] hasPrefix:@"."])
		return nil;
	*app = c[1];
	NSMutableArray *rest = [[c subarrayWithRange:NSMakeRange(2, c.count - 2)] mutableCopy];
	while ([rest.lastObject isEqualToString:@""])
		[rest removeLastObject];
	for (NSString *s in rest)
		if (!s.length || [s isEqualToString:@"."] || [s isEqualToString:@".."])
			fail(@"The file has a path that leads out of the app (%@).", p);
	return [rest componentsJoinedByString:@"/"];
}

struct app {
	NSString *dir;			/* Name.app */
	NSDictionary *info;
	NSString *bid, *name, *version, *exe;
	uint64_t bytes, files;
};

static NSData *
read_entry(struct archive *a, uint64_t max)
{
	NSMutableData *d = [NSMutableData data];
	static char b[1 << 16];
	ssize_t n;
	while ((n = archive_read_data(a, b, sizeof(b))) > 0) {
		if (d.length + (uint64_t)n > max)
			fail(@"The file is damaged: a part is far too large.");
		[d appendBytes:b length:(NSUInteger)n];
	}
	if (n < 0)
		fail(@"The file is damaged: %s.", archive_error_string(a));
	return d;
}

/* what the archive holds, without unpacking it */
static struct app
survey(int fd)
{
	struct app o = { 0 };
	struct archive *a = open_ipa(fd);
	struct archive_entry *e;
	while (next(a, &e)) {
		@autoreleasepool {
			NSString *p = entry_path(e), *app = nil, *in = p ? inside(p, &app) : nil;
			if (!in)
				continue;
			if (o.dir && ![o.dir isEqualToString:app])
				fail(@"There is more than one app in this file.");
			o.dir = app;
			o.files++;
			if (archive_entry_filetype(e) == S_IFREG)
				o.bytes += (uint64_t)MAX(archive_entry_size(e), 0);
			if ([in isEqualToString:@"Info.plist"])
				o.info = plist(read_entry(a, 1 << 24));
		}
	}
	archive_read_free(a);
	if (!o.dir)
		fail(@"There is no app in this file.");
	o.bid = str(o.info, @"CFBundleIdentifier");
	o.exe = str(o.info, @"CFBundleExecutable");
	if (!o.info || !o.exe || [o.exe containsString:@"/"] || !o.bid || !good_id(o.bid))
		fail(@"The app's Info.plist is missing or damaged.");
	o.name = str(o.info, @"CFBundleDisplayName") ?: str(o.info, @"CFBundleName") ?: o.dir.stringByDeletingPathExtension;
	o.version = str(o.info, @"CFBundleShortVersionString") ?: str(o.info, @"CFBundleVersion") ?: @"?";
	return o;
}

/* can it run here; ends with the reason when not */
static void
judge(const struct macho_info *i, int look, NSString *what)
{
	if (look == -1)
		fail(@"%@ has no code for this phone (it needs arm64).", what);
	if (look != 1)
		fail(@"%@ is damaged.", what);
	if (i->encrypted)
		fail(@"This copy is still encrypted by the App Store and runs only on the iPhone it was bought for. Use an IPA from the app's developer.");
	if (i->filetype == 2 && i->platform != 0 && i->platform != 2)
		fail(@"%@ is not made for iPhone%@.", what, i->platform == 7 ? @", but for the simulator on a Mac" : @"");
}

static void
check_info(const struct app *o)
{
	if (ours_or_apples(o->bid))
		fail(@"%@ would replace a part of the system.", o->bid);
	NSString *min = str(o->info, @"MinimumOSVersion");
#ifdef IOS_VERSION
	NSString *have = IOS_VERSION;
#else
	const NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
	NSString *have = [NSString stringWithFormat:@"%ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion];
#endif
	if (min && [have compare:min options:NSNumericSearch] == NSOrderedAscending)
		fail(@"The app needs iOS %@; this is %@.", min, have);
	id fam = o->info[@"UIDeviceFamily"];
	if ([fam isKindOfClass:NSArray.class] && [fam count]) {
		BOOL phone = NO;
		for (id f in fam)
			phone |= [f respondsToSelector:@selector(integerValue)] && [f integerValue] == 1;
		if (!phone)
			fail(@"This app is for iPad only.");
	}
}

/* ---- what is installed ---- */

static NSDictionary *
info_of(NSString *app)
{
	return plist([NSData dataWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]]);
}

/* every X.app: the users' (USERS/UUID/X.app) and those in /Applications */
static NSArray<NSString *> *
all_apps(void)
{
	NSFileManager *m = NSFileManager.defaultManager;
	NSMutableArray *a = [NSMutableArray array];
	for (NSString *u in [m contentsOfDirectoryAtPath:USERS error:NULL]) {
		NSString *box = [USERS stringByAppendingPathComponent:u];
		for (NSString *n in [m contentsOfDirectoryAtPath:box error:NULL])
			if ([n hasSuffix:@".app"])
				[a addObject:[box stringByAppendingPathComponent:n]];
	}
	for (NSString *n in [m contentsOfDirectoryAtPath:APPS error:NULL])
		if ([n hasSuffix:@".app"])
			[a addObject:[APPS stringByAppendingPathComponent:n]];
	return a;
}

static BOOL
is_user(NSString *app)
{
	return [app hasPrefix:[USERS stringByAppendingString:@"/"]];
}

/* where the app of a bundle ID is, or nil */
static NSString *
installed(NSString *bid)
{
	for (NSString *p in all_apps())
		if ([str(info_of(p), @"CFBundleIdentifier") isEqualToString:bid])
			return p;
	return nil;
}

static NSString *
record_path(NSString *bid)
{
	return [RECORDS stringByAppendingPathComponent:[bid stringByAppendingString:@".plist"]];
}

static NSDictionary *
record(NSString *bid)
{
	return plist([NSData dataWithContentsOfFile:record_path(bid)]);
}

static NSDictionary *
entitlements_in(const uint8_t *thin, uint64_t n)
{
	size_t en = 0;
	const uint8_t *e = macho_entitlements(thin, n, &en);
	return e && en ? plist([NSData dataWithBytes:e length:en]) : nil;
}

static NSData *
map(NSString *p)
{
	return [NSData dataWithContentsOfFile:p options:NSDataReadingMappedAlways error:NULL];
}

static NSDictionary *
entitlements_of(NSString *program)
{
	NSData *d = map(program);
	struct macho_info i;
	return d && macho_look(d.bytes, d.length, d.length, &i, NULL) == 1 ? entitlements_in((const uint8_t *)d.bytes + i.offset, i.size) : nil;
}

static int
run(const char *path, const char *a, const char *b, BOOL mobile)
{
	char *v[] = { (char *)path, (char *)a, (char *)b, NULL };
	char *env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", mobile ? "LSREG_UID=501" : NULL, NULL };
	posix_spawn_file_actions_t f;
	pid_t pid;
	int st = -1;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_adddup2(&f, 2, 1);	/* its words are not part of our answer */
	const int e = posix_spawn(&pid, path, &f, NULL, v, env);
	posix_spawn_file_actions_destroy(&f);
	if (e)
		return e;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : EIO;
}

static BOOL
tell_ios(NSString *app)
{
	NSString *bid = str(info_of(app), @"CFBundleIdentifier");
	(void)run(LSREG, app.fileSystemRepresentation, NULL, NO);
	if (run(LSREG, app.fileSystemRepresentation, NULL, YES) == 0)		/* mobile's list is the Home Screen's */
		return YES;
	if (!bid)
		return NO;
	/* it was not taken alone: the lists of all apps anew, up to a minute */
	line(@"progress 97 Registering");
	(void)run(LSREG, "-r", NULL, NO);
	(void)run(LSREG, "-r", NULL, YES);
	for (int i = 0; i < 10; i++, sleep(1))
		if (run(LSREG, "-q", bid.UTF8String, YES) == 0)
			return YES;
	return NO;
}

/* the first line a program prints; what it says beside that goes to our log */
static NSString *
answer(const char *path, const char *a, const char *b)
{
	int p[2];
	char *v[] = { (char *)path, (char *)a, (char *)b, NULL };
	char *env[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL };
	posix_spawn_file_actions_t f;
	pid_t pid;
	int st = -1;
	if (pipe(p) != 0)
		return nil;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_adddup2(&f, p[1], 1);
	posix_spawn_file_actions_addclose(&f, p[0]);
	posix_spawn_file_actions_addclose(&f, p[1]);
	const int e = posix_spawn(&pid, path, &f, NULL, v, env);
	posix_spawn_file_actions_destroy(&f);
	close(p[1]);
	NSMutableData *d = [NSMutableData data];
	char buf[1024];
	ssize_t n;
	while ((n = read(p[0], buf, sizeof(buf))) > 0)
		[d appendBytes:buf length:(NSUInteger)n];
	close(p[0]);
	if (e)
		return nil;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	NSString *s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
	return WIFEXITED(st) && !WEXITSTATUS(st) ? [s componentsSeparatedByString:@"\n"].firstObject : nil;
}

static void
give_to(NSString *p, uid_t u)
{
	char *v[] = { (char *)p.fileSystemRepresentation, NULL };
	FTS *t = fts_open(v, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	for (FTSENT *e; t && (e = fts_read(t));)
		if (e->fts_info != FTS_DP)
			(void)lchown(e->fts_path, u, u);
	if (t)
		fts_close(t);
}

/* what installd wrote about an app: the end of it into our log */
static void
installd_said(NSString *bid)
{
	NSData *d = [NSData dataWithContentsOfFile:INSTALLD_LOG options:NSDataReadingMappedIfSafe error:NULL];
	if (d.length > 400000)
		d = [d subdataWithRange:NSMakeRange(d.length - 400000, 400000)];
	NSString *s = [[NSString alloc] initWithData:d ?: [NSData data] encoding:NSISOLatin1StringEncoding];
	NSMutableArray *l = [NSMutableArray array];
	for (NSString *x in [s componentsSeparatedByString:@"\n"])
		if ([x containsString:bid] || [x containsString:@"<err>"])
			[l addObject:x.length > 700 ? [x substringToIndex:700] : x];
	for (NSUInteger i = l.count > 12 ? l.count - 12 : 0; i < l.count; i++)
		fprintf(stderr, "installd: %s\n", [l[i] UTF8String]);
	if (!l.count)
		fprintf(stderr, "installd: %s\n", d ? "nothing about it" : "no log");
}

static BOOL
ios_has_user_app(NSString *bid, double seconds)
{
	const double end = CFAbsoluteTimeGetCurrent() + seconds;
	do {
		if (run(LSREG, "-t", bid.UTF8String, YES) == 0)
			return YES;
		usleep(250000);
	} while (CFAbsoluteTimeGetCurrent() < end);
	return NO;
}

/* LaunchServices asks installd; when that does not bring it, all lists anew, which reads every app on the phone. The cheapest first, the Home
 * Screen's own list (mobile's) before root's; which one it took goes to the log. */
static BOOL
tell_ios_user(NSString *bid)
{
	static const struct { const char *what; BOOL mobile; double wait; } step[] = {
		{ "-s", YES, 2 }, { "-s", NO, 3 }, { "-r", YES, 5 }, { "-r", NO, 15 } };
	const double start = CFAbsoluteTimeGetCurrent();
	line(@"progress 97 Registering");
	for (size_t i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
		const double t = CFAbsoluteTimeGetCurrent();
		(void)run(LSREG, step[i].what, NULL, step[i].mobile);
		const double ran = CFAbsoluteTimeGetCurrent() - t;
		const BOOL there = ios_has_user_app(bid, step[i].wait);
		fprintf(stderr, "relish-ipa: registering: %s as %s took %.1f s, %s; %.1f s in all\n", step[i].what, step[i].mobile ? "mobile" : "root", ran,
		    there ? "it is there" : "not there yet", CFAbsoluteTimeGetCurrent() - start);
		if (there)
			return YES;
	}
	return NO;
}

static void end_app(NSString *app);

/* an app from /Applications into a folder of its own, as a user's app. nil: it is where it was, and works from there */
static NSString *
to_user(NSString *bid, NSString *app)
{
	NSString *box = answer(LSREG, "-c", bid.UTF8String);
	if ([box hasPrefix:@"/var/"])
		box = [@"/private" stringByAppendingString:box];
	if (!is_user(box)) {
		fprintf(stderr, "relish-ipa: %s stays in /Applications: no folder from the container service (%s)\n", bid.UTF8String, box.UTF8String ?: "none");
		return nil;
	}
	NSString *to = [box stringByAppendingPathComponent:app.lastPathComponent];
	if ([NSFileManager.defaultManager fileExistsAtPath:to])
		throw_away(to);
	end_app(app);
	(void)run(LSREG, "-u", app.fileSystemRepresentation, NO);
	(void)run(LSREG, "-u", app.fileSystemRepresentation, YES);
	if (rename(app.fileSystemRepresentation, to.fileSystemRepresentation) != 0) {
		fprintf(stderr, "relish-ipa: %s stays in /Applications: %s\n", bid.UTF8String, strerror(errno));
		(void)tell_ios(app);
		return nil;
	}
	give_to(to, 33);			/* _installd, as the kernel makes the folders above */
	sync();
	if (tell_ios_user(bid)) {
		fprintf(stderr, "relish-ipa: %s is a user app: %s\n", bid.UTF8String, to.UTF8String);
		return to;
	}
	fprintf(stderr, "relish-ipa: iOS does not list %s as a user app; back to /Applications\n", bid.UTF8String);
	installd_said(bid);
	if (rename(to.fileSystemRepresentation, app.fileSystemRepresentation) != 0) {
		fprintf(stderr, "relish-ipa: it could not go back: %s\n", strerror(errno));
		return to;
	}
	give_to(app, 0);
	(void)run(LSREG, "-D", bid.UTF8String, NO);
	(void)tell_ios(app);
	return nil;
}

static BOOL
ios_has_system_app(NSString *bid, double seconds)
{
	const double end = CFAbsoluteTimeGetCurrent() + seconds;
	do {
		if (run(LSREG, "-t", bid.UTF8String, YES) == 3)
			return YES;
		usleep(250000);
	} while (CFAbsoluteTimeGetCurrent() < end);
	return NO;
}

/* the other way: a user's app into /Applications. nil: it is a user's app as before */
static NSString *
to_system(NSString *bid, NSString *app)
{
	NSFileManager *m = NSFileManager.defaultManager;
	NSString *to = [APPS stringByAppendingPathComponent:app.lastPathComponent];
	if ([m fileExistsAtPath:to])
		to = [NSString stringWithFormat:@"%@/%@.app", APPS, bid];
	end_app(app);
	if ([m fileExistsAtPath:to] || rename(app.fileSystemRepresentation, to.fileSystemRepresentation) != 0) {
		fprintf(stderr, "relish-ipa: %s stays a user app: %s\n", bid.UTF8String, [m fileExistsAtPath:to] ? "another app is in the way" : strerror(errno));
		return nil;
	}
	give_to(to, 0);
	sync();
	line(@"progress 97 Registering");
	(void)run(LSREG, "-D", bid.UTF8String, NO);	/* its empty folder; the data is in another one */
	(void)run(LSREG, "-s", NULL, YES);
	(void)run(LSREG, "-s", NULL, NO);
	(void)run(LSREG, to.fileSystemRepresentation, NULL, NO);
	(void)run(LSREG, to.fileSystemRepresentation, NULL, YES);
	BOOL there = ios_has_system_app(bid, 2);
	if (!there) {
		(void)run(LSREG, "-r", NULL, YES);
		there = ios_has_system_app(bid, 5);
	}
	if (!there) {
		(void)run(LSREG, "-r", NULL, NO);
		there = ios_has_system_app(bid, 15);
	}
	if (there) {
		fprintf(stderr, "relish-ipa: %s is a system app: %s\n", bid.UTF8String, to.UTF8String);
		return to;
	}
	fprintf(stderr, "relish-ipa: iOS does not list %s as a system app; back\n", bid.UTF8String);
	return to_user(bid, to) ? nil : to;
}

/* end what runs from this folder */
static void
end_app(NSString *app)
{
	static int pids[8192];
	const int n = proc_listallpids(pids, sizeof(pids));
	NSString *want = [app stringByAppendingString:@"/"];
	for (int i = 0; i < n && i < (int)(sizeof(pids) / sizeof(pids[0])); i++) {
		char p[4096] = "";
		if (pids[i] > 1 && proc_pidpath(pids[i], p, sizeof(p)) > 0) {
			NSString *s = @(p);
			if ([s hasPrefix:want] || [s hasPrefix:[@"/private" stringByAppendingString:want]])
				(void)kill(pids[i], SIGKILL);
		}
	}
}

/* ---- signing ---- */

static BOOL
is_wildcard(id v)
{
	return [v isKindOfClass:NSString.class] && [v hasSuffix:@".*"];
}

/* "iCloud.x.y" as they stand in a program: CloudKit stops an app that asks for a container it is not entitled to */
static void
cloud_names(NSData *d, NSMutableSet<NSString *> *out)
{
	const char *p = d.bytes, *e = p + d.length;
	while (p && e - p > 8 && (p = memmem(p, (size_t)(e - p), "iCloud.", 7))) {
		const char *z = p + 7;
		while (z < e && z - p < 160 && (isalnum((unsigned char)*z) || *z == '.' || *z == '-' || *z == '_'))
			z++;
		while (z > p + 7 && !isalnum((unsigned char)z[-1]))
			z--;
		if (z - p > 9 && isalnum((unsigned char)p[7])) {
			NSString *s = [[NSString alloc] initWithBytes:p length:(NSUInteger)(z - p) encoding:NSASCIIStringEncoding];
			if (s && out.count < 32)
				[out addObject:s];
		}
		p += 7;
	}
}

/* an app's or extension's own entitlements, made to fit: as scripts/ios/resign-app.sh */
static NSDictionary *
fitting(NSString *bundle, NSString *program, NSString *bid)
{
	NSData *prov = [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:@"embedded.mobileprovision"]];
	NSDictionary *had = nil;
	if (prov) {
		const NSRange a = [prov rangeOfData:[@"<?xml" dataUsingEncoding:NSUTF8StringEncoding] options:0 range:NSMakeRange(0, prov.length)];
		const NSRange z = [prov rangeOfData:[@"</plist>" dataUsingEncoding:NSUTF8StringEncoding] options:NSDataSearchBackwards
					      range:NSMakeRange(0, prov.length)];
		if (a.location != NSNotFound && z.location != NSNotFound && z.location > a.location)
			had = plist([prov subdataWithRange:NSMakeRange(a.location, NSMaxRange(z) - a.location)])[@"Entitlements"];
	}
	if (![had isKindOfClass:NSDictionary.class] || !had.count)
		had = entitlements_of(program);
	NSMutableDictionary *e = [had ?: @{} mutableCopy];
	NSString *team = str(e, @"com.apple.developer.team-identifier") ?: @"SWEET00000";
	NSString *aid = [NSString stringWithFormat:@"%@.%@", team, bid];
	for (NSString *k in e.allKeys) {
		id v = e[k];
		if (is_wildcard(v))
			e[k] = aid;		/* a profile's "TEAM.*" means nothing in a signature */
		else if ([v isKindOfClass:NSArray.class]) {
			NSMutableOrderedSet *s = [NSMutableOrderedSet orderedSet];
			for (id x in v)
				[s addObject:is_wildcard(x) ? aid : x];
			e[k] = s.array;
		} else if ([v isKindOfClass:NSDate.class] || [v isKindOfClass:NSData.class])
			[e removeObjectForKey:k];
	}
	NSMutableOrderedSet *groups = [NSMutableOrderedSet orderedSetWithObject:aid];
	if ([e[@"keychain-access-groups"] isKindOfClass:NSArray.class])
		[groups addObjectsFromArray:e[@"keychain-access-groups"]];
	e[@"application-identifier"] = aid;
	e[@"com.apple.developer.team-identifier"] = team;
	e[@"keychain-access-groups"] = groups.array;
	e[@"get-task-allow"] = @YES;
	if (![e[@"com.apple.developer.icloud-container-identifiers"] isKindOfClass:NSArray.class] ||
	    ![e[@"com.apple.developer.icloud-container-identifiers"] count]) {
		NSMutableSet<NSString *> *c = [NSMutableSet setWithObject:[@"iCloud." stringByAppendingString:bid]];
		cloud_names(map(program), c);
		NSString *f = [bundle stringByAppendingPathComponent:@"Frameworks"];
		for (NSString *n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:f error:NULL])
			if ([n hasSuffix:@".framework"])
				cloud_names(map([NSString stringWithFormat:@"%@/%@/%@", f, n, n.stringByDeletingPathExtension]), c);
		NSArray *l = [c.allObjects sortedArrayUsingSelector:@selector(compare:)];
		e[@"com.apple.developer.icloud-container-identifiers"] = l;
		e[@"com.apple.developer.ubiquity-container-identifiers"] = l;
		e[@"com.apple.developer.icloud-services"] = @[ @"CloudKit", @"CloudDocuments" ];
		e[@"com.apple.developer.icloud-container-environment"] = @"Production";
	}
	[e removeObjectForKey:kJIT];	/* only our own switch gives it (with_switches), to the main program */
	return e;
}

static NSDictionary *
with_switches(NSDictionary *own, BOOL memory, BOOL jit)
{
	NSMutableDictionary *e = [own mutableCopy];
	if (memory)
		e[kMemory] = e[kSpace] = @YES;
	[e removeObjectForKey:kJIT];
	if (jit)
		e[kJIT] = e[kDynamic] = @YES;
	return e;
}

/* PROGRAM signed anew in place; ENTS nil: a library */
static void
sign(NSString *program, NSString *ident, NSDictionary *ents, NSString *bundle)
{
	NSString *what = program.lastPathComponent;
	NSData *d = map(program), *xml = nil, *info = nil, *res = nil;
	struct macho_info i;
	const int k = d ? macho_look(d.bytes, d.length, d.length, &i, NULL) : -2;
	judge(&i, k, what);
	if (ents) {
		xml = [NSPropertyListSerialization dataWithPropertyList:ents format:NSPropertyListXMLFormat_v1_0 options:0 error:NULL];
		if (!xml)
			fail(@"%@: its entitlements cannot be written.", what);
	}
	if (bundle) {
		info = [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
		res = [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:@"_CodeSignature/CodeResources"]];
	}
	uint8_t *o = NULL;
	uint64_t n = 0;
	const char *why = macho_sign((const uint8_t *)d.bytes + i.offset, i.size, ident.UTF8String, xml.bytes, xml.length, info.bytes, info.length,
	    res.bytes, res.length, &o, &n);
	if (why)
		fail(@"%@ cannot be signed: %s.", what, why);
	NSString *tmp = [program stringByAppendingString:@".relish-new"];
	(void)unlink(tmp.fileSystemRepresentation);
	const int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0755);
	uint64_t at = 0;
	while (fd >= 0 && at < n) {
		const ssize_t w = write(fd, o + at, (size_t)MIN(n - at, (uint64_t)1 << 24));
		if (w <= 0 && errno != EINTR)
			break;
		at += w > 0 ? (uint64_t)w : 0;
	}
	int e = fd < 0 || at < n ? (errno ? errno : EIO) : 0;
	free(o);
	if (fd >= 0 && (fchmod(fd, 0755) != 0 || close(fd) != 0) && !e)
		e = errno;
	/* a new file, never the old one written over: the kernel keeps signatures by file */
	if (!e && rename(tmp.fileSystemRepresentation, program.fileSystemRepresentation) != 0)
		e = errno;
	if (e) {
		(void)unlink(tmp.fileSystemRepresentation);
		fail(@"%@ was not written: %s.", what, strerror(e));
	}
}

static void
save_record(NSString *bid, NSDictionary *own, BOOL memory, BOOL jit, BOOL ours, NSString *path)
{
	NSData *d = [NSPropertyListSerialization dataWithPropertyList:@{ @"Entitlements": own, @"Memory": @(memory), @"JIT": @(jit), @"Installed": @(ours), @"Path": path }
							       format:NSPropertyListXMLFormat_v1_0 options:0 error:NULL];
	if (![d writeToFile:record_path(bid) options:NSDataWritingAtomic error:NULL])
		fprintf(stderr, "relish-ipa: no record of %s was kept\n", bid.UTF8String);
}

/* ---- the commands ---- */

static int
open_file(const char *path)
{
	struct stat st;
	const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		fail(@"The file cannot be opened.");
	return fd;
}

static void
look(const char *path)
{
	const int fd = open_file(path);
	const struct app o = survey(fd);
	check_info(&o);
	/* the main program's headers, read only as far as needed */
	struct archive *a = open_ipa(fd);
	struct archive_entry *e;
	BOOL found = NO;
	while (!found && next(a, &e)) {
		NSString *p = entry_path(e), *app = nil, *in = p ? inside(p, &app) : nil;
		if (![in isEqualToString:o.exe])
			continue;
		found = YES;
		const uint64_t size = (uint64_t)MAX(archive_entry_size(e), 0);
		NSMutableData *d = [NSMutableData data];
		static char b[1 << 17];
		struct macho_info i;
		uint64_t need = MIN(size, (uint64_t)sizeof(b));
		int k = -2;
		for (;;) {
			ssize_t n = 1;
			while (d.length < need && (n = archive_read_data(a, b, sizeof(b))) > 0)
				[d appendBytes:b length:(NSUInteger)n];
			if (n < 0)
				fail(@"The file is damaged: %s.", archive_error_string(a));
			const uint64_t had = need;
			k = macho_look(d.bytes, d.length, size, &i, &need);
			if (k != -3 || need <= had || n == 0)
				break;
		}
		judge(&i, k, o.name);
	}
	if (!found)
		fail(@"The app's program is missing.");
	archive_read_free(a);
	NSString *old = installed(o.bid);
	line(@"name=%@", o.name);
	line(@"bid=%@", o.bid);
	line(@"version=%@", o.version);
	line(@"minimum=%@", str(o.info, @"MinimumOSVersion") ?: @"?");
	line(@"bytes=%llu", o.bytes);
	if (old) {
		NSDictionary *r = record(o.bid);
		line(@"installed=%@", str(info_of(old), @"CFBundleShortVersionString") ?: @"?");
		line(@"memory=%d", [r[@"Memory"] boolValue]);
		line(@"jit=%d", [r[@"JIT"] boolValue]);
		line(@"system=%d", !is_user(old));
	}
	line(@"ok");
}

static NSString *
new_folder(void)
{
	/* on the volume /Applications is on, so that the last step is a rename */
	struct stat apps, var;
	NSString *base = RECORDS;
	if (stat(APPS.fileSystemRepresentation, &apps) != 0 || stat(RECORDS.fileSystemRepresentation, &var) != 0)
		fail(@"The phone's folders cannot be read: %s.", strerror(errno));
	if (apps.st_dev != var.st_dev)
		base = @"/.relish-apps";
	(void)mkdir(base.fileSystemRepresentation, 0755);
	NSString *s = [base stringByAppendingPathComponent:@"new"];
	throw_away(s);			/* of a run that was cut off */
	if (mkdir(s.fileSystemRepresentation, 0700) != 0)
		fail(@"%@: %s.", s, strerror(errno));
	return s;
}

static void
unpack(int fd, const struct app *o, NSString *to)
{
	if (chdir(to.fileSystemRepresentation) != 0)
		fail(@"%s", strerror(errno));
	struct archive *a = open_ipa(fd);
	struct archive_entry *e;
	uint64_t done = 0;
	int said = -1;
	while (next(a, &e)) {
		@autoreleasepool {
			NSString *p = entry_path(e), *app = nil, *in = p ? inside(p, &app) : nil;
			const mode_t t = archive_entry_filetype(e);
			if (!in || ![app isEqualToString:o->dir])
				continue;
			const char *l = archive_entry_symlink(e);
			NSString *ls = l ? [NSString stringWithUTF8String:l] : nil;	/* nil too when it is not text */
			if (archive_entry_hardlink(e) || (t != S_IFREG && t != S_IFDIR && t != S_IFLNK) ||
			    (t == S_IFLNK && (!ls || l[0] == '/' || [[ls componentsSeparatedByString:@"/"] containsObject:@".."])))
				fail(@"The file has a part that does not belong in an app (%@).", p);
			archive_entry_set_pathname(e, (in.length ? [app stringByAppendingPathComponent:in] : app).fileSystemRepresentation);
			archive_entry_set_perm(e, t == S_IFDIR ? 0755 : 0644);
			if (archive_read_extract(a, e, EXTRACT_SAFE | EXTRACT_UNLINK) < ARCHIVE_WARN)
				fail(@"%@ was not unpacked: %s.", p, archive_error_string(a));
			done += t == S_IFREG ? (uint64_t)MAX(archive_entry_size(e), 0) : 0;
			const int pc = o->bytes ? (int)(done * 70 / o->bytes) : 70;
			if (pc != said) {
				said = pc;
				line(@"progress %d Unpacking", MIN(pc, 70));
			}
		}
	}
	archive_read_free(a);
	(void)chdir("/");
}

/* every program under APP; returns the main one's own entitlements */
static NSDictionary *
sign_all(NSString *app, const struct app *o, BOOL memory, BOOL jit)
{
	NSString *main = [app stringByAppendingPathComponent:o->exe];
	NSMutableArray<NSString *> *programs = [NSMutableArray array];
	NSDictionary *own = nil;
	char *roots[] = { (char *)app.fileSystemRepresentation, NULL };
	FTS *f = fts_open(roots, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	if (!f)
		fail(@"The unpacked app cannot be read: %s.", strerror(errno));
	for (FTSENT *x; (x = fts_read(f));) {
		uint8_t m[4];
		if (x->fts_info != FTS_F || x->fts_statp->st_size < 32)
			continue;
		const int fd = open(x->fts_accpath, O_RDONLY | O_NOFOLLOW);
		const BOOL ok = fd >= 0 && read(fd, m, 4) == 4;
		if (fd >= 0)
			close(fd);
		if (ok && ((m[0] == 0xcf && m[1] == 0xfa && m[2] == 0xed && m[3] == 0xfe) || (m[0] == 0xca && m[1] == 0xfe && m[2] == 0xba && (m[3] & 0xfe) == 0xbe)))
			[programs addObject:@(x->fts_path)];
	}
	fts_close(f);
	if (![programs containsObject:main])
		fail(@"The app's program is missing or damaged.");
	NSUInteger n = 0;
	for (NSString *p in programs) {
		@autoreleasepool {
			line(@"progress %d Signing", 70 + (int)(n++ * 25 / programs.count));
			struct macho_info i;
			NSData *d = map(p);
			const int k = d ? macho_look(d.bytes, d.length, d.length, &i, NULL) : -2;
			if (k == 0)
				continue;		/* a Java class, not a program */
			if (k != 1 && ![p isEqualToString:main]) {
				fprintf(stderr, "relish-ipa: %s: no arm64 code, left as it is\n", p.UTF8String);
				continue;
			}
			NSString *bundle = p.stringByDeletingLastPathComponent;
			NSDictionary *info = info_of(bundle);
			const BOOL whole = [str(info, @"CFBundleExecutable") isEqualToString:p.lastPathComponent];
			NSString *bid = whole ? str(info, @"CFBundleIdentifier") : nil;
			if (whole && bid && i.filetype == 2) {
				judge(&i, k, p.lastPathComponent);
				NSDictionary *e = fitting(bundle, p, bid);
				if ([p isEqualToString:main]) {
					own = e;
					e = with_switches(e, memory, jit);
				}
				sign(p, bid, e, bundle);
			} else
				sign(p, bid ?: p.lastPathComponent.stringByDeletingPathExtension, i.filetype == 2 ? @{} : nil, whole ? bundle : nil);
		}
	}
	return own;
}

static void
install(BOOL memory, BOOL jit, BOOL system, const char *path)
{
	const int fd = open_file(path);
	line(@"progress 0 Reading");
	struct app o = survey(fd);
	check_info(&o);
	struct statfs fs;
	if (statfs(APPS.fileSystemRepresentation, &fs) == 0 && (uint64_t)fs.f_bavail * fs.f_bsize < o.bytes + o.bytes / 4 + (200u << 20))
		fail(@"Not enough storage: the app needs %llu MB and some to spare.", o.bytes >> 20);

	trash = new_folder();
	unpack(fd, &o, trash);
	NSString *fresh = [trash stringByAppendingPathComponent:o.dir];
	NSDictionary *own = sign_all(fresh, &o, memory, jit);
	if (!own)
		fail(@"The app's Info.plist does not name its program.");

	/* into place: where this app is already, else its own name, else its bundle ID when another app has that name */
	line(@"progress 95 Installing");
	NSString *old = installed(o.bid), *final = old ?: [APPS stringByAppendingPathComponent:o.dir];
	if (!old && [NSFileManager.defaultManager fileExistsAtPath:final])
		final = [NSString stringWithFormat:@"%@/%@.app", APPS, o.bid];
	if (!old && [NSFileManager.defaultManager fileExistsAtPath:final])
		fail(@"Another app is in the way: %@.", final);
	NSString *away = [trash stringByAppendingPathComponent:@"old"];
	(void)chmod(fresh.fileSystemRepresentation, 0755);
	sync();
	if (old) {
		end_app(old);
		if (rename(old.fileSystemRepresentation, away.fileSystemRepresentation) != 0)
			fail(@"The old version cannot be moved: %s.", strerror(errno));
	}
	if (rename(fresh.fileSystemRepresentation, final.fileSystemRepresentation) != 0) {
		const int e = errno;
		if (old && rename(away.fileSystemRepresentation, old.fileSystemRepresentation) != 0)
			trash = nil;		/* the only copy left: do not delete it */
		fail(@"The app cannot be moved into place: %s.", strerror(e));
	}
	save_record(o.bid, own, memory, jit, YES, final);
	BOOL known;
	if (system) {
		NSString *s = is_user(final) ? to_system(o.bid, final) : nil;
		if (s) {
			final = s;
			known = YES;
			save_record(o.bid, own, memory, jit, YES, final);
		} else {
			known = is_user(final) ? tell_ios_user(o.bid) : tell_ios(final);
		}
	} else if (is_user(final)) {
		give_to(final, 33);
		known = tell_ios_user(o.bid);
	} else {
		/* not registered here first: iOS takes no such app from /Applications by itself, and all lists anew for nothing takes up to a minute */
		NSString *u = to_user(o.bid, final);
		known = !u && run(LSREG, "-q", o.bid.UTF8String, YES) == 0;
		if (u) {
			final = u;
			known = YES;
			save_record(o.bid, own, memory, jit, YES, final);
		}
	}
	throw_away(trash);
	trash = nil;
	sync();
	fprintf(stderr, "relish-ipa: %s %s installed in %s (memory %d, jit %d), iOS %s it\n", o.bid.UTF8String, o.version.UTF8String, final.UTF8String, memory, jit,
	    known ? "knows" : "DID NOT TAKE");
	line(@"bid=%@", o.bid);
	line(@"known=%d", known);
	line(@"user=%d", is_user(final));
	line(@"ok");
}

static void
list(void)
{
	NSArray *paths = [all_apps() sortedArrayUsingComparator:^(NSString *a, NSString *b) {
		return [a.lastPathComponent localizedCaseInsensitiveCompare:b.lastPathComponent];
	}];
	for (NSString *p in paths) {
		@autoreleasepool {
			NSString *n = p.lastPathComponent;
			NSDictionary *i = info_of(p);
			NSString *bid = str(i, @"CFBundleIdentifier"), *exe = str(i, @"CFBundleExecutable");
			if (!bid || !exe || !good_id(bid) || ours_or_apples(bid))
				continue;
			NSDictionary *e = entitlements_of([p stringByAppendingPathComponent:exe]);
			NSString *name = str(i, @"CFBundleDisplayName") ?: str(i, @"CFBundleName") ?: n.stringByDeletingPathExtension;
			line(@"app\t%@\t%@\t%@\t%d\t%d\t%d", bid, [name stringByReplacingOccurrencesOfString:@"\t" withString:@" "],
			    [(str(i, @"CFBundleShortVersionString") ?: @"?") stringByReplacingOccurrencesOfString:@"\t" withString:@" "], [e[kMemory] isEqual:@YES], [e[kJIT] isEqual:@YES],
			    is_user(p) ? 2 : [record(bid)[@"Installed"] boolValue]);	/* 1: Relish can remove it; 2: so can the Home Screen */
		}
	}
	line(@"ok");
}

static NSString *
known_app(NSString *bid)
{
	if (!good_id(bid) || ours_or_apples(bid))
		fail(@"That app cannot be changed.");
	NSString *p = installed(bid);
	if (!p)
		fail(@"That app is not installed.");
	return p;
}

static void
set_switches(BOOL memory, BOOL jit, NSString *bid)
{
	NSString *app = known_app(bid), *exe = str(info_of(app), @"CFBundleExecutable");
	NSString *p = [app stringByAppendingPathComponent:exe ?: @"?"];
	NSDictionary *r = record(bid), *own = r[@"Entitlements"];
	if (![own isKindOfClass:NSDictionary.class]) {	/* installed by hand: what it has now is its own */
		own = entitlements_of(p);
		if (!own.count)
			own = fitting(app, p, bid);
	}
	end_app(app);
	sign(p, bid, with_switches(own, memory, jit), app);
	save_record(bid, own, memory, jit, [r[@"Installed"] boolValue], app);
	if (is_user(app))
		(void)tell_ios_user(bid);
	else
		(void)tell_ios(app);
	fprintf(stderr, "relish-ipa: %s memory %d jit %d\n", bid.UTF8String, memory, jit);
	line(@"ok");
}

static void
remove_app(NSString *bid)
{
	NSString *app = known_app(bid);
	if (!is_user(app) && ![record(bid)[@"Installed"] boolValue])
		fail(@"That app was not installed here.");
	if (is_user(app)) {
		/* as the Home Screen does it; what is left over goes with its folder */
		end_app(app);
		const int e = run(LSREG, "-U", bid.UTF8String, YES);
		NSFileManager *m = NSFileManager.defaultManager;
		for (int i = 0; i < 20 && [m fileExistsAtPath:app]; i++)
			usleep(250000);
		if ([m fileExistsAtPath:app]) {
			fprintf(stderr, "relish-ipa: iOS did not uninstall %s (%d); its folder is destroyed\n", bid.UTF8String, e);
			installd_said(bid);
			(void)run(LSREG, "-D", bid.UTF8String, NO);
			if ([m fileExistsAtPath:app])
				throw_away(app);
			(void)run(LSREG, "-s", NULL, NO);
			(void)run(LSREG, "-s", NULL, YES);
			if (run(LSREG, "-q", bid.UTF8String, YES) == 0)
				(void)run(LSREG, "-r", NULL, YES);
		}
		(void)unlink(record_path(bid).fileSystemRepresentation);
		fprintf(stderr, "relish-ipa: %s removed\n", bid.UTF8String);
		line(@"ok");
		return;
	}
	trash = new_folder();
	end_app(app);
	(void)run(LSREG, "-u", app.fileSystemRepresentation, NO);
	(void)run(LSREG, "-u", app.fileSystemRepresentation, YES);
	if (rename(app.fileSystemRepresentation, [trash stringByAppendingPathComponent:@"old"].fileSystemRepresentation) != 0) {
		const int e = errno;
		(void)tell_ios(app);
		fail(@"The app cannot be moved: %s.", strerror(e));
	}
	(void)unlink(record_path(bid).fileSystemRepresentation);
	throw_away(trash);
	trash = nil;
	fprintf(stderr, "relish-ipa: %s removed\n", bid.UTF8String);
	line(@"ok");
}

static void
make_user(NSString *bid, BOOL user)
{
	NSString *app = known_app(bid);
	NSDictionary *r = record(bid);
	if (is_user(app) == user) {
		line(@"ok");
		return;
	}
	NSDictionary *own = r[@"Entitlements"];
	if (![own isKindOfClass:NSDictionary.class]) {	/* put there by hand or by a script: Relish looks after it from now on */
		NSString *p = [app stringByAppendingPathComponent:str(info_of(app), @"CFBundleExecutable") ?: @"?"];
		own = entitlements_of(p);
		if (!own.count)
			own = fitting(app, p, bid);
	}
	const BOOL memory = r ? [r[@"Memory"] boolValue] : [own[kMemory] isEqual:@YES], jit = r ? [r[@"JIT"] boolValue] : [own[kJIT] isEqual:@YES];
	line(@"progress 50 Moving");
	NSString *u = user ? to_user(bid, app) : to_system(bid, app);
	if (!u)
		fail(@"iOS did not take it as a %@ app, so it is what it was. The reason is in /var/local/relish-settingsd.out.", user ? @"normal" : @"system");
	save_record(bid, own ?: @{}, memory, jit, YES, u);
	line(@"ok");
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		const char *c = argc > 1 ? argv[1] : "";
		const BOOL two = argc == 5 && (!strcmp(argv[2], "0") || !strcmp(argv[2], "1")) && (!strcmp(argv[3], "0") || !strcmp(argv[3], "1"));
		setlocale(LC_CTYPE, "UTF-8");		/* file names in the archive */
		signal(SIGPIPE, SIG_IGN);		/* the app was closed: finish anyway */
		umask(022);
		if (geteuid() != 0) {
			fprintf(stderr, "relish-ipa: only root\n");
			return 1;
		}
		(void)mkdir(RECORDS.fileSystemRepresentation, 0755);
		if (!strcmp(c, "list") && argc == 2) {
			list();
			return 0;
		}
		if (!strcmp(c, "look") && argc == 3) {
			look(argv[2]);
			return 0;
		}
		const int l = open([RECORDS stringByAppendingPathComponent:@"lock"].fileSystemRepresentation, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
		if (l < 0 || flock(l, LOCK_EX | LOCK_NB) != 0)
			fail(@"Another app is being installed.");
		if (!strcmp(c, "install") && two)
			install(argv[2][0] == '1', argv[3][0] == '1', NO, argv[4]);
		else if (!strcmp(c, "install-system") && two)
			install(argv[2][0] == '1', argv[3][0] == '1', YES, argv[4]);
		else if (!strcmp(c, "set") && two)
			set_switches(argv[2][0] == '1', argv[3][0] == '1', @(argv[4]));
		else if (!strcmp(c, "user") && argc == 3)
			make_user(@(argv[2]), YES);
		else if (!strcmp(c, "system") && argc == 3)
			make_user(@(argv[2]), NO);
		else if (!strcmp(c, "remove") && argc == 3)
			remove_app(@(argv[2]));
		else {
			fprintf(stderr, "usage: relish-ipa look FILE | install MEMORY JIT FILE | list | set MEMORY JIT BUNDLEID | remove BUNDLEID | user BUNDLEID | system BUNDLEID | install-system MEMORY JIT FILE\n");
			return 2;
		}
	}
	return 0;
}
