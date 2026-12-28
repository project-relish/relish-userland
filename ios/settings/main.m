/*
 * Relish: the port's own settings, on the Home Screen. What needs root goes to relish-settingsd (relish-settingsd.c) over its socket,
 * one line a request; iOS's own two accessibility switches go through libAccessibility; the readings are the kernel's sysctls.
 * Installed by ProjectRelish/scripts/ios/app-install.sh. MIT.
 */
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

/* one request; the answer's lines without the last, nil with *why when it was not "ok" */
static NSArray<NSString *> *ask(NSString *line, NSString **why)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strlcpy(a.sun_path, "/var/run/relish-settings.sock", sizeof(a.sun_path));
	const int s = socket(AF_UNIX, SOCK_STREAM, 0);
	NSMutableData *d = [NSMutableData data];
	if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
		const struct timeval tv = { .tv_sec = 20 };
		char b[1024];
		ssize_t n;
		NSData *out = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
		(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		(void)write(s, out.bytes, out.length);
		while ((n = read(s, b, sizeof(b))) > 0)
			[d appendBytes:b length:(NSUInteger)n];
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
		*why = [last hasPrefix:@"error "] ? [last substringFromIndex:6] : @"The Relish helper is not running. It starts with the phone.";
	return nil;
}

static NSString *text(const char *name)
{
	char b[2048] = "";
	size_t n = sizeof(b) - 1;
	return sysctlbyname(name, b, &n, NULL, 0) == 0 ? [NSString stringWithUTF8String:b] : nil;
}

static NSString *match(NSString *s, NSString *pattern)
{
	if (!s)
		return nil;
	NSRegularExpression *r = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:NULL];
	NSTextCheckingResult *m = [r firstMatchInString:s options:0 range:NSMakeRange(0, s.length)];
	return m ? [s substringWithRange:[m rangeAtIndex:1]] : nil;
}

typedef NS_ENUM(NSInteger, Kind) { Choice, Pair, Switch, Accessibility, Link, Reading, Action };

@interface Row : NSObject
@property (nonatomic) Kind kind;
@property (nonatomic, copy) NSString *title, *detail, *key, *value;
@property (nonatomic, copy) NSString *question;		/* asked before it is done */
@end
@implementation Row
@end

static Row *row(Kind kind, NSString *title, NSString *detail, NSString *key, NSString *value, NSString *question)
{
	Row *r = [Row new];
	r.kind = kind;
	r.title = title;
	r.detail = detail;
	r.key = key;
	r.value = value;
	r.question = question;
	return r;
}

/* libAccessibility: Settings > Accessibility's own switches */
static unsigned char axs_get(NSString *what)
{
	unsigned char (*f)(void) = dlsym(RTLD_DEFAULT, [NSString stringWithFormat:@"_AXS%@Enabled", what].UTF8String);
	return f ? f() : 0;
}

static void axs_set(NSString *what, BOOL on)
{
	void (*f)(unsigned char) = dlsym(RTLD_DEFAULT, [NSString stringWithFormat:@"_AXSSet%@Enabled", what].UTF8String);
	if (f)
		f(on);
}

@interface SettingsController : UITableViewController
@property (nonatomic, strong) NSArray<NSString *> *heads, *foots;
@property (nonatomic, strong) NSArray<NSArray<Row *> *> *rows;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *values;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *readings;
@property (nonatomic, strong) NSTimer *timer;
@property (nonatomic) BOOL helper;
@end

