/*
 * The Relish app's "Apps": install an app from an IPA file, and the two switches (memory, JIT) of the installed ones. The work is relish-ipa's,
 * as root; files go to it through INBOX. MIT.
 */
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <objc/message.h>
#import "relish.h"

#define INBOX @"/var/mobile/Library/Relish/Inbox"

static NSString *const kMemoryText = @"Asks iOS for the higher memory limit and more address space";
static NSString *const kSystemText = @"Goes with iOS's own apps: the Home Screen cannot delete it, only Relish can";
static NSString *const kJITText = @"For emulators and the like: the app may make code while it runs";

static UIColor *
quiet(void)
{
	return UIColor.secondaryLabelColor;
}

static void
tell(UIViewController *v, NSString *title, NSString *why)
{
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[v presentViewController:a animated:YES completion:nil];
}

static NSString *
megabytes(long long b)
{
	return [NSByteCountFormatter stringFromByteCount:b countStyle:NSByteCountFormatterCountStyleFile];
}

/* a name relish-settingsd takes: no slash, no dot or dash in front, one line, not too long */
static NSString *
file_name(NSString *n)
{
	NSMutableCharacterSet *ok = [NSCharacterSet.alphanumericCharacterSet mutableCopy];
	[ok addCharactersInString:@" ._-()+"];
	NSString *s = [[n.stringByDeletingPathExtension componentsSeparatedByCharactersInSet:ok.invertedSet] componentsJoinedByString:@""];
	s = [s stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" .-"]];
	while ([s lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > 100)
		s = [s substringToIndex:[s rangeOfComposedCharacterSequenceAtIndex:s.length - 1].location];
	return [(s.length ? s : @"App") stringByAppendingString:@".ipa"];
}

/* ---- one app: a file to install, or an installed one ---- */

@interface AppScreen : UITableViewController
@property (nonatomic, copy) NSString *file;			/* in INBOX; nil: installed */
@property (nonatomic, copy) NSString *bid, *name, *version, *refused;
@property (nonatomic, strong) NSMutableArray<NSArray<NSString *> *> *facts;
@property (nonatomic) BOOL memory, jit, had_memory, had_jit, removable, user, system, had_system, update, ready, busy, done, unknown;
@property (nonatomic, copy) NSString *doing;
@property (nonatomic) float part;
@end

@implementation AppScreen

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = self.name ?: self.file.stringByDeletingPathExtension;
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	if (!self.facts)
		self.facts = [NSMutableArray array];
	if (self.file)
		[self look];
	else
		self.ready = YES;
}

- (void)look
{
	NSString *line = [@"app look " stringByAppendingString:self.file];
	self.doing = @"Reading the file";
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray<NSString *> *l = relish_ask(line, 120, nil, &why);
		dispatch_async(dispatch_get_main_queue(), ^{
			NSMutableDictionary<NSString *, NSString *> *d = [NSMutableDictionary dictionary];
			for (NSString *s in l) {
				const NSRange e = [s rangeOfString:@"="];
				if (e.location != NSNotFound)
					d[[s substringToIndex:e.location]] = [s substringFromIndex:e.location + 1];
			}
			self.doing = nil;
			self.refused = l ? nil : why;
			self.ready = l != nil;
			if (l) {
				self.name = d[@"name"];
				self.bid = d[@"bid"];
				self.title = self.name;
				self.update = d[@"installed"] != nil;
				self.memory = d[@"memory"].boolValue;
				self.jit = d[@"jit"].boolValue && relish_flag("kern.sweet_jit");
				self.system = d[@"system"].boolValue;	/* where it is now; a new one: off */
				[self.facts addObject:@[ @"Version", d[@"version"] ?: @"?" ]];
				if (self.update)
					[self.facts addObject:@[ @"Installed now", d[@"installed"] ]];
				[self.facts addObject:@[ @"Size", megabytes(d[@"bytes"].longLongValue) ]];
				[self.facts addObject:@[ @"Identifier", d[@"bid"] ?: @"?" ]];
			}
			[self.tableView reloadData];
		});
	});
}

/* sections: 0 what it is, 1 the switches (System app: not for iOS's own, which are not in the list), 2 what can be done */
- (NSInteger)numberOfSectionsInTableView:(UITableView *)t { return self.ready ? 3 : 1; }

