/*
 * The Relish app's "Updates": relish-server on the user's own computer builds and sends, relish-update (as root, through relish-settingsd) fetches,
 * checks and puts in place. Also the page for Sileo and tweaks (relish-tweaks). Nothing is asked before the user opens one of these screens. MIT.
 */
#include <objc/message.h>
#import "relish.h"

/* "KEY=VALUE" lines; a key that comes more than once keeps all its values */
static NSDictionary<NSString *, NSArray<NSString *> *> *
sorted(NSArray<NSString *> *lines)
{
	NSMutableDictionary<NSString *, NSMutableArray<NSString *> *> *d = [NSMutableDictionary dictionary];
	for (NSString *s in lines) {
		const NSRange e = [s rangeOfString:@"="];
		if (e.location == NSNotFound)
			continue;
		NSString *k = [s substringToIndex:e.location];
		if (!d[k])
			d[k] = [NSMutableArray array];
		[d[k] addObject:[s substringFromIndex:e.location + 1]];
	}
	return d;
}

static NSString *
size_text(NSString *bytes)
{
	return [NSByteCountFormatter stringFromByteCount:bytes.longLongValue countStyle:NSByteCountFormatterCountStyleFile];
}

@interface Line : NSObject
@property (nonatomic, copy) NSString *title, *detail;
@property (nonatomic) BOOL button, danger, value;	/* value: the detail stands on the right */
@property (nonatomic, strong) UIView *side;
@property (nonatomic, copy) void (^act)(void);
@end
@implementation Line
+ (Line *)title:(NSString *)t detail:(NSString *)d act:(void (^)(void))act
{
	Line *l = [Line new];
	l.title = t;
	l.detail = d;
	l.act = act;
	return l;
}
@end

@interface Part : NSObject
@property (nonatomic, copy) NSString *head, *foot;
@property (nonatomic, strong) NSArray<Line *> *lines;
@end
@implementation Part
+ (Part *)head:(NSString *)h foot:(NSString *)f lines:(NSArray<Line *> *)l
{
	Part *p = [Part new];
	p.head = h;
	p.foot = f;
	p.lines = l;
	return p;
}
@end

/* a screen made of parts, that can ask the server and show how far a job is */
@interface UpdateScreen : UITableViewController
@property (nonatomic, strong) NSArray<Part *> *parts;
@property (nonatomic, strong) NSDictionary<NSString *, NSArray<NSString *> *> *known;	/* the last status, nil: none yet */
@property (nonatomic, copy) NSString *trouble, *question;	/* question: what look asks, "update status" */
@property (nonatomic) BOOL busy;
@property (nonatomic, strong) UIProgressView *bar;
@property (nonatomic, strong) UILabel *doing;
- (NSArray<Part *> *)build;		/* for a subclass */
@end

@implementation UpdateScreen

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.refreshControl = [UIRefreshControl new];
	[self.refreshControl addTarget:self action:@selector(look) forControlEvents:UIControlEventValueChanged];
	UIView *f = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 320, 64)];
	self.doing = [[UILabel alloc] initWithFrame:CGRectMake(20, 8, 280, 22)];
	self.doing.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	self.doing.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	self.doing.textColor = UIColor.secondaryLabelColor;
	self.bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
	self.bar.frame = CGRectMake(20, 38, 280, 4);
	self.bar.autoresizingMask = UIViewAutoresizingFlexibleWidth;
	[f addSubview:self.doing];
	[f addSubview:self.bar];
	f.hidden = YES;
	self.tableView.tableHeaderView = f;
	[self again];
	[self look];
}

- (NSArray<Part *> *)build { return @[]; }

- (void)again
{
	self.parts = [self build];
	[self.tableView reloadData];
}

- (BOOL)paired { return self.known[@"paired"].firstObject.boolValue; }

- (void)look
{
	if (self.busy)
		return;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray *l = relish_ask(self.question ?: @"update status", 40, nil, &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			self.trouble = l ? nil : why;
			self.known = l ? sorted(l) : @{};
			[self.refreshControl endRefreshing];
			[self again];
			NSString *job = self.known[@"job"].firstObject;
			if (job && !self.busy)		/* one that began before this screen was open */
				[self run:[@"update wait " stringByAppendingString:[job componentsSeparatedByString:@"\t"].firstObject] then:nil];
		});
	});
}

