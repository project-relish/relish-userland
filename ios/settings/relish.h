/* What the Relish app's files share. MIT. */
#import <UIKit/UIKit.h>

/* one request to relish-settingsd. Its lines without the last, nil with *why when that was not "ok". EACH: lines as they come (may be NULL).
 * Not on the main thread */
NSArray<NSString *> *relish_ask(NSString *line, int seconds, void (^each)(NSString *line), NSString **why);
BOOL relish_flag(const char *sysctl);		/* it is there and 1 */

/* apps.m: the two screens under "Apps" */
UIViewController *relish_install_screen(void);
UIViewController *relish_apps_screen(void);
/* updates.m: "boot", "ios", "pieces", "server", "tweaks", and "ipas" (the files on the computer) */
UIViewController *relish_update_screen(NSString *which);
/* the page of a file that is in our inbox */
void relish_open_ipa(NSString *name, UINavigationController *nav);
/* a file handed over by another app (Files, Safari): to our inbox, then its page */
void relish_take(NSURL *url, UINavigationController *nav);
