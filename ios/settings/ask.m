/* One request to relish-settingsd, and words for the log; for the Relish app, our part of Settings (prefs.m) and Touch ID in apps (touchid.m). MIT. */
#import "relish.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

NSArray<NSString *> *relish_ask(NSString *line, int seconds, void (^each)(NSString *line), NSString **why)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strlcpy(a.sun_path, "/var/run/relish-settings.sock", sizeof(a.sun_path));
	const int s = socket(AF_UNIX, SOCK_STREAM, 0);
	NSMutableData *d = [NSMutableData data];
	if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
		const struct timeval tv = { .tv_sec = seconds };
		char b[1024];
		ssize_t n;
		size_t said = 0;
		NSData *out = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
		(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)write(s, out.bytes, out.length);
		while ((n = read(s, b, sizeof(b))) > 0) {
			[d appendBytes:b length:(NSUInteger)n];
			const char *p = d.bytes, *e;
			while (each && (e = memchr(p + said, '\n', d.length - said))) {
				NSString *l = [[NSString alloc] initWithBytes:p + said length:(NSUInteger)(e - p) - said encoding:NSUTF8StringEncoding];
				said = (size_t)(e - p) + 1;
				if (l)
					each(l);
			}
		}
	}
	if (s >= 0)
		close(s);
	NSString *t = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
	NSMutableArray *l = [[t componentsSeparatedByString:@"\n"] mutableCopy];
	[l removeObject:@""];
	NSString *last = l.lastObject;
	if ([last isEqualToString:@"ok"]) {
		[l removeLastObject];
		return l;
	}
	if (why)
		*why = [last hasPrefix:@"error "] ? [last substringFromIndex:6] : last ? @"The Relish helper stopped answering." :
		    @"The Relish helper is not running. It starts with the phone.";
	return nil;
}

void
relish_note(NSString *what)
{
	const int fd = open("/var/local/gl.log", O_WRONLY | O_APPEND);
	if (fd >= 0) {
		NSData *d = [[NSString stringWithFormat:@"%s[%d]: %@\n", strcmp(getprogname(), "coreauthd") ? "ENROLL" : "TOUCHID", getpid(), what] dataUsingEncoding:NSUTF8StringEncoding];
		(void)!write(fd, d.bytes, d.length);
		close(fd);
	}
}

@implementation RelishQuiet
- (NSMethodSignature *)methodSignatureForSelector:(SEL)s { return [super methodSignatureForSelector:s] ?: [NSMethodSignature signatureWithObjCTypes:"@@:"]; }
- (void)forwardInvocation:(NSInvocation *)i
{
	void *none = NULL;
	relish_note([NSString stringWithFormat:@"iOS asked for %@", NSStringFromSelector(i.selector)]);
	[i setReturnValue:&none];
}
@end