- (void)tell:(NSString *)title why:(NSString *)why
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)sure:(NSString *)title why:(NSString *)why button:(NSString *)b then:(void (^)(void))go
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"Not now" style:UIAlertActionStyleCancel handler:nil]];
	[a addAction:[UIAlertAction actionWithTitle:b style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { go(); }]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)run:(NSString *)line then:(void (^)(NSDictionary<NSString *, NSArray<NSString *> *> *))then
{
	if (self.busy)
		return;
	self.busy = YES;
	/* what is being written is waited for on this page: an error must be seen */
	const BOOL stay = [line hasPrefix:@"update boot "] || [line isEqualToString:@"update driver"] || [line isEqualToString:@"update helpers"];
	self.navigationItem.hidesBackButton = stay;
	self.navigationController.interactivePopGestureRecognizer.enabled = !stay;
	self.bar.progress = 0;
	self.doing.text = @"Asking the server";
	self.tableView.tableHeaderView.hidden = NO;
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	[self again];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray *l = relish_ask(line, 1800, ^(NSString *s) {
			NSArray<NSString *> *w = [s componentsSeparatedByString:@" "];
			if (w.count < 3 || ![w[0] isEqualToString:@"progress"])
				return;
			const NSInteger p = w[1].integerValue;
			NSString *what = [[w subarrayWithRange:NSMakeRange(2, w.count - 2)] componentsJoinedByString:@" "];
			dispatch_async(dispatch_get_main_queue(), ^{
				self.doing.text = what;
				[self.bar setProgress:p / 100.0f animated:YES];
			});
		}, &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			self.busy = NO;
			self.navigationItem.hidesBackButton = NO;
			self.navigationController.interactivePopGestureRecognizer.enabled = YES;
			self.tableView.tableHeaderView.hidden = YES;
			UIApplication.sharedApplication.idleTimerDisabled = NO;
			[self again];
			if (!l)
				[self tell:@"That did not work" why:why];
			else if (then)
				then(sorted(l));
			if (l)
				[self look];
		});
	});
}

/* for the restart buttons: relish-settingsd's own actions */
- (void)action:(NSString *)what
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ (void)relish_ask([@"do " stringByAppendingString:what], 20, nil, NULL); });
}

- (Part *)state
{
	if (!self.known)
		return [Part head:nil foot:nil lines:@[ [Line title:@"Asking your computer…" detail:nil act:nil] ]];
	if (self.trouble)
		return [Part head:nil foot:@"Pull down to try again." lines:@[ [Line title:@"No answer" detail:self.trouble act:nil] ]];
	if (!self.paired)
		return [Part head:nil foot:nil lines:@[ [Line title:@"Not paired yet" detail:@"Updates > Update server" act:nil] ]];
	return nil;
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t { return (NSInteger)self.parts.count; }
- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return (NSInteger)self.parts[(NSUInteger)s].lines.count; }
- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return self.parts[(NSUInteger)s].head; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s { return self.parts[(NSUInteger)s].foot; }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	Line *l = self.parts[(NSUInteger)p.section].lines[(NSUInteger)p.row];
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *k = l.value ? UIListContentConfiguration.valueCellConfiguration : UIListContentConfiguration.subtitleCellConfiguration;
	const BOOL can = !self.busy;
	k.text = l.title;
	k.secondaryText = l.detail;
	k.secondaryTextProperties.color = UIColor.secondaryLabelColor;
	if (l.button)
		k.textProperties.color = !can ? UIColor.tertiaryLabelColor : l.danger ? UIColor.systemRedColor : self.view.tintColor;
	c.contentConfiguration = k;
	c.accessoryView = l.side;
	if (l.side && [l.side isKindOfClass:UIControl.class])
		((UIControl *)l.side).enabled = can;
	c.selectionStyle = l.act && can ? UITableViewCellSelectionStyleDefault : UITableViewCellSelectionStyleNone;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	Line *l = self.parts[(NSUInteger)p.section].lines[(NSUInteger)p.row];
	[t deselectRowAtIndexPath:p animated:YES];
	if (l.act && !self.busy)
		l.act();
}

