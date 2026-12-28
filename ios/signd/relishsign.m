/*
 * relishsign.dylib, loaded by the apps that sign their requests to Apple (Stocks, its widget, newsd, the Weather widget, the
 * App Store and its helpers; signd-install.sh has the list). It asks relish-signd instead of iOS's CoreFP, which fails on
 * these phones (-42184). In iOS 27.2 every signature AppleMediaServices makes passes one of two places:
 *   +[AMSMescal signaturePromiseFromData:type:bag:]   given data (NewsCore's FCMescalSignature and so StocksCore, Weather)
 *   -[AMSMescalSession signData:bag:]                 a whole request (signaturePromiseFromRequest:, the App Store)
 * For the App Store's pages, two more:
 *   - Apple's settings tell the App Store to use tokens backed by a Private Access Token, which needs a phone that Apple
 *     attests. Without one iOS asked for a new store token before every single request. Now it takes its ordinary way at
 *     once: one token, kept until it runs out.
 *   - Apple's server turns some requests down with 429 (too many). iOS showed "Cannot Connect" then; now it waits 1, 2 and
 *     4 seconds and asks again, at most three times. iOS itself allows one retry per request (AMSErrorDomain 306 after
 *     that), so its count is put back to 0 before each of ours.
 * For Siri (assistantd): its login to Apple's Siri server is a SAP session as well; -[ADDeviceAuthenticationSessionV1 init]
 * ended at -42184. The steps (exchange, sign, end) go to relish-signd; assistantd talks to its server itself. The same in
 * Osprey, the library under some of Siri's speech services. Siri keeps a login before its server has accepted it and would send
 * a refused one for ever: a refused login is thrown away here. The server's reasons go to relish-signd's log (iOS hides them).
 * Nothing else is changed: checks of Apple's own signatures, Absinthe, sign-in and FairPlay stay as they are.
 * Project Relish, MIT.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include "sign_client.h"

@interface AMSMutablePromise : NSObject
- (void)finishWithResult:(id)result;
- (void)finishWithError:(NSError *)error;
@end
@interface AMSURLAction : NSObject
+ (id)retryAction;
@end
@interface AMSURLTaskInfo : NSObject
+ (instancetype)taskInfoForTask:(NSURLSessionTask *)task;
@property NSInteger retryCount;
@end

static id promise_signature(NSData *data)
{
	AMSMutablePromise *promise = [[NSClassFromString(@"AMSMutablePromise") alloc] init];
	NSData *input = [data copy];

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		char err[256] = "";
		uint32_t n = 0;
		uint8_t *s = signd_ask('S', getprogname(), input.bytes, (uint32_t)input.length, &n, err, sizeof(err));
		if (s && n)
			[promise finishWithResult:[NSData dataWithBytes:s length:n]];
		else
			[promise finishWithError:[NSError errorWithDomain:@"RelishSign" code:1
				userInfo:@{ NSLocalizedDescriptionKey: @(err) ?: @"no signature" }]];
		free(s);
	});
	return promise;
}

static id from_data(id self, SEL cmd, NSData *data, NSInteger type, id bag) { return promise_signature(data); }
static id session_sign(id self, SEL cmd, NSData *data, id bag) { return promise_signature(data); }
static id no_clients(id self, SEL cmd) { return @[]; }

static void (*old_response)(id, SEL, NSURLResponse *, NSURLSessionTask *, void (^)(id));

// how often this address was turned down in a row (0: not, or too often to go on)
static int turned_down(NSString *url, BOOL now)
{
	static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *seen;
	double t = CFAbsoluteTimeGetCurrent();

	if (!url)
		return 0;
	@synchronized ([NSURLSession class]) {
		seen = seen ?: [NSMutableDictionary dictionary];
		NSArray<NSNumber *> *s = seen[url];
		int n = s && t - s[1].doubleValue < 30 ? s[0].intValue + 1 : 1;
		if (!now || n > 3) {
			[seen removeObjectForKey:url];
			return 0;
		}
		seen[url] = @[ @(n), @(t) ];
		return n;
	}
}

static void response(id self, SEL cmd, NSURLResponse *r, NSURLSessionTask *task, void (^done)(id))
{
	BOOL http = [r isKindOfClass:[NSHTTPURLResponse class]];
	BOOL full = http && ((NSHTTPURLResponse *)r).statusCode == 429 && [task.originalRequest.HTTPMethod isEqualToString:@"GET"];
	int n = turned_down(task.originalRequest.URL.absoluteString, full);

	if (!n) {
		old_response(self, cmd, r, task, done);
		return;
	}
	int64_t wait = (1LL << (n - 1)) * NSEC_PER_SEC + arc4random_uniform(500) * NSEC_PER_MSEC;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		((AMSURLTaskInfo *)[NSClassFromString(@"AMSURLTaskInfo") taskInfoForTask:task]).retryCount = 0;
		done([NSClassFromString(@"AMSURLAction") retryAction]);
		char say[64], err[256];
		uint32_t len;
		snprintf(say, sizeof(say), "429 from Apple, waited %.1f s, try %d of 3", wait / 1e9, n);
		free(signd_ask('H', getprogname(), say, (uint32_t)strlen(say), &len, err, sizeof(err)));
	});
}

// a SAP session of the app's own, kept by relish-signd under 8 random bytes
static const char session_key;

static NSData *session_ask(id self, char what, NSData *data, NSError **error)
{
	NSData *key = objc_getAssociatedObject(self, &session_key);
	if (!key) {
		uint8_t k[8];
		arc4random_buf(k, sizeof(k));
		key = [NSData dataWithBytes:k length:sizeof(k)];
		objc_setAssociatedObject(self, &session_key, key, OBJC_ASSOCIATION_RETAIN);
	}
	NSMutableData *input = [key mutableCopy];
	if (data)
		[input appendData:data];
	char err[256] = "";
	uint32_t n = 0;
	uint8_t *s = signd_ask(what, getprogname(), input.bytes, (uint32_t)input.length, &n, err, sizeof(err));
	NSData *out = s ? [NSData dataWithBytes:s length:n] : nil;
	free(s);
	if (!out && error)
		*error = [NSError errorWithDomain:@"RelishSign" code:3 userInfo:@{ NSLocalizedDescriptionKey: @(err) ?: @"no answer" }];
	return out;
}

static BOOL is_osprey(id self) { return object_getClass(self) == objc_getClass("OspreyMescalSession"); }

// the object's own number for how far it is
static void session_state(id self, long state)
{
	Ivar v = class_getInstanceVariable(object_getClass(self), is_osprey(self) ? "_state" : "_sessionState");
	if (v)
		*(long *)((char *)(__bridge void *)self + ivar_getOffset(v)) = state;
}

static void *session_init(void *self, SEL cmd)	// an init keeps what it was given: plain pointers, nothing for ARC to do
{
	if (is_osprey((__bridge id)self))
		session_state((__bridge id)self, 1);
	return self;
}

static void session_end(id self, SEL cmd)
{
	NSData *key = objc_getAssociatedObject(self, &session_key);
	session_state(self, 0);
	if (!key)
		return;
	objc_setAssociatedObject(self, &session_key, nil, OBJC_ASSOCIATION_RETAIN);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{	// called from dealloc too: the block must not hold self
		char err[256];
		uint32_t n;
		free(signd_ask('D', getprogname(), key.bytes, (uint32_t)key.length, &n, err, sizeof(err)));
	});
}

static NSData *session_exchange(id self, SEL cmd, NSData *data, NSError **error)
{
	NSData *out = session_ask(self, 'X', data, error);
	if (out.length < 1) {
		session_end(self, cmd);
		return nil;
	}
	BOOL more = *(const uint8_t *)out.bytes == 1;
	session_state(self, (more ? 1 : 2) + (is_osprey(self) ? 1 : 0));
	return [out subdataWithRange:NSMakeRange(1, out.length - 1)];
}

static NSData *session_sign_data(id self, SEL cmd, NSData *data, NSError **error) { return session_ask(self, 'Z', data, error); }

static BOOL replace(const char *class, const char *selector, BOOL of_class, IMP imp)
{
	Class c = objc_getClass(class);
	Method m = of_class ? class_getClassMethod(c, sel_registerName(selector)) : class_getInstanceMethod(c, sel_registerName(selector));
	if (m)
		method_setImplementation(m, imp);
	return m != NULL;
}

// ---- Siri's talk with its server (assistantd)
#define SIRI_TEST "/var/tmp/relish-siri-test"	// there while signd-install.sh --test Siri runs: a fresh login, and what arrives

@interface NSObject (RelishSiri)
- (id)_account;
- (void)setValidationData:(id)data;
- (void)setValidationExpiration:(id)date;
- (void)save;
- (id)valueForKey:(NSString *)key;
- (id)reason;
- (id)sessionInfo;
- (id)validityDuration;
@end

static void tell_as(char what, NSString *text)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		const char *s = text.UTF8String;
		char err[256];
		uint32_t n;
		free(signd_ask(what, getprogname(), s, (uint32_t)strlen(s), &n, err, sizeof(err)));
	});
}
static void tell(NSString *text) { tell_as('H', text); }

static void forget_login(id session)
{
	id account = [session _account];
	[account setValidationData:nil];
	[account setValidationExpiration:nil];
	[account save];
}

static void (*old_refused)(id, SEL, id), (*old_failed)(id, SEL, id), (*old_info)(id, SEL, id), (*old_loaded)(id, SEL, id);
static void (*old_received)(id, SEL, id, id);
static id (*old_saved_login)(id, SEL);

static void refused(id self, SEL cmd, id object)
{
	tell_as('N', [NSString stringWithFormat:@"Siri's server REFUSED the login, code %@; saved login thrown away", [object valueForKey:@"errorCode"]]);
	forget_login(self);
	old_refused(self, cmd, object);
}

static void failed(id self, SEL cmd, id object)
{
	tell([NSString stringWithFormat:@"Siri's server: a command failed, code %@, reason %@", [object valueForKey:@"errorCode"], [object reason]]);
	old_failed(self, cmd, object);
}

static void session_info(id self, SEL cmd, id object)
{
	tell([NSString stringWithFormat:@"Siri's server gave a session: %lu bytes, good for %@ s",
	    (unsigned long)[(NSData *)[object sessionInfo] length], [object validityDuration]]);
	old_info(self, cmd, object);
}

static void assistant_loaded(id self, SEL cmd, id object)
{
	tell_as('Y', @"Siri's server ACCEPTED the login");
	old_loaded(self, cmd, object);
}

static void received(id self, SEL cmd, id connection, id object)
{
	if (!access(SIRI_TEST, F_OK))
		tell([NSString stringWithFormat:@"from Siri's server: %s", object_getClassName(object)]);
	old_received(self, cmd, connection, object);
}

static id saved_login(id self, SEL cmd)
{
	static BOOL done;
	if (!done && !access(SIRI_TEST, F_OK)) {
		done = YES;
		forget_login(self);
		tell(@"Siri: a fresh login for the test");
		return nil;
	}
	id data = old_saved_login(self, cmd);
	if (data)
		tell([NSString stringWithFormat:@"Siri sends its saved login (%lu bytes)", (unsigned long)[(NSData *)data length]]);
	return data;
}

static BOOL wrap(const char *class, const char *selector, IMP imp, void *old)
{
	Method m = class_getInstanceMethod(objc_getClass(class), sel_registerName(selector));
	if (!m)
		return NO;
	*(IMP *)old = method_getImplementation(m);
	method_setImplementation(m, imp);
	return YES;
}

static BOOL siri_server(void)
{
	const char *c = "ADSessionRemoteServer";
	return wrap(c, "_saSessionValidationFailed:", (IMP)refused, &old_refused) && wrap(c, "_saCommandFailed:", (IMP)failed, &old_failed) &&
	    wrap(c, "_saCreateSessionInfoResponse:", (IMP)session_info, &old_info) &&
	    wrap(c, "_saAssistantLoaded:", (IMP)assistant_loaded, &old_loaded) &&
	    wrap(c, "didReceiveAceObject:object:", (IMP)received, &old_received) &&
	    wrap(c, "_cachedValidationData", (IMP)saved_login, &old_saved_login);
}

static BOOL own_sessions(const char *class)
{
	return replace(class, "init", NO, (IMP)session_init) && replace(class, "invalidate", NO, (IMP)session_end) &&
	    replace(class, "_exchangeData:error:", NO, (IMP)session_exchange) &&
	    replace(class, "signData:error:", NO, (IMP)session_sign_data);
}

__attribute__((constructor)) static void relishsign_init(void)
{
	dlopen("/System/Library/PrivateFrameworks/AppleMediaServices.framework/AppleMediaServices", RTLD_LAZY);
	BOOL p = class_getInstanceMethod(objc_getClass("AMSMutablePromise"), @selector(finishWithResult:)) != NULL;
	BOOL d = p && replace("AMSMescal", "signaturePromiseFromData:type:bag:", YES, (IMP)from_data);
	BOOL s = p && replace("AMSMescalSession", "signData:bag:", NO, (IMP)session_sign);
	BOOL t = replace("AMSMediaTokenServiceBagProperties", "anonymousRateLimitingClientIds", NO, (IMP)no_clients);
	Method m = class_getInstanceMethod(objc_getClass("AMSMediaProtocolHandler"), sel_registerName("handleResponse:task:completionHandler:"));
	Class info = objc_getClass("AMSURLTaskInfo");
	BOOL w = m && class_getClassMethod(objc_getClass("AMSURLAction"), @selector(retryAction)) &&
	    class_getClassMethod(info, @selector(taskInfoForTask:)) && class_getInstanceMethod(info, @selector(setRetryCount:));
	if (w) {
		old_response = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)response);
	}
	BOOL siri = NO, speech = NO;
	if (!strcmp(getprogname(), "assistantd")) {	// both classes have an init of their own
		dlopen("/System/Library/PrivateFrameworks/Osprey.framework/Osprey", RTLD_LAZY);
		siri = objc_getClass("ADDeviceAuthenticationSessionV1") && own_sessions("ADDeviceAuthenticationSessionV1");
		siri = siri && siri_server();
		speech = objc_getClass("OspreyMescalSession") && own_sessions("OspreyMescalSession");
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		char say[160], err[256];
		snprintf(say, sizeof(say), "loaded: data %s, requests %s, one token %s, wait on 429 %s%s%s", d ? "yes" : "NO",
			s ? "yes" : "NO", t ? "yes" : "NO", w ? "yes" : "NO",
			siri ? ", Siri's login" : "", speech ? ", Siri's speech" : "");
		uint32_t n;
		free(signd_ask('H', getprogname(), say, (uint32_t)strlen(say), &n, err, sizeof(err)));
	});
}