- (NSArray<NSString *> *)actions
{
	if (self.busy)
		return @[ @"" ];
	if (self.file && !self.done)
		return @[ self.update ? @"Update" : @"Install" ];
	NSMutableArray *a = [NSMutableArray array];
	if (!self.file && (self.memory != self.had_memory || self.jit != self.had_jit || self.system != self.had_system))
		[a addObject:@"Apply"];
	[a addObject:@"Open"];
	if (!self.file && self.removable)
		[a addObject:@"Remove"];
	return a;
}

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s
{
	if (s == 0)
		return self.ready ? (NSInteger)self.facts.count : 1;
	return s == 1 ? 3 : (NSInteger)self.actions.count;
}

- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return s == 1 ? @"Options" : nil; }

- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s
{
	if (s == 1)
		return relish_flag("kern.sweet_jit") ? @"Most apps need none of these. JIT loosens a safety check for this app." :
		    @"JIT needs a newer boot image (relish100 or later).";
	if (s == 2 && self.done && self.unknown)
		return @"The app's files are installed, but iOS did not accept the app, so it will not be on the Home Screen. Remove it under Apps.";
	if (s == 2 && self.done)
		return @"Installed. If it is not on the Home Screen or in the App Library, restart the Home Screen from Relish.";
	if (s == 2 && !self.file && !self.removable)
		return @"This app was not installed with Relish. Turn System app off and it can be removed, here and on the Home Screen.";
	if (s == 2 && !self.file && self.user)
		return @"A change closes the app. Remove deletes its data too, as deleting it on the Home Screen does.";
	return s == 2 && !self.file ? @"A change closes the app. Its data stays, also when the app is removed." : nil;
}

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	c.selectionStyle = UITableViewCellSelectionStyleNone;
	UIListContentConfiguration *k = UIListContentConfiguration.valueCellConfiguration;
	if (p.section == 0 && !self.ready) {
		k = UIListContentConfiguration.subtitleCellConfiguration;
		k.text = self.refused ? @"This file cannot be installed" : self.doing;
		k.secondaryText = self.refused;
		k.secondaryTextProperties.color = quiet();
		if (!self.refused) {
			UIActivityIndicatorView *w = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
			[w startAnimating];
			c.accessoryView = w;
		}
	} else if (p.section == 0) {
		NSArray<NSString *> *f = self.facts[(NSUInteger)p.row];
		k.text = f[0];
		k.secondaryText = f[1];
	} else if (p.section == 1) {
		const BOOL jit = p.row == 1, place = p.row == 2, can = !self.busy && !self.done && (!jit || relish_flag("kern.sweet_jit"));
		k = UIListContentConfiguration.subtitleCellConfiguration;
		k.text = place ? @"System app" : jit ? @"JIT" : @"More memory";
		k.secondaryText = place ? kSystemText : jit ? kJITText : kMemoryText;
		k.secondaryTextProperties.color = quiet();
		if (!can)
			k.textProperties.color = UIColor.tertiaryLabelColor;
		UISwitch *w = [UISwitch new];
		w.on = place ? self.system : jit ? self.jit : self.memory;
		w.enabled = can;
		w.accessibilityLabel = k.text;
		__weak AppScreen *me = self;
		[w addAction:[UIAction actionWithHandler:^(UIAction *a) {
			const BOOL on = ((UISwitch *)a.sender).on;
			if (place)
				me.system = on;
			else if (jit)
				me.jit = on;
			else
				me.memory = on;
			if (!me.file)
				[me.tableView reloadSections:[NSIndexSet indexSetWithIndex:2] withRowAnimation:UITableViewRowAnimationNone];
		}] forControlEvents:UIControlEventValueChanged];
		c.accessoryView = w;
	} else if (self.busy) {
		k = UIListContentConfiguration.cellConfiguration;
		k.text = self.doing;
		k.textProperties.color = quiet();
		if (self.part > 0)
			k.text = [NSString stringWithFormat:@"%@, %.0f%%", self.doing, self.part * 100];
		/* no UIProgressView here: as an accessory view it sent the cell's layout round for ever (iOS 27.2) */
		UIActivityIndicatorView *w = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
		[w startAnimating];
		c.accessoryView = w;
	} else {
		k = UIListContentConfiguration.cellConfiguration;
		k.text = self.actions[(NSUInteger)p.row];
		k.textProperties.color = [k.text isEqualToString:@"Remove"] ? UIColor.systemRedColor : self.view.tintColor;
		c.selectionStyle = UITableViewCellSelectionStyleDefault;
	}
	c.contentConfiguration = k;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.section != 2 || self.busy)
		return;
	NSString *a = self.actions[(NSUInteger)p.row];
	NSString *flags = [NSString stringWithFormat:@"%d %d", self.memory, self.jit];
	if ([a isEqualToString:@"Open"]) {
		id ws = ((id (*)(id, SEL))objc_msgSend)(NSClassFromString(@"LSApplicationWorkspace"), NSSelectorFromString(@"defaultWorkspace"));
		if (!((BOOL (*)(id, SEL, id))objc_msgSend)(ws, NSSelectorFromString(@"openApplicationWithBundleID:"), self.bid))
			tell(self, @"It did not open", @"Restart the Home Screen from Relish, then try again.");
	} else if ([a isEqualToString:@"Apply"]) {
		void (^move)(AppScreen *) = ^(AppScreen *me) {
			me.had_memory = me.memory;
			me.had_jit = me.jit;
			if (me.system == me.had_system)
				return;
			[me run:[NSString stringWithFormat:@"app %@ %@", me.system ? @"system" : @"user", me.bid] doing:@"Moving" then:^(AppScreen *him) {
				him.had_system = him.system;
				him.user = !him.system;
				him.removable = YES;
			}];
		};
		if (self.memory != self.had_memory || self.jit != self.had_jit)
			[self run:[NSString stringWithFormat:@"app set %@ %@", flags, self.bid] doing:@"Changing" then:move];
		else
			move(self);
	} else if ([a isEqualToString:@"Remove"]) {
		UIAlertController *q = [UIAlertController alertControllerWithTitle:[NSString stringWithFormat:@"Remove %@?", self.name]
		    message:self.user ? @"This also deletes its data." : @"Its data stays on the phone and is there again when you install it anew." preferredStyle:UIAlertControllerStyleAlert];
		[q addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
		[q addAction:[UIAlertAction actionWithTitle:@"Remove" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) {
			[self run:[@"app remove " stringByAppendingString:self.bid] doing:@"Removing" then:^(AppScreen *me) {
				[me.navigationController popViewControllerAnimated:YES];
			}];
		}]];
		[self presentViewController:q animated:YES completion:nil];
	} else {
		NSString *file = self.file;
		[self run:[NSString stringWithFormat:@"app %@ %@ %@", self.system ? @"install-system" : @"install", flags, file] doing:@"Reading" then:^(AppScreen *me) {
			me.done = YES;
			[NSFileManager.defaultManager removeItemAtPath:[INBOX stringByAppendingPathComponent:file] error:NULL];
		}];
	}
}