@implementation SettingsController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Relish";
	self.navigationController.navigationBar.prefersLargeTitles = YES;
	self.values = [NSMutableDictionary dictionary];
	self.readings = [NSMutableDictionary dictionary];
	dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW);
	NSString *closes = @"The screen goes black for a few seconds and open apps close.";
	self.heads = @[ @"Resolution", @"Screen", @"Speed", @"Battery", @"Right now", @"Restart" ];
	self.foots = @[
		@"The panel always shows 1440 × 3120; this is what iOS draws. More pixels are sharper and slower. If the Home Screen does "
		 "not come back, or you restart before opening this app again, the phone returns to Fast.",
		@"Liquid Glass opens Settings.",
		@"Full speed makes the phone warm and empties the battery sooner.",
		@"Wi-Fi sleep: messages can arrive a fraction of a second later while the phone is locked.",
		@"",
		@"The bootloader's menu starts iOS, macOS or Android and has its own Options.",
	];
	self.rows = @[
		@[
			row(Choice, @"Fast", @"828 × 1792, as iPhone 11", @"size", @"828x1792", closes),
			row(Choice, @"Sharp", @"1179 × 2556, as iPhone 14 Pro", @"size", @"1179x2556", closes),
			row(Choice, @"Sharpest", @"1320 × 2868, as iPhone 16 Pro Max: more fits on it", @"size", @"1320x2868", closes),
		],
		@[
			row(Pair, @"Refresh rate", nil, @"hz", @"60 90", closes),
			row(Accessibility, @"Reduce transparency", nil, @"EnhanceBackgroundContrast", nil, nil),
			row(Accessibility, @"Reduce motion", nil, @"ReduceMotion", nil, nil),
			row(Link, @"Liquid Glass", nil, @"App-prefs:DISPLAY", nil, nil),
		],
		@[
			row(Switch, @"Speed up on touch", @"Processor to the top while you touch and scroll", @"boost", nil, nil),
			row(Switch, @"Full speed all the time", @"Processor and graphics never slow down", @"fullspeed", nil, nil),
		],
		@[
			row(Switch, @"Rest the hardware", @"Panel, display chip and memory, with the screen off", @"offsave", nil, nil),
			row(Switch, @"Wi-Fi sleep", @"The radio rests between beacons, with the screen off", @"wifisleep", nil, nil),
			row(Switch, @"Storage sleep", @"Its link rests when idle, screen on or off", @"disksleep", nil, nil),
		],
		@[
			row(Reading, @"Battery", nil, @"battery", nil, nil),
			row(Reading, @"Processor", nil, @"cpu", nil, nil),
			row(Reading, @"Graphics", nil, @"gpu", nil, nil),
			row(Reading, @"Graphics memory", nil, @"pool", nil, nil),
			row(Reading, @"Display", nil, @"display", nil, nil),
		],
		@[
			row(Action, @"Restart the Home Screen", nil, @"respring", nil, closes),
			row(Action, @"Restart Wi-Fi", nil, @"wifi", nil, nil),
			row(Action, @"Restart the phone", nil, @"restart", nil, @"The phone restarts."),
			row(Action, @"Restart into the bootloader", nil, @"bootloader", nil, @"The phone restarts into fastboot, for flashing."),
		],
	];
	[self read];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self load];
	__weak SettingsController *me = self;
	self.timer = [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *t) {
		if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
			return;
		[me read];
		for (UITableViewCell *c in me.tableView.visibleCells) {
			NSIndexPath *p = [me.tableView indexPathForCell:c];
			if (p && me.rows[(NSUInteger)p.section][(NSUInteger)p.row].kind == Reading)
				[me fill:c with:me.rows[(NSUInteger)p.section][(NSUInteger)p.row]];
		}
	}];
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	[self.timer invalidate];
}

- (void)load
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray *l = ask(@"get", &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			self.helper = l != nil;
			for (NSString *s in l) {
				NSRange e = [s rangeOfString:@"="];
				if (e.location != NSNotFound)
					self.values[[s substringToIndex:e.location]] = [s substringFromIndex:e.location + 1];
			}
			self.navigationItem.prompt = l ? nil : why;
			[self.tableView reloadData];
		});
	});
}

