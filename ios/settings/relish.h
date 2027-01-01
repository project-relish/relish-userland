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
UIViewController *relish_finger_screen(void);	/* finger.m */
/* finger.m: adds one, over the whole screen; also in Settings (prefs.m), without a passcode: it was given there already */
@interface RelishAddFinger : UIViewController
@property (nonatomic, copy) NSString *passcode;
@property (nonatomic, copy) void (^done)(NSString *trouble);		/* nil: added; empty: cancelled */
@end
/* enroll.m: the same on Apple's own Touch ID screens; RelishAddFinger where they are not as expected. PASSCODE nil: given already */
void relish_add_finger(UIViewController *page, NSString *passcode, void (^done)(NSString *trouble));
void relish_note(NSString *what);		/* a line in /var/local/gl.log */
@interface RelishQuiet : NSObject		/* answers what it does not know with nothing, and notes it */
@end
/* touchdev.m: in this program the sensor is iOS's own Touch ID device from now on; NO: BiometricKit is not as expected */
id relish_the_device(void);			/* that device (touchdev.m) */
BOOL relish_touch_device(void);
void relish_fingers_changed(void);
extern void (*relish_look_failed)(void);
/* the page of a file that is in our inbox */
void relish_open_ipa(NSString *name, UINavigationController *nav);
/* a file handed over by another app (Files, Safari): to our inbox, then its page */
void relish_take(NSURL *url, UINavigationController *nav);