@end

static Line *
button(NSString *title, NSString *detail, void (^act)(void))
{
	Line *l = [Line title:title detail:detail act:act];
	l.button = YES;
	return l;
}

/* ---- the server ---- */

@interface ServerScreen : UpdateScreen <UITextFieldDelegate>
@property (nonatomic, strong) UITextField *address, *code;
@end

@implementation ServerScreen

- (UITextField *)field:(NSString *)hint
{
	UITextField *f = [[UITextField alloc] initWithFrame:CGRectMake(0, 0, 210, 32)];
	f.placeholder = hint;
	f.textAlignment = NSTextAlignmentRight;
	f.autocorrectionType = UITextAutocorrectionTypeNo;
	f.spellCheckingType = UITextSpellCheckingTypeNo;
	f.returnKeyType = UIReturnKeyDone;
	f.delegate = self;
	return f;
}

- (void)viewDidLoad
{
	self.address = [self field:@"192.168.0.20"];
	self.address.keyboardType = UIKeyboardTypeURL;
	self.address.autocapitalizationType = UITextAutocapitalizationTypeNone;
	self.code = [self field:@"XXXX-XXXX-XXXX-XXXX"];
	self.code.autocapitalizationType = UITextAutocapitalizationTypeAllCharacters;
	self.title = @"Update server";
	[super viewDidLoad];
}

- (BOOL)textFieldShouldReturn:(UITextField *)f { [f resignFirstResponder]; return YES; }

- (NSArray<Part *> *)build
{
	__weak ServerScreen *me = self;
	if (self.known && (self.paired || self.trouble)) {
		Line *forget = button(@"Forget this server", nil, ^{
			[me run:@"update forget" then:nil];
		});
		forget.danger = YES;
		Line *name = [Line title:self.trouble ? @"No answer" : self.known[@"server"].firstObject ?: @"Your computer" detail:self.trouble ?: @"Paired, and it answers" act:nil];
		return @[ [Part head:nil foot:@"The server does nothing unless this phone asks. On the computer: relish-server run" lines:@[ name ]], [Part head:nil foot:nil lines:@[ forget ]] ];
	}
	if (!self.known)
		return @[ self.state ];
	Line *a = [Line title:@"Address" detail:nil act:nil], *c = [Line title:@"Code" detail:nil act:nil];
	a.side = self.address;
	c.side = self.code;
	return @[
		[Part head:nil foot:@"On your computer, in the ProjectRelish folder: server/relish-server pair\nIt shows the address and the code. Then: server/relish-server run" lines:@[ a, c ]],
		[Part head:nil foot:@"Use it in your own Wi-Fi. Everything it sends is signed with this code, but not encrypted." lines:@[ button(@"Pair", nil, ^{ [me pair]; }) ]],
	];
}