- (void)read
{
	NSString *g = text("kern.sweet_gauge"), *c = text("kern.sweet_cpufreq_stats"), *u = text("kern.sweet_gpufreq_stats");
	NSString *ma = match(g, @" mV (-?\\d+) mA"), *soc = match(g, @"soc (\\d+)%"), *deg = match(g, @"mA (-?[0-9.]+) C");
	self.readings[@"battery"] = ma ? [NSString stringWithFormat:@"%@ %%, %@ mA, %@ °C", soc ?: @"?", ma, deg ?: @"?"] : @"no reading";
	NSMutableArray *mhz = [NSMutableArray array];
	for (NSString *part in [c componentsSeparatedByString:@" | "]) {
		NSString *m = match(part, @": (\\d+) MHz");
		if (m)
			[mhz addObject:m];
	}
	self.readings[@"cpu"] = mhz.count ? [[mhz componentsJoinedByString:@" / "] stringByAppendingString:@" MHz"] : @"no reading";
	NSString *khz = match(u, @" (\\d+) kHz");
	self.readings[@"gpu"] = khz ? [NSString stringWithFormat:@"%ld MHz, %@ %% busy", (long)khz.integerValue / 1000,
	    match(u, @"busy (\\d+)%") ?: @"?"] : @"no reading";
	NSString *pool = text("kern.sweet_gpu_pool");
	self.readings[@"pool"] = pool ? [NSString stringWithFormat:@"%@ of %@ MB free", match(pool, @"free (\\d+) MB") ?: @"?", match(pool, @"pool (\\d+) MB") ?: @"?"] : @"no reading";
	int us = 0;
	size_t n = sizeof(us);
	(void)sysctlbyname("kern.sweet_fb_relock", &us, &n, NULL, 0);
	NSString *size = [text("kern.sweet_fb_size") stringByReplacingOccurrencesOfString:@"x" withString:@" × "];
	self.readings[@"display"] = [NSString stringWithFormat:@"%@%@", size ?: @"828 × 1792",
	    us > 0 ? [NSString stringWithFormat:@", %.0f Hz", 1e6 / us] : @""];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t { return (NSInteger)self.rows.count; }
- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return (NSInteger)self.rows[(NSUInteger)s].count; }
- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return self.heads[(NSUInteger)s]; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s { return self.foots[(NSUInteger)s]; }

