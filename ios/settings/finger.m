/*
 * The Relish app's "Fingerprint", and the screen that adds a finger, which Settings shows too (prefs.m). For the sensor under the screen: relish-settingsd
 * checks the passcode and passes the rest on to relish-fpd (ios/fp/serve.c), which has the sensor. The ring is drawn by the kernel over the app, near the
 * lower end of the screen: nothing of ours lies there. MIT.
 */
#import "relish.h"

@interface RelishAddFinger ()
@property (nonatomic, strong) UILabel *head, *words;
@property (nonatomic, strong) UIProgressView *bar;
@property (nonatomic) BOOL over;
@end

@implementation RelishAddFinger

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;
	self.modalInPresentation = YES;
	self.head = [UILabel new];
	self.head.text = @"Add a finger";
	self.head.font = [UIFont preferredFontForTextStyle:UIFontTextStyleTitle1];
	self.words = [UILabel new];
	self.words.text = @"Starting the sensor…";
	self.words.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
	self.words.textColor = UIColor.secondaryLabelColor;
	self.bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
	UIButton *stop = [UIButton buttonWithType:UIButtonTypeSystem];
	[stop setTitle:@"Cancel" forState:UIControlStateNormal];
	stop.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
	[stop addTarget:self action:@selector(cancel) forControlEvents:UIControlEventTouchUpInside];
	for (UILabel *l in @[ self.head, self.words ]) {
		l.numberOfLines = 0;
		l.textAlignment = NSTextAlignmentCenter;
		l.adjustsFontForContentSizeCategory = YES;
	}
	UIStackView *s = [[UIStackView alloc] initWithArrangedSubviews:@[ self.head, self.words, self.bar, stop ]];
	s.axis = UILayoutConstraintAxisVertical;
	s.spacing = 24;
	s.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:s];
	UILayoutGuide *g = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[s.topAnchor constraintEqualToAnchor:g.topAnchor constant:48],
		[s.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:32],
		[s.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-32],
	]];
	[self begin];
}

- (void)heard:(NSString *)line
{
	NSArray<NSString *> *w = [line componentsSeparatedByString:@" "];
	static NSString *const touch = @"Touch the ring, hold for a second, then lift.";
	if ([w[0] isEqualToString:@"left"] && w.count == 3) {
		const float all = MAX(w[2].floatValue, 1), left = w[1].floatValue;
		[self.bar setProgress:(all - left) / all animated:YES];
		self.words.text = left >= all ? touch : left > all * 0.4f ? @"Good. Lift, move the finger a little, touch again." :
		    @"Almost there. Now the edges and the tip of the same finger.";
	} else if ([w[0] isEqualToString:@"down"]) {
		self.words.text = @"Hold still…";
	} else if ([w[0] isEqualToString:@"hint"] && w.count == 2) {
		self.words.text = [w[1] isEqualToString:@"same"] ? @"That part is known already. Move the finger a little." :
		    [w[1] isEqualToString:@"part"] ? @"Cover the whole ring." : @"Not clear. Press a little firmer and hold still.";
	} else if ([w[0] isEqualToString:@"anew"]) {
		self.bar.progress = 0;
		self.words.text = @"That did not work well. From the start: touch the ring, and move the finger a little each time.";
	}
}

- (void)begin
{
	NSString *line = self.passcode ? [@"finger add " stringByAppendingString:self.passcode] : @"finger add";
	self.passcode = nil;
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		const BOOL ok = relish_ask(line, 90, ^(NSString *s) {
			dispatch_async(dispatch_get_main_queue(), ^{ [self heard:s]; });
		}, &why) != nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			UIApplication.sharedApplication.idleTimerDisabled = NO;
			const BOOL mine = self.over;		/* cancelled: no words about it */
			self.over = YES;
			[self dismissViewControllerAnimated:YES completion:^{
				if (!mine)
					self.done(ok ? nil : why);
				else
					self.done(@"");
			}];
		});
	});
}

- (void)cancel
{
	if (self.over)
		return;
	self.over = YES;
	self.words.text = @"Stopping…";
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ (void)relish_ask(@"finger cancel", 20, nil, NULL); });
}

@end

@interface RelishFingerScreen : UITableViewController
@property (nonatomic, strong) NSArray<NSString *> *fingers;
@property (nonatomic, copy) NSString *trouble;
@property (nonatomic) BOOL known, passcode, on, busy;
@end

@implementation RelishFingerScreen

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Fingerprint";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.fingers = @[];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	[self load];
}

