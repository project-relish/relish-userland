/*
 * sweet-usbhidd: USB keyboards and mice on macOS 27 / hotdogg (2026-12-09).
 *
 * This kernel has no IOHIDFamily (its classes would collide with the IOHIDEvent / IOHIDEventService stand-ins that
 * SweetHID is built on), so IOUSBHostHIDDevice cannot attach to a USB HID interface and nothing reads it. This daemon
 * does, through IOUSBHost.framework: for every HID interface with the boot subclass (1) and the keyboard (1) or mouse
 * (2) protocol it opens the interface, sends SET_PROTOCOL(boot) (and SET_IDLE(0) for keyboards), reads the interrupt IN
 * endpoint and hands each report to the kernel through sysctl kern.sweet_usbhid (iokit/Kernel/arm/hid/SweetHID.cpp),
 * which posts them through SweetHIDPointer (relative pointer, buttons, wheel) and SweetHIDKeyboard (key up/down).
 * Boot reports: keyboard = modifiers, reserved, 6 key usages; mouse = buttons, dx, dy (int8), wheel (int8, if sent).
 * Run as root (launchd job com.sweet.usbhidd). -v logs every report.
 * MIT, as userland/.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOUSBHost/IOUSBHost.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <string.h>

struct sweet_usbhid_event {
	int32_t type, a, b, c, d;
	uint32_t e;
};

static bool verbose;
static dispatch_queue_t queue;
static NSMutableSet *live;                      /* open SweetUSBHIDDevice objects */
static NSMutableSet *seen;                      /* registry entry IDs of HID interfaces already handled */

static void post(struct sweet_usbhid_event *ev, size_t n)
{
	if (n == 0)
		return;
	if (sysctlbyname("kern.sweet_usbhid", NULL, NULL, ev, n * sizeof(*ev)) != 0) {
		static int said;
		if (said++ < 5)
			fprintf(stderr, "sweet-usbhidd: kern.sweet_usbhid: %s (kernel without it?)\n", strerror(errno));
	}
}

@interface SweetUSBHIDDevice : NSObject
@property (strong) IOUSBHostInterface *intf;
@property (strong) IOUSBHostPipe *pipe;
@property (strong) NSMutableData *buf;
@property int protocol;                         /* 1 keyboard, 2 mouse */
@property uint64_t entryID;
@property (copy) NSString *name;
@end

@implementation SweetUSBHIDDevice {
	uint8_t last[8];
	unsigned logged;
}

- (void)handle:(const uint8_t *)r length:(NSUInteger)len
{
	if (verbose || logged < 6) {
		logged++;
		fprintf(stderr, "sweet-usbhidd: %s report (%lu):", self.name.UTF8String, (unsigned long)len);
		for (NSUInteger i = 0; i < len && i < 16; i++)
			fprintf(stderr, " %02x", r[i]);
		fprintf(stderr, "\n");
	}
	struct sweet_usbhid_event ev[16];
	size_t n = 0;
	if (self.protocol == 2) {
		if (len < 3)
			return;
		ev[n++] = (struct sweet_usbhid_event){ 1, (int8_t)r[1], (int8_t)r[2], len >= 4 ? (int8_t)r[3] : 0, 0, r[0] & 0x1f };
		post(ev, n);
		return;
	}
	if (len < 8)
		return;
	for (int k = 2; k < 8; k++)
		if (r[k] == 1)                          /* ErrorRollOver: too many keys, keep the old state */
			return;
	/* modifiers: bit i = usage 0xE0 + i */
	uint8_t was = last[0], now = r[0];
	for (int i = 0; i < 8 && n < 16; i++)
		if (((was ^ now) >> i) & 1)
			ev[n++] = (struct sweet_usbhid_event){ 2, 0xe0 + i, (now >> i) & 1, 0, 0, 0 };
	/* releases first, then presses */
	for (int i = 2; i < 8 && n < 16; i++) {
		if (last[i] < 4 || memchr(r + 2, last[i], 6))
			continue;
		ev[n++] = (struct sweet_usbhid_event){ 2, last[i], 0, 0, 0, 0 };
	}
	for (int i = 2; i < 8 && n < 16; i++) {
		if (r[i] < 4 || memchr(last + 2, r[i], 6))
			continue;
		ev[n++] = (struct sweet_usbhid_event){ 2, r[i], 1, 0, 0, 0 };
	}
	memcpy(last, r, 8);
	post(ev, n);
}