- (void)pair
{
	NSCharacterSet *gone = [NSCharacterSet characterSetWithCharactersInString:@" -\n\t"];
	NSString *a = [self.address.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
	NSString *c = [[self.code.text componentsSeparatedByCharactersInSet:gone] componentsJoinedByString:@""];
	[self.view endEditing:YES];
	if (!a.length || !c.length || [a containsString:@" "]) {
		[self tell:@"Something is missing" why:@"relish-server pair shows an address and a code. Both go here."];
		return;
	}
	[self run:[NSString stringWithFormat:@"update pair %@ %@", a, c] then:^(NSDictionary *d) { self.code.text = @""; }];
}

@end

/* ---- the boot image ---- */

@interface BootScreen : UpdateScreen
@property (nonatomic, strong) NSArray<NSString *> *systems;
@property (nonatomic, strong) NSArray<UISwitch *> *switches;
@property (nonatomic, strong) UISwitch *console;
@property (nonatomic) BOOL written;
@end

@implementation BootScreen

- (void)viewDidLoad
{
	NSMutableArray *w = [NSMutableArray array];
	self.title = @"Boot image";
	self.systems = @[ @"iOS", @"macOS", @"Android" ];
	for (NSString *s in self.systems) {
		UISwitch *x = [UISwitch new];
		x.on = YES;
		x.accessibilityLabel = s;
		[w addObject:x];
	}
	self.switches = w;
	self.console = [UISwitch new];
	self.console.accessibilityLabel = @"Show boot text";
	[super viewDidLoad];
}

- (NSArray<Part *> *)build
{
	__weak BootScreen *me = self;
	Part *p = self.state;
	if (p)
		return @[ p ];
	NSMutableArray<Part *> *all = [NSMutableArray array];
	if (self.written)
		[all addObject:[Part head:nil foot:@"The new image starts with the next restart." lines:@[ button(@"Restart now", nil, ^{ [me action:@"restart"]; }) ]]];
	const BOOL can = self.known[@"canwrite"].firstObject.boolValue;
	NSMutableArray<Line *> *have = [NSMutableArray array];
	for (NSString *s in self.known[@"boot"]) {
		NSArray<NSString *> *f = [s componentsSeparatedByString:@"\t"];
		if (f.count != 4)
			continue;
		NSString *when = [NSDateFormatter localizedStringFromDate:[NSDate dateWithTimeIntervalSince1970:f[3].doubleValue] dateStyle:NSDateFormatterMediumStyle
		    timeStyle:NSDateFormatterShortStyle];
		[have addObject:[Line title:f[0] detail:[NSString stringWithFormat:@"%@\n%@, %@", [f[1] stringByReplacingOccurrencesOfString:@"," withString:@", "], when, size_text(f[2])]
		    act:^{ can ? [me install:f[0]] : [me tell:@"Not from here yet" why:@"The boot image that runs now cannot write one. Flash relish105 or later once with fastboot; after that it works here."]; }]];
	}
	if (!have.count)
		[have addObject:[Line title:@"None yet" detail:@"Build one below" act:nil]];
	[all addObject:[Part head:@"On your computer" foot:@"Tap one to put it on the phone. It is checked before and after it is written." lines:have]];
	NSMutableArray<Line *> *opt = [NSMutableArray array];
	for (NSUInteger i = 0; i < self.systems.count; i++) {
		Line *l = [Line title:self.systems[i] detail:nil act:nil];
		l.side = self.switches[i];
		[opt addObject:l];
	}
	Line *v = [Line title:@"Show boot text" detail:@"What the kernel says, on the screen" act:nil];
	v.side = self.console;
	[opt addObject:v];
	[opt addObject:button(@"Build", nil, ^{ [me make]; })];
	[all addObject:[Part head:@"A new one" foot:self.known[@"canbuild"].firstObject.boolValue ? @"From the sources as they are on your computer. It can take a while; you may leave this screen." :
	    @"This server runs on Linux, which cannot build the image yet. It can still send one that was built on a Mac." lines:opt]];
	return all;
}

- (void)make
{
	NSMutableArray *w = [NSMutableArray array];
	for (NSUInteger i = 0; i < self.systems.count; i++)
		if (self.switches[i].on)
			[w addObject:self.systems[i]];
	if (!self.switches[0].on && !self.switches[1].on) {
		[self tell:@"Choose iOS, macOS or both" why:@"Android alone needs no Relish image."];
		return;
	}
	[self run:[NSString stringWithFormat:@"update build boot %@ %d", [w componentsJoinedByString:@","], self.console.on] then:^(NSDictionary<NSString *, NSArray<NSString *> *> *d) {
		NSString *n = d[@"result"].firstObject;
		if (n.length && self.known[@"canwrite"].firstObject.boolValue)
			[self install:n];
	}];
}

- (void)install:(NSString *)name
{
	[self sure:[NSString stringWithFormat:@"Install %@?", name] why:@"It replaces the image in boot_b. Keep the phone on until it says it is done." button:@"Install" then:^{
		[self run:[@"update boot " stringByAppendingString:name] then:^(NSDictionary *d) {
			self.written = YES;
			[self again];
			[self sure:@"Installed" why:@"Restart to use it." button:@"Restart" then:^{ [self action:@"restart"]; }];
		}];
	}];
}

@end

/* ---- the driver and the helpers ---- */

@interface PiecesScreen : UpdateScreen
@end

@implementation PiecesScreen

- (void)viewDidLoad
{
	self.title = @"Graphics and helpers";
	[super viewDidLoad];
}

- (NSArray<Part *> *)build
{
	__weak PiecesScreen *me = self;
	Part *p = self.state;
	if (p)
		return @[ p ];
	NSArray<NSString *> *d = [self.known[@"driver"].firstObject componentsSeparatedByString:@"\t"];
	Line *driver;
	if (d.count == 3) {
		const BOOL same = [d[1] isEqualToString:self.known[@"havedriver"].firstObject];
		driver = button(same ? @"Install again" : @"Install", [NSString stringWithFormat:@"%@, %@%@", d[0], size_text(d[2]), same ? @". This phone has it." : @""], ^{
			[me run:@"update driver" then:^(NSDictionary *x) {
				[me sure:@"Installed" why:@"The Home Screen has to start anew to use it. Open apps close." button:@"Restart the Home Screen" then:^{ [me action:@"respring"]; }];
			}];
		});
	} else
		driver = [Line title:@"None on your computer" detail:@"relish-gpu builds it" act:nil];
	Line *helpers = button(@"Build and install", @"Wi-Fi, sound, sensors, Bluetooth, brightness, location", ^{
		[me run:@"update build helpers" then:^(NSDictionary *x) {
			[me run:@"update helpers" then:^(NSDictionary *y) {
				[me sure:@"Installed" why:@"They run from the next restart on." button:@"Restart" then:^{ [me action:@"restart"]; }];
			}];
		}];
	});
	return @[
		[Part head:@"Graphics driver" foot:nil lines:@[ driver ]],
		[Part head:@"Helpers" foot:self.known[@"canbuild"].firstObject.boolValue ? @"The programs that run the hardware from iOS's side." : @"Building them needs a Mac." lines:@[ helpers ]],
	];
}

@end

/* ---- iOS ---- */

@interface VersionScreen : UpdateScreen
@property (nonatomic, strong) NSDictionary<NSString *, NSArray<NSString *> *> *found;
@end

@implementation VersionScreen

- (void)viewDidLoad
{
	self.title = @"iOS version";
	[super viewDidLoad];
}

- (NSArray<Part *> *)build
{
	__weak VersionScreen *me = self;
	Part *p = self.state;
	Line *mine = [Line title:@"On this phone" detail:UIDevice.currentDevice.systemVersion act:nil];
	mine.value = YES;
	if (p)
		return @[ [Part head:nil foot:nil lines:@[ mine ]], p ];
	NSMutableArray<Line *> *l = [NSMutableArray arrayWithObject:mine];
	NSString *foot = @"Your computer asks which version Apple offers, and says what Relish knows of it.";
	if (self.found) {
		NSDictionary *said = @{ @"supported" : @"Works with Relish", @"might" : @"Might work", @"notyet" : @"Not yet", @"unknown" : @"Not known" };
		Line *n = [Line title:@"Newest from Apple" detail:self.found[@"newest"].firstObject act:nil];
		Line *s = [Line title:@"With Relish" detail:said[self.found[@"state"].firstObject ?: @""] ?: @"Not known" act:nil];
		n.value = s.value = YES;
		[l addObjectsFromArray:@[ n, s ]];
		foot = [NSString stringWithFormat:@"%@ Changing the version from here is not made yet.", self.found[@"words"].firstObject ?: @""];
	}
	return @[ [Part head:nil foot:foot lines:l], [Part head:nil foot:nil lines:@[ button(@"Look for a newer version", nil, ^{
		[me run:@"update ios" then:^(NSDictionary *d) {
			me.found = d;
			[me again];
		}];
	}) ]] ];
}

@end

/* ---- IPA files on the computer ---- */

@interface RemoteScreen : UpdateScreen
@property (nonatomic, strong) NSArray<NSString *> *files;
@end

@implementation RemoteScreen

- (void)viewDidLoad
{
	self.title = @"From your computer";
	[super viewDidLoad];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSArray *l = sorted(relish_ask(@"update ipas", 40, nil, NULL))[@"ipa"] ?: @[];
		dispatch_async(dispatch_get_main_queue(), ^{
			self.files = l;
			[self again];
		});
	});
}