- (void)load
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray<NSString *> *l = relish_ask(@"finger status", 20, nil, &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			NSMutableArray *f = [NSMutableArray array];
			self.known = l != nil;
			self.trouble = l ? nil : why;
			for (NSString *s in l) {
				if ([s hasPrefix:@"finger="])
					[f addObject:[s substringFromIndex:7]];
				else if ([s hasPrefix:@"passcode="])
					self.passcode = [s hasSuffix:@"1"];
				else if ([s hasPrefix:@"on="])
					self.on = [s hasSuffix:@"1"];
				else if ([s isEqualToString:@"sensor=broken"])
					self.trouble = @"The sensor did not start. Restart the phone and look again.";
			}
			self.fingers = f;
			[self.tableView reloadData];
		});
	});
}

- (void)tell:(NSString *)title why:(NSString *)why
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)send:(NSString *)line
{
	self.busy = YES;
	[self.tableView reloadData];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		const BOOL ok = relish_ask(line, 60, nil, &why) != nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			self.busy = NO;
			if (!ok)
				[self tell:@"That did not work" why:why];
			[self load];
		});
	});
}

- (void)add
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Your passcode" message:@"Needed before a finger is added." preferredStyle:UIAlertControllerStyleAlert];
	[a addTextFieldWithConfigurationHandler:^(UITextField *f) {
		f.secureTextEntry = YES;
		f.placeholder = @"Passcode";
	}];
	__weak UIAlertController *alert = a;
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[a addAction:[UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) {
		NSString *p = alert.textFields.firstObject.text;
		if (!p.length)
			return;
		relish_add_finger(self, p, ^(NSString *trouble) {
			if (trouble.length)
				[self tell:@"No finger added" why:trouble];
			[self load];
		});
	}]];
	[self presentViewController:a animated:YES completion:nil];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t { return 2; }
- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return s == 0 ? 1 : (NSInteger)self.fingers.count + 1; }
- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return s == 1 ? @"Fingers" : nil; }

- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s
{
	if (s == 0)
		return self.trouble ?: @"The passcode is still asked for after a restart and after five fingers that are not known.";
	return self.known && !self.passcode ? @"Set a passcode first: Settings > Face ID & Passcode." :
	    @"Fingers are kept by the sensor's own program in the phone's security chip, encrypted. Swipe a finger to the left to remove it.";
}

- (BOOL)can { return self.known && self.passcode && !self.busy && self.fingers.count < 5; }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *k = UIListContentConfiguration.cellConfiguration;
	c.selectionStyle = UITableViewCellSelectionStyleNone;
	if (p.section == 0) {
		UISwitch *w = [UISwitch new];
		k.text = @"Unlock with a finger";
		w.on = self.on;
		w.enabled = self.known && !self.busy;
		w.accessibilityLabel = k.text;
		__weak RelishFingerScreen *me = self;
		[w addAction:[UIAction actionWithHandler:^(UIAction *a) {
			[me send:((UISwitch *)a.sender).on ? @"finger on" : @"finger off"];
		}] forControlEvents:UIControlEventValueChanged];
		c.accessoryView = w;
	} else if (p.row < (NSInteger)self.fingers.count) {
		k.text = [NSString stringWithFormat:@"Finger %ld", (long)p.row + 1];
	} else {
		k.text = @"Add a finger";
		k.textProperties.color = self.can ? self.view.tintColor : UIColor.tertiaryLabelColor;
		c.selectionStyle = self.can ? UITableViewCellSelectionStyleDefault : UITableViewCellSelectionStyleNone;
	}
	c.contentConfiguration = k;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.section == 1 && p.row == (NSInteger)self.fingers.count && self.can)
		[self add];
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)t trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)p
{
	if (p.section != 1 || p.row >= (NSInteger)self.fingers.count || self.busy)
		return nil;
	NSString *f = self.fingers[(NSUInteger)p.row];
	UIContextualAction *a = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleDestructive title:@"Remove"
	    handler:^(UIContextualAction *x, UIView *v, void (^done)(BOOL)) {
		done(NO);		/* the list is read anew */
		[self send:[@"finger remove " stringByAppendingString:f]];
	}];
	return [UISwipeActionsConfiguration configurationWithActions:@[ a ]];
}

@end

UIViewController *
relish_finger_screen(void)
{
	return [[RelishFingerScreen alloc] initWithStyle:UITableViewStyleInsetGrouped];
}