- (void)read
{
	NSError *err = nil;
	__weak SweetUSBHIDDevice *weakSelf = self;
	BOOL ok = [self.pipe enqueueIORequestWithData:self.buf completionTimeout:0 error:&err
	    completionHandler:^(IOReturn status, NSUInteger bytes) {
		SweetUSBHIDDevice *me = weakSelf;
		if (me == nil)
			return;
		if (status == kIOReturnSuccess) {
			[me handle:(const uint8_t *)me.buf.bytes length:bytes];
			[me read];
		} else if (status == (IOReturn)0xe000404f) {      /* kIOUSBPipeStalled */
			[me.pipe clearStallWithError:nil];
			[me read];
		} else if (status != kIOReturnAborted && status != kIOReturnNotResponding && status != kIOReturnNoDevice) {
			fprintf(stderr, "sweet-usbhidd: %s read 0x%x, retrying\n", me.name.UTF8String, status);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), queue, ^{ [me read]; });
		} else {
			fprintf(stderr, "sweet-usbhidd: %s gone (0x%x)\n", me.name.UTF8String, status);
		}
	}];
	if (!ok)
		fprintf(stderr, "sweet-usbhidd: %s enqueue: %s\n", self.name.UTF8String, err.description.UTF8String);
}
@end

static uint32_t num(io_service_t s, CFStringRef key)
{
	uint32_t v = 0;
	CFTypeRef p = IORegistryEntryCreateCFProperty(s, key, kCFAllocatorDefault, 0);
	if (p && CFGetTypeID(p) == CFNumberGetTypeID())
		CFNumberGetValue(p, kCFNumberSInt32Type, &v);
	if (p)
		CFRelease(p);
	return v;
}

static void attach(io_service_t service)
{
	uint32_t cls = num(service, CFSTR("bInterfaceClass")), sub = num(service, CFSTR("bInterfaceSubClass"));
	uint32_t proto = num(service, CFSTR("bInterfaceProtocol"));
	if (cls != 3)
		return;
	uint64_t eid = 0;
	IORegistryEntryGetRegistryEntryID(service, &eid);
	if ([seen containsObject:@(eid)])
		return;
	[seen addObject:@(eid)];
	io_name_t pname = "";
	io_registry_entry_t parent = 0;
	if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) == KERN_SUCCESS) {
		IORegistryEntryGetName(parent, pname);
		IOObjectRelease(parent);
	}
	/* 2026-12-09: log every HID interface; take keyboard (1) / mouse (2) protocols with or without the boot subclass */
	fprintf(stderr, "sweet-usbhidd: %s interface %u: HID subclass %u protocol %u%s\n", pname,
	    num(service, CFSTR("bInterfaceNumber")), sub, proto, (proto == 1 || proto == 2) ? "" : ": not a keyboard/mouse, skipped");
	if (proto != 1 && proto != 2)
		return;
	NSString *name = [NSString stringWithFormat:@"%s if%u %s", pname, num(service, CFSTR("bInterfaceNumber")),
	    proto == 1 ? "keyboard" : "mouse"];
	SweetUSBHIDDevice *dev = [SweetUSBHIDDevice new];
	dev.protocol = (int)proto;
	dev.entryID = eid;
	dev.name = name;
	NSError *err = nil;
	__weak SweetUSBHIDDevice *weakDev = dev;
	IOUSBHostInterface *intf = [[IOUSBHostInterface alloc] initWithIOService:service options:IOUSBHostObjectInitOptionsNone
	    queue:queue error:&err interestHandler:^(IOUSBHostObject *o, uint32_t type, void *arg) {
		if (type == kIOMessageServiceIsTerminated) {
			SweetUSBHIDDevice *d = weakDev;
			if (d) {
				fprintf(stderr, "sweet-usbhidd: %s removed\n", d.name.UTF8String);
				[d.intf destroy];
				[seen removeObject:@(d.entryID)];
				[live removeObject:d];
			}
		}
	}];
	if (intf == nil) {
		fprintf(stderr, "sweet-usbhidd: %s: open failed: %s (retrying on the next scan)\n", name.UTF8String,
		    err.description.UTF8String);
		[seen removeObject:@(eid)];
		return;
	}
	dev.intf = intf;
	/* the interrupt IN endpoint: the endpoint descriptors after this interface's, up to the next interface */
	const uint8_t *cfg = (const uint8_t *)intf.configurationDescriptor;
	const uint8_t *ifd = (const uint8_t *)intf.interfaceDescriptor;
	uint16_t total = (uint16_t)(cfg[2] | cfg[3] << 8);
	uint8_t ep = 0;
	uint16_t mps = 8;
	for (const uint8_t *d = ifd + ifd[0]; d + 2 <= cfg + total && d[0] >= 2; d += d[0]) {
		if (d[1] == 4)
			break;
		if (d[1] == 5 && d[0] >= 7 && (d[2] & 0x80) && (d[3] & 3) == 3) {
			ep = d[2];
			mps = (uint16_t)((d[4] | d[5] << 8) & 0x7ff);
			break;
		}
	}
	if (ep == 0) {
		fprintf(stderr, "sweet-usbhidd: %s: no interrupt IN endpoint\n", name.UTF8String);
		[intf destroy];
		return;
	}
	uint8_t ifnum = ifd[2];
	IOUSBDeviceRequest req = { .bmRequestType = 0x21, .bRequest = 0x0b, .wValue = 0, .wIndex = ifnum, .wLength = 0 };
	if (![intf sendDeviceRequest:req error:&err])               /* SET_PROTOCOL(boot) */
		fprintf(stderr, "sweet-usbhidd: %s: SET_PROTOCOL: %s\n", name.UTF8String, err.description.UTF8String);
	if (proto == 1) {
		IOUSBDeviceRequest idle = { .bmRequestType = 0x21, .bRequest = 0x0a, .wValue = 0, .wIndex = ifnum, .wLength = 0 };
		[intf sendDeviceRequest:idle error:nil];               /* SET_IDLE(0): report only on change */
	}
	dev.pipe = [intf copyPipeWithAddress:ep error:&err];
	if (dev.pipe == nil) {
		fprintf(stderr, "sweet-usbhidd: %s: pipe %#x: %s\n", name.UTF8String, ep, err.description.UTF8String);
		[intf destroy];
		return;
	}
	dev.buf = [intf ioDataWithCapacity:mps error:&err];
	if (dev.buf == nil) {
		fprintf(stderr, "sweet-usbhidd: %s: buffer: %s\n", name.UTF8String, err.description.UTF8String);
		[intf destroy];
		return;
	}
	/* ioData buffers come at their full capacity and cannot be resized */
	[live addObject:dev];
	fprintf(stderr, "sweet-usbhidd: %s: reading endpoint %#x (%u bytes)\n", name.UTF8String, ep, mps);
	[dev read];
}

