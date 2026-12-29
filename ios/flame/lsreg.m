/*
 * lsreg: LaunchServices registration on the phone (no uicache on iOS).
 *   lsreg APP_PATH...        register apps (e.g. /Applications/Calculator.app)
 *   lsreg -u APP_PATH...     unregister
 *   lsreg -r                 rebuild the app databases (system + internal + user)
 *   lsreg -q BUNDLEID        is it known? (exit status 0: yes)
 *   lsreg -t BUNDLEID        what is it? prints the type and the path; exit status 0: a user's app, 3: another kind, 1: not known
 *   lsreg -c BUNDLEID        an app folder of the container service for it (made when there is none): prints the path
 *   lsreg -D BUNDLEID        that folder is destroyed, with what is in it
 *   lsreg -s                 LaunchServices asks installd which user apps there are
 *   lsreg -U BUNDLEID        uninstall a user's app, as the Home Screen does
 *   lsreg -l                 list installed apps: bundle id, type, path
 *   lsreg -p APPEX...        register plugins (.appex) by themselves
 * Signed with com.apple.migrationpluginwrapper's entitlements.
 */
#import <Foundation/Foundation.h>
#include <stdlib.h>
#include <unistd.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <objc/message.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)unregisterApplication:(NSURL *)url;
- (BOOL)registerPlugin:(NSURL *)url;
- (BOOL)_LSPrivateRebuildApplicationDatabasesForSystemApps:(BOOL)s internal:(BOOL)i user:(BOOL)u;
- (NSArray *)allInstalledApplications;
- (void)_LSPrivateSyncWithMobileInstallation;
- (BOOL)uninstallContainerizedApplicationWithIdentifier:(NSString *)bid options:(NSDictionary *)o error:(NSError **)e progressBlock:(id)b;
@end

@interface MCMContainer : NSObject		/* MobileContainerManager.framework; MCMAppContainer: the folder an app's program is in */
+ (instancetype)containerWithIdentifier:(NSString *)bid createIfNecessary:(BOOL)c existed:(BOOL *)existed error:(NSError **)e;
- (void)destroyContainerWithCompletion:(void (^)(NSError *))done;
- (NSURL *)url;
@end