- (void)run:(NSString *)line doing:(NSString *)what then:(void (^)(AppScreen *))then
{
	self.busy = YES;
	self.doing = what;
	self.part = 0;
	self.navigationItem.hidesBackButton = YES;
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	[self.tableView reloadData];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSArray *said = relish_ask(line, 900, ^(NSString *l) {
			NSArray<NSString *> *w = [l componentsSeparatedByString:@" "];
			if (w.count < 3 || ![w[0] isEqualToString:@"progress"])
				return;
			dispatch_async(dispatch_get_main_queue(), ^{
				self.doing = w[2];
				self.part = w[1].floatValue / 100;
				/* the row that is there gets new words; nothing is reloaded */
				UITableViewCell *c = self.busy ? [self.tableView cellForRowAtIndexPath:[NSIndexPath indexPathForRow:0 inSection:2]] : nil;
				if (![c.contentConfiguration isKindOfClass:UIListContentConfiguration.class])
					return;
				UIListContentConfiguration *k = [(UIListContentConfiguration *)c.contentConfiguration copy];
				k.text = [NSString stringWithFormat:@"%@, %.0f%%", self.doing, self.part * 100];
				c.contentConfiguration = k;
			});
		}, &why);
		const BOOL ok = said != nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			self.unknown = [said containsObject:@"known=0"];
			self.busy = NO;
			self.doing = nil;
			self.navigationItem.hidesBackButton = NO;
			UIApplication.sharedApplication.idleTimerDisabled = NO;
			if (ok)
				then(self);
			else
				tell(self, @"That did not work", why);
			[self.tableView reloadData];
		});
	});
}