static void matched(void *refcon, io_iterator_t it)
{
	io_service_t s;
	while ((s = IOIteratorNext(it))) {
		attach(s);
		IOObjectRelease(s);
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		verbose = argc > 1 && !strcmp(argv[1], "-v");
		setvbuf(stderr, NULL, _IOLBF, 0);
		queue = dispatch_queue_create("sweet-usbhidd", DISPATCH_QUEUE_SERIAL);
		live = [NSMutableSet set];
		seen = [NSMutableSet set];
		IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
		IONotificationPortSetDispatchQueue(port, queue);
		io_iterator_t it = 0;
		/*
		 * Publish, not first match: with no HID driver in this kernel IOKit never finishes matching a HID interface
		 * (registered, !matched, busy 1 for minutes), and first-match notifications only come after it does.
		 */
		kern_return_t kr = IOServiceAddMatchingNotification(port, kIOPublishNotification,
		    IOServiceMatching("IOUSBHostInterface"), matched, NULL, &it);
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "sweet-usbhidd: matching notification: 0x%x\n", kr);
			return 1;
		}
		fprintf(stderr, "sweet-usbhidd: ---- started %s ----\n", [[NSDate date] description].UTF8String);
		fprintf(stderr, "sweet-usbhidd: watching for USB boot keyboards and mice\n");
		dispatch_async(queue, ^{ matched(NULL, it); });
		/*
		 * 2026-12-09: at boot no publish notification came for the receiver's interfaces (IOKit's matching is stuck
		 * on HID interfaces with no HID kext here, and notifications queue behind it); a restart found them at once
		 * by listing. So also list every 2 s and take any HID interface not handled yet.
		 */
		dispatch_source_t scan = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
		dispatch_source_set_timer(scan, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC,
		    200 * NSEC_PER_MSEC);
		/*
		 * v49: IOServiceGetMatchingServices (and every notification) only returns services that FINISHED matching,
		 * and a HID interface never does here (registered, !matched, busy). USB devices do (the composite driver
		 * attaches): list those and walk their children in the registry, matched or not.
		 */
		dispatch_source_set_event_handler(scan, ^{
			io_iterator_t devs = 0;
			if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &devs) !=
			    KERN_SUCCESS)
				return;
			io_service_t dev;
			while ((dev = IOIteratorNext(devs))) {
				io_iterator_t kids = 0;
				if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &kids) == KERN_SUCCESS) {
					io_registry_entry_t k;
					while ((k = IOIteratorNext(kids))) {
						if (IOObjectConformsTo(k, "IOUSBHostInterface"))
							attach(k);
						IOObjectRelease(k);
					}
					IOObjectRelease(kids);
				}
				IOObjectRelease(dev);
			}
			IOObjectRelease(devs);
		});
		dispatch_resume(scan);
		dispatch_main();
	}
}
