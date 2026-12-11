/*
 * Wi-Fi Reset (2026-11-30): one button that has wland start over and reload the modem, for when Wi-Fi is stuck
 * ("unable to join", or joined with nothing getting through) and a reboot is the only other way out. It posts the
 * Darwin notification com.sweet.wland.reset; wland (userland/wland/wland.c on_reset) gets it as a signal even when
 * its loop is stuck. Below the button: the end of /var/local/wifi-events.log, refreshed every 2 s.
 * Built by userland/build.sh into out/WlandReset.app; installed to /Applications and registered with lsreg.
 */
#import <UIKit/UIKit.h>
#include <notify.h>

@interface ResetController : UIViewController
@property (nonatomic, strong) UILabel *status;
@property (nonatomic, strong) UITextView *log;
@property (nonatomic, strong) NSTimer *timer;
@end

@implementation ResetController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;

	UILabel *title = [UILabel new];
	title.text = @"Wi-Fi Reset";
	title.font = [UIFont systemFontOfSize:28 weight:UIFontWeightBold];

	UILabel *about = [UILabel new];
	about.text = @"Drops the Wi-Fi link; iOS joins again within a few seconds and asks for a fresh address.";
	about.numberOfLines = 0;
	about.textColor = UIColor.secondaryLabelColor;

	UIButton *reset = [UIButton buttonWithType:UIButtonTypeSystem];
	UIButtonConfiguration *cfg = [UIButtonConfiguration filledButtonConfiguration];
	cfg.title = @"Reset Wi-Fi";
	cfg.baseBackgroundColor = UIColor.systemRedColor;
	cfg.buttonSize = UIButtonConfigurationSizeLarge;
	reset.configuration = cfg;
	[reset addTarget:self action:@selector(askReset) forControlEvents:UIControlEventTouchUpInside];

	self.status = [UILabel new];
	self.status.numberOfLines = 0;
	self.status.textColor = UIColor.secondaryLabelColor;

	self.log = [UITextView new];
	self.log.editable = NO;
	self.log.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
	self.log.backgroundColor = UIColor.secondarySystemBackgroundColor;
	self.log.layer.cornerRadius = 10;

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[ title, about, reset, self.status, self.log ]];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.spacing = 14;
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:stack];
	UILayoutGuide *g = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[stack.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
		[stack.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
		[stack.topAnchor constraintEqualToAnchor:g.topAnchor constant:16],
		[stack.bottomAnchor constraintEqualToAnchor:g.bottomAnchor constant:-16],
	]];
	[self refresh];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:2 target:self selector:@selector(refresh) userInfo:nil repeats:YES];
}

- (void)askReset
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Reset Wi-Fi?"
								   message:@"The link drops and iOS joins again."
							    preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[a addAction:[UIAlertAction actionWithTitle:@"Reset" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) {
		uint32_t r = notify_post("com.sweet.wland.reset");
		NSDateFormatter *f = [NSDateFormatter new];
		f.dateFormat = @"HH:mm:ss";
		self.status.text = r == NOTIFY_STATUS_OK ?
			[NSString stringWithFormat:@"Reset sent at %@. Wi-Fi should be back in a few seconds.", [f stringFromDate:[NSDate date]]] :
			[NSString stringWithFormat:@"Could not send the reset (notify error %u).", r];
	}]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)refresh
{
	NSString *s = [NSString stringWithContentsOfFile:@"/var/local/wifi-events.log" encoding:NSUTF8StringEncoding error:nil];
	if (!s) {
		self.log.text = @"(wifi-events.log not readable)";
		return;
	}
	NSArray *lines = [s componentsSeparatedByString:@"\n"];
	NSUInteger n = lines.count, from = n > 25 ? n - 25 : 0;
	self.log.text = [[lines subarrayWithRange:NSMakeRange(from, n - from)] componentsJoinedByString:@"\n"];
	[self.log scrollRangeToVisible:NSMakeRange(self.log.text.length, 0)];
}

@end

/* iOS 27 traps apps without the scene lifecycle (_UIApplicationEvaluateRuntimeIssueForNoSceneLifecycleAdoption,
 * first launch 2026-11-30): the window comes from a scene delegate (UIApplicationSceneManifest in Info.plist) */
@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options
{
	if (![scene isKindOfClass:UIWindowScene.class])
		return;
	self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
	self.window.rootViewController = [ResetController new];
	[self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts
{
	return YES;
}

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