- (void)fill:(UITableViewCell *)c with:(Row *)r
{
	UIListContentConfiguration *k = r.kind == Reading ? UIListContentConfiguration.valueCellConfiguration :
	    UIListContentConfiguration.subtitleCellConfiguration;
	const BOOL root = r.kind == Choice || r.kind == Pair || r.kind == Switch || r.kind == Action;
	const BOOL on = !root || self.helper;
	k.text = r.title;
	k.secondaryText = r.kind == Reading ? self.readings[r.key] : r.detail;
	k.secondaryTextProperties.color = UIColor.secondaryLabelColor;
	if (r.kind == Action)
		k.textProperties.color = on ? self.view.tintColor : UIColor.tertiaryLabelColor;
	else if (!on)
		k.textProperties.color = UIColor.tertiaryLabelColor;
	c.contentConfiguration = k;
	c.accessoryView = nil;
	c.accessoryType = UITableViewCellAccessoryNone;
	c.selectionStyle = on && (r.kind == Choice || r.kind == Link || r.kind == Action) ? UITableViewCellSelectionStyleDefault :
	    UITableViewCellSelectionStyleNone;
	__weak SettingsController *me = self;
	if (r.kind == Choice) {
		c.accessoryType = [self.values[r.key] isEqualToString:r.value] ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
	} else if (r.kind == Link) {
		c.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	} else if (r.kind == Switch || r.kind == Accessibility) {
		UISwitch *w = [UISwitch new];
		w.on = r.kind == Switch ? [self.values[r.key] isEqualToString:@"1"] : axs_get(r.key) != 0;
		w.enabled = on;
		w.accessibilityLabel = r.title;
		[w addAction:[UIAction actionWithHandler:^(UIAction *a) {
			const BOOL now = ((UISwitch *)a.sender).on;
			if (r.kind == Accessibility)
				axs_set(r.key, now);
			else
				[me set:r.key to:now ? @"1" : @"0"];
		}] forControlEvents:UIControlEventValueChanged];
		c.accessoryView = w;
	} else if (r.kind == Pair) {
		NSArray<NSString *> *v = [r.value componentsSeparatedByString:@" "];
		UISegmentedControl *w = [[UISegmentedControl alloc] initWithItems:@[ [v[0] stringByAppendingString:@" Hz"], [v[1] stringByAppendingString:@" Hz"] ]];
		w.selectedSegmentIndex = [v indexOfObject:self.values[r.key] ?: @""] == 0 ? 0 : 1;
		w.enabled = on;
		[w addAction:[UIAction actionWithHandler:^(UIAction *a) {
			NSString *to = v[(NSUInteger)((UISegmentedControl *)a.sender).selectedSegmentIndex];
			[me sure:[NSString stringWithFormat:@"Change to %@ Hz?", to] why:r.question then:^{ [me set:r.key to:to]; }];
		}] forControlEvents:UIControlEventValueChanged];
		c.accessoryView = w;
	}
}

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	UITableViewCell *c = [t dequeueReusableCellWithIdentifier:@"c"] ?: [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault
	    reuseIdentifier:@"c"];
	[self fill:c with:self.rows[(NSUInteger)p.section][(NSUInteger)p.row]];
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	Row *r = self.rows[(NSUInteger)p.section][(NSUInteger)p.row];
	[t deselectRowAtIndexPath:p animated:YES];
	if (r.kind == Link) {
		[UIApplication.sharedApplication openURL:[NSURL URLWithString:r.key] options:@{} completionHandler:nil];
	} else if (r.kind == Choice && self.helper && ![self.values[r.key] isEqualToString:r.value]) {
		[self sure:[NSString stringWithFormat:@"Change to %@?", r.title] why:r.question then:^{ [self set:r.key to:r.value]; }];
	} else if (r.kind == Action && self.helper) {
		void (^go)(void) = ^{ [self send:[@"do " stringByAppendingString:r.key]]; };
		if (r.question)
			[self sure:[r.title stringByAppendingString:@"?"] why:r.question then:go];
		else
			go();
	}
}

- (void)sure:(NSString *)title why:(NSString *)why then:(void (^)(void))go
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *x) { [self.tableView reloadData]; }]];
	[a addAction:[UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { go(); }]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)set:(NSString *)key to:(NSString *)value
{
	[self send:[NSString stringWithFormat:@"set %@ %@", key, value]];
}

- (void)send:(NSString *)line
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		const BOOL ok = ask(line, &why) != nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			if (!ok) {
				UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Not changed" message:why
				    preferredStyle:UIAlertControllerStyleAlert];
				[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
				[self presentViewController:a animated:YES completion:nil];
			}
			[self load];
		});
	});
}

@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options
{
	if (![scene isKindOfClass:UIWindowScene.class])
		return;
	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
	self.window.tintColor = [UIColor colorWithDynamicProvider:^UIColor *(UITraitCollection *t) {
		return t.userInterfaceStyle == UIUserInterfaceStyleDark ? [UIColor colorWithRed:0.62 green:0.83 blue:0.34 alpha:1] :
		    [UIColor colorWithRed:0.25 green:0.48 blue:0.08 alpha:1];
	}];
	self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:
	    [[SettingsController alloc] initWithStyle:UITableViewStyleInsetGrouped]];
	[self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)session
			      options:(UISceneConnectionOptions *)options
{
	UISceneConfiguration *c = [[UISceneConfiguration alloc] initWithName:@"Default" sessionRole:session.role];
	c.delegateClass = SceneDelegate.class;
	return c;
}
@end

int main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class));
	}
}
