/*
 * relish-tweaks: Sileo, ElleKit and the switch for tweaks, for the Relish app (relish-settingsd runs it as root). Nothing of it is there until asked for.
 *   relish-tweaks status | install | remove | on | off
 * Lines on stdout are the answer, the last one "ok" or "error WHY"; "progress PERCENT WHAT" on the way. What the tools say goes to LOG.
 *
 * Both packages come from their makers' own repositories through the phone's apt, and only the two exact files known here (SHA-256) are installed.
 * ElleKit's install script would put its loader into launchd on a system it does not know. It leaves that alone where a system loads tweaks by itself, which
 * is what we do: MARK says so to it, and a package whose script does not know MARK is refused.
 *
 * Tweaks load into SpringBoard: libsweet-tweaks.dylib (tweaks.c) is in its job's DYLD_INSERT_LIBRARIES; it looks at the switch, gives up after three quick
 * crashes in a row (safe mode) and else opens ElleKit's own injector. relish-settingsd sets kern.sweet_tweaks at every start while the switch is on. MIT.
 */
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define JB @"/var/jb"
#define WORK @"/var/jb/var/lib/relish-apt"
#define LOG "/var/local/relish-tweaks.log"
#define DIR @"/var/local/tweaks"
#define ON DIR @"/on"
#define SAFE DIR @"/safe"
#define JOBS @"/System/Library/xpc/launchd.plist"
#define LOADER @"/usr/lib/libsweet-tweaks.dylib"
#define SILEO @"/var/jb/Applications/Sileo.app"
#define INJECTOR @"/var/jb/usr/lib/ellekit/libinjector.dylib"
#define MARK @".installed_meowbrek"

/* checked 2026-12-28: Sileo's is the same in its repository and in its GitHub release; ElleKit's as published */
static NSDictionary<NSString *, NSArray<NSString *> *> *packages(void)
{
	return @{
		@"org.coolstar.sileo" : @[ @"2.5.1", @"8e3c90e5a7d32f4ca207a0ac30d3cfa8a13dca86a2b4e11cb3f9e5c68d7bc97a" ],
		@"ellekit" : @[ @"1.2", @"e21dc91bdc1be193dc915daecfff45256239b4fe583a36861e662ab1f43906dc" ],
	};
}