@interface LSApplicationProxy : NSObject
- (NSString *)applicationIdentifier;
- (NSString *)applicationType;
- (NSURL *)bundleURL;
- (BOOL)isPlaceholder;
@end

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (getenv("LSREG_UID")) {	/* e.g. 501 = mobile, whose database SpringBoard uses */
			setgid(atoi(getenv("LSREG_UID")));
			setuid(atoi(getenv("LSREG_UID")));
		}
		LSApplicationWorkspace *ws = [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
		if (argc < 2) {
			fprintf(stderr, "usage: lsreg [-u] APP... | -r | -l | -s | -q | -t | -c | -D | -U BUNDLEID\n");
			return 2;
		}
		if (!strcmp(argv[1], "-r")) {
			BOOL ok = [ws _LSPrivateRebuildApplicationDatabasesForSystemApps:YES internal:YES user:YES];
			printf("rebuild -> %d\n", ok);
			return !ok;
		}
		if (!strcmp(argv[1], "-l")) {
			for (LSApplicationProxy *p in [ws allInstalledApplications])
				printf("%-45s %-8s %s%s\n", p.applicationIdentifier.UTF8String, p.applicationType.UTF8String,
				       p.bundleURL.path.UTF8String, p.isPlaceholder ? " (placeholder)" : "");
			return 0;
		}
		if (!strcmp(argv[1], "-q")) {
			for (LSApplicationProxy *p in [ws allInstalledApplications])
				if (argc > 2 && !strcmp(p.applicationIdentifier.UTF8String ?: "", argv[2]) && !p.isPlaceholder)
					return 0;
			return 1;
		}
		if (!strcmp(argv[1], "-t") && argc > 2) {
			for (LSApplicationProxy *p in [ws allInstalledApplications])
				if (!strcmp(p.applicationIdentifier.UTF8String ?: "", argv[2]) && !p.isPlaceholder) {
					printf("%s %s\n", p.applicationType.UTF8String, p.bundleURL.path.UTF8String);
					return [p.applicationType isEqualToString:@"User"] ? 0 : 3;
				}
			return 1;
		}
		if ((!strcmp(argv[1], "-c") || !strcmp(argv[1], "-D")) && argc > 2) {
			const BOOL make = argv[1][1] == 'c';
			BOOL existed = NO;
			NSError *e = nil;
			dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
			Class k = NSClassFromString(@"MCMAppContainer");
			if (![k respondsToSelector:@selector(containerWithIdentifier:createIfNecessary:existed:error:)]) {
				fprintf(stderr, "lsreg: no MCMAppContainer here\n");
				return 1;
			}
			MCMContainer *c = [k containerWithIdentifier:@(argv[2]) createIfNecessary:make existed:&existed error:&e];
			if (!c.url) {
				fprintf(stderr, "lsreg: no app folder for %s: %s\n", argv[2], e.description.UTF8String ?: "no reason given");
				return 1;
			}
			if (make) {
				printf("%s\n", c.url.path.UTF8String);
				return 0;
			}
			dispatch_semaphore_t s = dispatch_semaphore_create(0);
			__block int bad = 1;
			[c destroyContainerWithCompletion:^(NSError *x) {
				bad = x != nil;
				if (x)
					fprintf(stderr, "lsreg: %s\n", x.description.UTF8String);
				dispatch_semaphore_signal(s);
			}];
			dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
			return bad;
		}
		if (!strcmp(argv[1], "-s")) {
			if (![ws respondsToSelector:@selector(_LSPrivateSyncWithMobileInstallation)]) {
				fprintf(stderr, "lsreg: no sync here\n");
				return 1;
			}
			[ws _LSPrivateSyncWithMobileInstallation];
			return 0;
		}
		if (!strcmp(argv[1], "-U") && argc > 2) {
			NSError *e = nil;
			if (![ws respondsToSelector:@selector(uninstallContainerizedApplicationWithIdentifier:options:error:progressBlock:)]) {
				fprintf(stderr, "lsreg: no uninstall here\n");
				return 1;
			}
			const BOOL ok = [ws uninstallContainerizedApplicationWithIdentifier:@(argv[2]) options:nil error:&e progressBlock:nil];
			fprintf(stderr, "uninstall %s -> %d %s\n", argv[2], ok, e.description.UTF8String ?: "");
			return !ok;
		}
		if (!strcmp(argv[1], "-p")) {
			int bad = 0;
			for (int i = 2; i < argc; i++) {
				/* what -registerPlugin: does, keeping the status it throws away */
				NSURL *u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[i]]];
				/* not exported: -registerPlugin: calls it with bl at +0x28, target = start + 0x334 (20H392) */
				IMP imp = [ws methodForSelector:@selector(registerPlugin:)];
				printf("registerPlugin: at %p\n", (void *)imp);
				if (!imp)
					return 1;
				uint32_t bl = *(uint32_t *)((char *)imp + 0x28);
				int (*reg)(NSURL *, NSDictionary *) = (bl >> 26) == 0x25 ?
					(void *)((char *)imp + 0x28 + ((int32_t)(bl << 6) >> 4)) : NULL;
				int st = reg ? reg(u, nil) : -1;
				printf("register plugin %s -> %d\n", argv[i], st);
				bad += st != 0;
			}
			return bad != 0;
		}
		BOOL un = !strcmp(argv[1], "-u");
		int bad = 0;
		for (int i = un ? 2 : 1; i < argc; i++) {
			NSURL *u = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[i]]];
			BOOL ok = un ? [ws unregisterApplication:u] : [ws registerApplication:u];
			printf("%s %s -> %d\n", un ? "unregister" : "register", argv[i], ok);
			bad += !ok;
		}
		return bad != 0;
	}
}