@end

/* ---- the files to install ---- */

@interface InstallScreen : UITableViewController <UIDocumentPickerDelegate>
@property (nonatomic, copy) NSArray<NSString *> *files;
@end

static void
open_file(NSString *name, UINavigationController *nav)
{
	AppScreen *s = [[AppScreen alloc] initWithStyle:UITableViewStyleInsetGrouped];
	s.file = name;
	[nav pushViewController:s animated:YES];
}

void
relish_open_ipa(NSString *name, UINavigationController *nav)
{
	open_file(name, nav);
}

void
relish_take(NSURL *url, UINavigationController *nav)
{
	if (!url.isFileURL || !nav)
		return;
	const BOOL scoped = [url startAccessingSecurityScopedResource];
	UIAlertController *wait = [UIAlertController alertControllerWithTitle:@"Copying the file…" message:nil preferredStyle:UIAlertControllerStyleAlert];
	[nav presentViewController:wait animated:YES completion:^{
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSFileManager *fm = [NSFileManager new];
			NSString *name = file_name(url.lastPathComponent), *to = [INBOX stringByAppendingPathComponent:name];
			__block NSError *e = nil;
			[fm createDirectoryAtPath:INBOX withIntermediateDirectories:YES attributes:nil error:&e];
			if (![url.path.stringByResolvingSymlinksInPath isEqualToString:to.stringByResolvingSymlinksInPath]) {
				NSError *ce = nil;
				[[NSFileCoordinator new] coordinateReadingItemAtURL:url options:0 error:&ce byAccessor:^(NSURL *u) {
					[fm removeItemAtPath:to error:NULL];
					NSError *copy = nil;
					if (![fm copyItemAtPath:u.path toPath:to error:&copy]) {
						e = copy;
						[fm removeItemAtPath:to error:NULL];	/* half a file */
					} else
						e = nil;
				}];
				e = ce ?: e;
				if (!e && [url.path containsString:@"/tmp/"])
					[fm removeItemAtURL:url error:NULL];	/* the picker's own copy */
			}
			if (scoped)
				[url stopAccessingSecurityScopedResource];
			dispatch_async(dispatch_get_main_queue(), ^{
				[wait dismissViewControllerAnimated:YES completion:^{
					if (e)
						tell(nav, @"The file was not copied", e.localizedDescription);
					else
						open_file(name, nav);
				}];
			});
		});
	}];
}

@implementation InstallScreen

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Install an app";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	NSMutableArray *f = [NSMutableArray array];
	for (NSString *n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:INBOX error:NULL])
		if ([n.pathExtension.lowercaseString isEqualToString:@"ipa"] && ![n hasPrefix:@"."])
			[f addObject:n];
	self.files = [f sortedArrayUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
	[self.tableView reloadData];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t { return self.files.count ? 2 : 1; }
- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return s == 0 ? 2 : (NSInteger)self.files.count; }
- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return s == 1 ? @"Ready to install" : nil; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s
{
	return s == 0 ? @"You can also share an IPA file to Relish from Files or Safari. Apps downloaded from the App Store are encrypted and cannot be installed this way." :
	    @"Swipe to delete a file.";
}

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *k = UIListContentConfiguration.valueCellConfiguration;
	if (p.section == 0) {
		k.text = p.row ? @"From your computer…" : @"Choose a file…";
		k.textProperties.color = self.view.tintColor;
	} else {
		NSString *n = self.files[(NSUInteger)p.row];
		k.text = n.stringByDeletingPathExtension;
		k.secondaryText = megabytes((long long)[NSFileManager.defaultManager attributesOfItemAtPath:[INBOX stringByAppendingPathComponent:n] error:NULL].fileSize);
		c.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	}
	c.contentConfiguration = k;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.section == 1) {
		NSString *n = self.files[(NSUInteger)p.row], *ok = file_name(n);	/* put there by hand: a name we can ask for */
		if (![n isEqualToString:ok] && [NSFileManager.defaultManager moveItemAtPath:[INBOX stringByAppendingPathComponent:n]
		    toPath:[INBOX stringByAppendingPathComponent:ok] error:NULL])
			n = ok;
		open_file(n, self.navigationController);
		return;
	}
	if (p.row == 1) {
		[self.navigationController pushViewController:relish_update_screen(@"ipas") animated:YES];
		return;
	}
	UTType *ipa = [UTType typeWithIdentifier:@"com.apple.itunes.ipa"] ?: [UTType typeWithFilenameExtension:@"ipa"];
	UIDocumentPickerViewController *v = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:ipa ? @[ ipa ] : @[ UTTypeData ] asCopy:YES];
	v.delegate = self;
	[self presentViewController:v animated:YES completion:nil];
}