static void __attribute__((noreturn))
fail(NSString *why)
{
	printf("error %s\n", [why stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String);
	fflush(stdout);
	exit(0);
}

static void
progress(int percent, NSString *what)
{
	printf("progress %d %s\n", percent, what.UTF8String);
	fflush(stdout);
}

static BOOL
there(NSString *p)
{
	return access(p.fileSystemRepresentation, F_OK) == 0;
}

/* a program with its words, in WORK; what it says goes to the log */
static int
run(NSArray<NSString *> *words, NSArray<NSString *> *env)
{
	NSMutableArray<NSString *> *e = [@[ @"PATH=/var/jb/usr/bin:/var/jb/usr/sbin:/var/jb/bin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin", @"HOME=/var/root",
		@"DEBIAN_FRONTEND=noninteractive", @"LANG=C" ] mutableCopy];
	[e addObjectsFromArray:env ?: @[]];
	char *av[40] = { NULL }, *ev[16] = { NULL };
	for (NSUInteger i = 0; i < words.count && i < 39; i++)
		av[i] = strdup(words[i].UTF8String);
	for (NSUInteger i = 0; i < e.count && i < 15; i++)
		ev[i] = strdup(e[i].UTF8String);
	posix_spawn_file_actions_t f;
	pid_t pid;
	int st = -1;
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_addopen(&f, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&f, 1, LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
	posix_spawn_file_actions_adddup2(&f, 1, 2);
	const int err = posix_spawn(&pid, av[0], &f, NULL, av, ev);
	posix_spawn_file_actions_destroy(&f);
	while (!err && waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	for (int i = 0; av[i]; i++)
		free(av[i]);
	for (int i = 0; ev[i]; i++)
		free(ev[i]);
	return err ? err : WIFEXITED(st) ? WEXITSTATUS(st) : EIO;
}

/* the log's last line that says something, for the app */
static NSString *
last_words(void)
{
	NSString *t = [[NSString alloc] initWithData:[NSData dataWithContentsOfFile:@LOG] ?: [NSData data] encoding:NSUTF8StringEncoding];
	NSString *found = nil;
	for (NSString *l in [t componentsSeparatedByString:@"\n"])
		if ([l hasPrefix:@"E: "] || [l hasPrefix:@"dpkg: error"] || [l containsString:@"depends on"] || [l hasPrefix:@"W: Failed"])
			found = l;
	return found ? [found substringToIndex:MIN(found.length, 160U)] : @"see " @LOG;
}

static NSString *
sha256(NSString *path)
{
	NSData *d = [NSData dataWithContentsOfFile:path];
	unsigned char h[CC_SHA256_DIGEST_LENGTH];
	if (!d)
		return @"";
	CC_SHA256(d.bytes, (CC_LONG)d.length, h);
	NSMutableString *s = [NSMutableString string];
	for (unsigned i = 0; i < sizeof(h); i++)
		[s appendFormat:@"%02x", h[i]];
	return s;
}

static int
flag(const char *name)
{
	int v = -1;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : -1;
}

/* SpringBoard's job in launchd's cache: our loader in or out of DYLD_INSERT_LIBRARIES, beside what is there. NO: it could not be done */
static BOOL
job(BOOL in)
{
	NSData *raw = [NSData dataWithContentsOfFile:JOBS];
	NSMutableDictionary *all = raw ? [NSPropertyListSerialization propertyListWithData:raw options:NSPropertyListMutableContainers format:NULL error:NULL] : nil;
	NSMutableDictionary *found = nil;
	if (![all isKindOfClass:NSDictionary.class])
		return NO;
	for (NSMutableDictionary *j in [all[@"LaunchDaemons"] allValues])
		if ([j isKindOfClass:NSDictionary.class] && [j[@"Label"] isEqual:@"com.apple.SpringBoard"])
			found = j;
	if (!found)
		return NO;
	NSMutableDictionary *env = found[@"EnvironmentVariables"] ?: [NSMutableDictionary dictionary];
	NSMutableArray<NSString *> *libs = [[env[@"DYLD_INSERT_LIBRARIES"] ?: @"" componentsSeparatedByString:@":"] mutableCopy];
	[libs removeObject:@""];
	if ([libs containsObject:LOADER] == in)
		return YES;
	if (in)
		[libs addObject:LOADER];
	else
		[libs removeObject:LOADER];
	if (libs.count)
		env[@"DYLD_INSERT_LIBRARIES"] = [libs componentsJoinedByString:@":"];
	else
		[env removeObjectForKey:@"DYLD_INSERT_LIBRARIES"];
	if (env.count)
		found[@"EnvironmentVariables"] = env;
	else
		[found removeObjectForKey:@"EnvironmentVariables"];
	NSData *out = [NSPropertyListSerialization dataWithPropertyList:all format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
	NSString *new = [JOBS stringByAppendingString:@".new"];
	if (out.length < raw.length / 2 || ![out writeToFile:new atomically:NO] || ![[NSData dataWithContentsOfFile:new] isEqual:out])
		return NO;
	(void)chmod(new.fileSystemRepresentation, 0644);
	(void)chown(new.fileSystemRepresentation, 0, 0);
	sync();				/* its contents before its name: without this file iOS does not start */
	const BOOL ok = rename(new.fileSystemRepresentation, JOBS.fileSystemRepresentation) == 0;
	sync();
	return ok;
}

static void
folder(void)
{
	/* SpringBoard runs as mobile and counts its starts here */
	(void)mkdir(DIR.fileSystemRepresentation, 0755);
	(void)chown(DIR.fileSystemRepresentation, 501, 501);
}

static void
turn(BOOL on)
{
	folder();
	if (on && !there(INJECTOR))
		fail(@"ElleKit is not installed. Use Install Sileo first.");
	if (on && flag("kern.sweet_tweaks") < 0)
		fail(@"This kernel cannot do it (relish100 or later can).");
	if (on && !there(LOADER))
		fail(@"The loader is not on the phone. Run app-install.sh again.");
	/* off first of all: this is the way out of a bad tweak */
	if (!on && unlink(ON.fileSystemRepresentation) != 0 && errno != ENOENT)
		fail([NSString stringWithFormat:@"The switch could not be turned off: %s", strerror(errno)]);
	if (!job(on))
		fail(on ? @"SpringBoard's start entry could not be changed. Nothing else was." : @"Tweaks are off, but SpringBoard's start entry could not be changed.");
	(void)unlink([DIR stringByAppendingString:@"/starts"].fileSystemRepresentation);
	(void)unlink(SAFE.fileSystemRepresentation);
	if (on && ![[NSData data] writeToFile:ON atomically:NO])
		fail(@"The switch could not be saved.");
	sync();
}

static void
install(void)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *apt = JB @"/usr/bin/apt-get", *dpkg = JB @"/usr/bin/dpkg", *deb = JB @"/usr/bin/dpkg-deb";
	for (NSString *t in @[ apt, dpkg, deb, JB @"/usr/bin/sh" ])
		if (!there(t))
			fail([NSString stringWithFormat:@"%@ is missing: this iOS was built without the Procursus tools.", t]);
	(void)unlink(LOG);
	[fm removeItemAtPath:WORK error:NULL];
	for (NSString *d in @[ @"lists/partial", @"archives/partial", @"control" ])
		[fm createDirectoryAtPath:[WORK stringByAppendingPathComponent:d] withIntermediateDirectories:YES attributes:nil error:NULL];
	NSString *list = WORK @"/sources.list";
	[@"deb [trusted=yes] https://repo.getsileo.app/ ./\ndeb [trusted=yes] https://ellekit.space/ ./\n" writeToFile:list atomically:NO encoding:NSUTF8StringEncoding error:NULL];
	NSArray *opt = @[ @"-o", [@"Dir::Etc::sourcelist=" stringByAppendingString:list], @"-o", @"Dir::Etc::sourceparts=-", @"-o", @"Dir::State::lists=" WORK @"/lists",
		@"-o", @"Dir::Cache=" WORK, @"-o", @"APT::Sandbox::User=root", @"-o", @"Acquire::Languages=none", @"-o", @"Acquire::Retries=2" ];
	if (chdir(WORK.fileSystemRepresentation) != 0)
		fail(@"No room to work in /var/jb.");

	progress(5, @"Asking the repositories");
	int e = run([@[ apt ] arrayByAddingObjectsFromArray:[opt arrayByAddingObject:@"update"]], nil);
	if (e)
		fail([@"The repositories did not answer: " stringByAppendingString:last_words()]);
	NSMutableArray<NSString *> *files = [NSMutableArray array];
	int at = 25;
	for (NSString *name in @[ @"ellekit", @"org.coolstar.sileo" ]) {
		NSArray<NSString *> *p = packages()[name];
		progress(at, [@"Downloading " stringByAppendingString:[name isEqualToString:@"ellekit"] ? @"ElleKit" : @"Sileo"]);
		at += 25;
		e = run([@[ apt ] arrayByAddingObjectsFromArray:[opt arrayByAddingObjectsFromArray:@[ @"download", [NSString stringWithFormat:@"%@=%@", name, p[0]] ]]], nil);
		NSString *got = nil;
		for (NSString *f in [fm contentsOfDirectoryAtPath:WORK error:NULL])
			if ([f hasPrefix:[name stringByAppendingString:@"_"]] && [f hasSuffix:@".deb"])
				got = [WORK stringByAppendingPathComponent:f];
		if (e || !got)
			fail([NSString stringWithFormat:@"%@ %@ is not to be had: %@", name, p[0], last_words()]);
		if (![sha256(got) isEqualToString:p[1]])
			fail([NSString stringWithFormat:@"%@ %@ is not the file it should be. Nothing was installed.", name, p[0]]);
		[files addObject:got];
	}

	progress(75, @"Checking");
	e = run(@[ deb, @"-e", files[0], WORK @"/control" ], nil);
	NSString *script = [NSString stringWithContentsOfFile:WORK @"/control/postinst" encoding:NSUTF8StringEncoding error:NULL];
	if (e || (script && ![script containsString:MARK]))
		fail(@"This ElleKit would change launchd. Nothing was installed.");
	[[NSData data] writeToFile:JB @"/" MARK atomically:NO];

	progress(80, @"Installing");
	if (there(JB @"/usr/libexec/firmware"))
		(void)run(@[ JB @"/usr/libexec/firmware" ], nil);		/* tells dpkg which iOS this is; both ask */
	e = run(@[ dpkg, @"-i", files[0], files[1] ], nil);
	if (!there(INJECTOR) || !there(SILEO))
		fail([@"dpkg did not install them: " stringByAppendingString:last_words()]);
	if (e)
		fprintf(stderr, "dpkg: %d, but both are there\n", e);
	/* for Sileo's own list; Sileo shows them as sources */
	NSString *src = JB @"/etc/apt/sources.list.d/sileo.sources";
	if (!there(src))
		[@"Types: deb\nURIs: https://repo.getsileo.app/\nSuites: ./\nComponents:\n\nTypes: deb\nURIs: https://ellekit.space/\nSuites: ./\nComponents:\n\n" writeToFile:src
		    atomically:NO encoding:NSUTF8StringEncoding error:NULL];
	[fm removeItemAtPath:WORK error:NULL];

	progress(92, @"Telling the Home Screen");
	NSString *ls = @"/var/local/bin/lsreg";
	(void)run(@[ ls, SILEO ], nil);
	(void)run(@[ ls, SILEO ], @[ @"LSREG_UID=501" ]);
	progress(97, @"Turning tweaks on");
	turn(YES);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSString *verb = argc == 2 ? @(argv[1]) : @"";
		signal(SIGPIPE, SIG_IGN);
		umask(022);
		if (geteuid() != 0)
			fail(@"only root can do that");
		if ([verb isEqualToString:@"status"]) {
			const char *tw = "/var/jb/usr/lib/TweakInject";
			NSUInteger n = 0;
			for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@(tw) error:NULL])
				n += [f hasSuffix:@".dylib"];
			printf("paired=1\nsileo=%d\nellekit=%d\non=%d\nsafe=%d\nrunning=%d\ntweaks=%lu\n", there(SILEO), there(INJECTOR), there(ON), there(SAFE), flag("kern.sweet_tweaks") == 1,
			    (unsigned long)n);
		} else if ([verb isEqualToString:@"install"]) {
			install();
		} else if ([verb isEqualToString:@"on"] || [verb isEqualToString:@"off"]) {
			turn([verb isEqualToString:@"on"]);
		} else if ([verb isEqualToString:@"remove"]) {
			turn(NO);
			progress(30, @"Removing");
			if (run(@[ JB @"/usr/bin/dpkg", @"-r", @"org.coolstar.sileo" ], nil) != 0 && there(SILEO))
				fail([@"Sileo was not removed: " stringByAppendingString:last_words()]);
			(void)run(@[ JB @"/usr/bin/dpkg", @"-r", @"ellekit" ], nil);	/* stays when installed tweaks need it; the switch is off */
			(void)run(@[ @"/var/local/bin/lsreg", @"-r" ], @[ @"LSREG_UID=501" ]);
		} else
			fail(@"no such request");
		printf("ok\n");
	}
	return 0;
}