- (NSArray<Part *> *)build
{
	__weak RemoteScreen *me = self;
	Part *p = self.state;
	if (p)
		return @[ p ];
	NSMutableArray<Line *> *l = [NSMutableArray array];
	for (NSString *s in self.files) {
		NSArray<NSString *> *f = [s componentsSeparatedByString:@"\t"];
		if (f.count == 2)
			[l addObject:[Line title:f[0].stringByDeletingPathExtension detail:size_text(f[1]) act:^{
				[me run:[@"update ipa " stringByAppendingString:f[0]] then:^(NSDictionary *d) { relish_open_ipa(f[0], me.navigationController); }];
			}]];
	}
	if (!l.count)
		[l addObject:[Line title:self.files ? @"No files" : @"Looking…" detail:nil act:nil]];
	return @[ [Part head:nil foot:@"The files in the server's ipas folder. \"relish-server where\" says which one that is." lines:l] ];
}

@end

/* ---- Sileo and tweaks (relish-tweaks) ---- */

@interface TweaksScreen : UpdateScreen
@property (nonatomic, strong) UISwitch *on;
@end

@implementation TweaksScreen

- (void)viewDidLoad
{
	__weak TweaksScreen *me = self;
	self.title = @"Tweaks";
	self.question = @"tweaks status";
	self.on = [UISwitch new];
	self.on.accessibilityLabel = @"Load tweaks";
	[self.on addAction:[UIAction actionWithHandler:^(UIAction *a) {
		[me run:((UISwitch *)a.sender).on ? @"tweaks on" : @"tweaks off" then:^(NSDictionary *d) { [me restart]; }];
	}] forControlEvents:UIControlEventValueChanged];
	[super viewDidLoad];
}