- (BOOL)tableView:(UITableView *)t canEditRowAtIndexPath:(NSIndexPath *)p { return p.section == 1; }

- (void)tableView:(UITableView *)t commitEditingStyle:(UITableViewCellEditingStyle)s forRowAtIndexPath:(NSIndexPath *)p
{
	if (s != UITableViewCellEditingStyleDelete || p.section != 1)
		return;
	[NSFileManager.defaultManager removeItemAtPath:[INBOX stringByAppendingPathComponent:self.files[(NSUInteger)p.row]] error:NULL];
	[self viewWillAppear:NO];
}

- (void)documentPicker:(UIDocumentPickerViewController *)v didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls
{
	NSURL *u = urls.firstObject;
	if (u)
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{	/* the picker is still leaving */
			relish_take(u, self.navigationController);
		});
}

@end

/* ---- what is installed ---- */

@interface AppsScreen : UITableViewController
@property (nonatomic, copy) NSArray<NSArray<NSString *> *> *apps;	/* bid, name, version, memory, jit, ours */
@property (nonatomic, copy) NSString *state;
@end

@implementation AppsScreen

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = @"Installed apps";
	self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
	self.state = @"Looking…";
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *why = nil;
		NSMutableArray *found = [NSMutableArray array];
		NSArray<NSString *> *l = relish_ask(@"app list", 60, nil, &why);
		for (NSString *s in l) {
			NSArray<NSString *> *w = [s componentsSeparatedByString:@"\t"];
			if (w.count == 7 && [w[0] isEqualToString:@"app"])
				[found addObject:[w subarrayWithRange:NSMakeRange(1, 6)]];
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			self.apps = found;
			self.state = l ? @"No apps yet" : why;
			[self.tableView reloadData];
		});
	});
}

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return self.apps.count ? (NSInteger)self.apps.count : 1; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s { return self.apps.count ? @"Apps that did not come with iOS." : nil; }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p
{
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	UIListContentConfiguration *k = UIListContentConfiguration.subtitleCellConfiguration;
	k.secondaryTextProperties.color = quiet();
	if (self.apps.count) {
		NSArray<NSString *> *a = self.apps[(NSUInteger)p.row];
		k.text = a[1];
		k.secondaryText = [NSString stringWithFormat:@"%@%@%@", a[2], a[3].boolValue ? @", more memory" : @"", a[4].boolValue ? @", JIT" : @""];
		c.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	} else {
		k.text = self.state;
		k.textProperties.color = quiet();
		c.selectionStyle = UITableViewCellSelectionStyleNone;
	}
	c.contentConfiguration = k;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p
{
	[t deselectRowAtIndexPath:p animated:YES];
	if (!self.apps.count)
		return;
	NSArray<NSString *> *a = self.apps[(NSUInteger)p.row];
	AppScreen *s = [[AppScreen alloc] initWithStyle:UITableViewStyleInsetGrouped];
	s.bid = a[0];
	s.name = a[1];
	s.memory = s.had_memory = a[3].boolValue;
	s.jit = s.had_jit = a[4].boolValue;
	s.removable = a[5].boolValue;
	s.user = a[5].integerValue == 2;
	s.system = s.had_system = !s.user;
	s.facts = [@[ @[ @"Version", a[2] ], @[ @"Identifier", a[0] ] ] mutableCopy];
	[self.navigationController pushViewController:s animated:YES];
}

@end

UIViewController *relish_install_screen(void) { return [[InstallScreen alloc] initWithStyle:UITableViewStyleInsetGrouped]; }
UIViewController *relish_apps_screen(void) { return [[AppsScreen alloc] initWithStyle:UITableViewStyleInsetGrouped]; }