- (void)restart
{
	[self sure:@"Restart the phone?" why:@"The change takes effect with the next restart." button:@"Restart" then:^{ [self action:@"restart"]; }];
}

- (BOOL)is:(NSString *)key { return self.known[key].firstObject.boolValue; }

- (NSArray<Part *> *)build
{
	__weak TweaksScreen *me = self;
	if (!self.known || self.trouble)
		return @[ [Part head:nil foot:nil lines:@[ [Line title:self.trouble ? @"No answer" : @"Looking…" detail:self.trouble act:nil] ]] ];
	if (![self is:@"sileo"] || ![self is:@"ellekit"])
		return @[ [Part head:nil foot:@"Sileo is the app for packages and tweaks, ElleKit loads the tweaks. Both come from their makers' repositories, about 3 MB. Tweaks "
		    "change the Home Screen's own code: only install those you trust. Many made for older iOS versions will not work." lines:@[ button(@"Install Sileo", nil, ^{
			[me run:@"tweaks install" then:^(NSDictionary *d) { [me restart]; }];
		}) ]] ];
	self.on.on = [self is:@"on"];
	Line *sw = [Line title:@"Load tweaks" detail:@"Into the Home Screen, from the next restart" act:nil];
	sw.side = self.on;
	NSString *state = [self is:@"safe"] ? @"Safe mode: the Home Screen stopped several times in a row, so tweaks are not loaded. Remove the last one in Sileo, then turn the switch off and on." :
	    @"If the Home Screen stops three times in a row, it starts without tweaks. Tweaks for single apps are not loaded yet.";
	Line *count = [Line title:@"Installed tweaks" detail:self.known[@"tweaks"].firstObject act:nil];
	count.value = YES;
	Line *gone = button(@"Remove Sileo and ElleKit", nil, ^{
		[me sure:@"Remove them?" why:@"Tweaks stay on the phone but are not loaded." button:@"Remove" then:^{
			[me run:@"tweaks remove" then:^(NSDictionary *d) { [me restart]; }];
		}];
	});
	gone.danger = YES;
	return @[ [Part head:nil foot:state lines:@[ sw, count ]], [Part head:nil foot:nil lines:@[ gone ]] ];
}

@end

UIViewController *
relish_update_screen(NSString *which)
{
	Class c = [which isEqualToString:@"boot"] ? BootScreen.class : [which isEqualToString:@"pieces"] ? PiecesScreen.class :
	    [which isEqualToString:@"ios"] ? VersionScreen.class : [which isEqualToString:@"ipas"] ? RemoteScreen.class : [which isEqualToString:@"tweaks"] ? TweaksScreen.class : ServerScreen.class;
	return [[c alloc] initWithStyle:UITableViewStyleInsetGrouped];
}
