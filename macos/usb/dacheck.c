/*
 * dacheck: run DiskArbitration's DADiskCreateFromIOMedia() checks (diskarbitrationd/DADisk.c) on one disk and say
 * which fails. 2026-12-08: diskarbitrationd logs "unable to create disk" for every disk under the USB chain
 * (disk1, disk1sN, disk2, disk2s1, disk3, disk3s2) and creates disk0sN fine.  usage: dacheck disk1
 * MIT, as userland/.
 */
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

static int bad;
static void say(int ok, const char *what, const char *detail)
{
	printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
	if (!ok)
		bad++;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: dacheck diskN[sM]\n");
		return 2;
	}
	io_service_t media = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, argv[1]));
	if (!media) {
		printf("no IOMedia with BSD Name %s\n", argv[1]);
		return 1;
	}
	io_name_t cls;
	IOObjectGetClass(media, cls);
	printf("%s: class %s\n", argv[1], cls);
	CFMutableDictionaryRef props = NULL;
	say(IORegistryEntryCreateCFProperties(media, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props, "media properties", "");
	static const char *req[] = { "Preferred Block Size", "BSD Name", "BSD Major", "BSD Minor", "BSD Unit", "Content", "Ejectable",
		"Leaf", "Removable", "Size", "Whole", "Writable" };
	for (unsigned i = 0; props && i < sizeof(req) / sizeof(req[0]); i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, req[i], kCFStringEncodingUTF8);
		say(CFDictionaryContainsKey(props, k), "media key", req[i]);
		CFRelease(k);
	}
	CFTypeRef icon = IORegistryEntrySearchCFProperty(media, kIOServicePlane, CFSTR("IOMediaIcon"), NULL,
	    kIORegistryIterateParents | kIORegistryIterateRecursively);
	say(icon != NULL, "IOMediaIcon (media or a service-plane parent)", "");
	io_name_t name;
	say(IORegistryEntryGetName(media, name) == KERN_SUCCESS, "media name", name);
	io_string_t path = "";
	kern_return_t dt = IORegistryEntryGetPath(media, kIODeviceTreePlane, path);
	if (dt != KERN_SUCCESS) {
		kern_return_t sv = IORegistryEntryGetPath(media, kIOServicePlane, path);
		char d[64];
		snprintf(d, sizeof(d), "device tree 0x%x, service 0x%x, %zu chars", dt, sv, strlen(path));
		say(sv == KERN_SUCCESS, "media path", d);
	} else {
		say(1, "media path (device tree)", path);
	}
	/* device: nearest service-plane parent conforming to IOBlockStorageDevice */
	io_service_t dev = 0;
	io_iterator_t it;
	if (IORegistryEntryCreateIterator(media, kIOServicePlane, kIORegistryIterateParents | kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
		io_registry_entry_t e;
		while (!dev && (e = IOIteratorNext(it))) {
			if (IOObjectConformsTo(e, "IOBlockStorageDevice"))
				dev = e;
			else
				IOObjectRelease(e);
		}
		IOObjectRelease(it);
	}
	if (dev) {
		IORegistryEntryGetName(dev, name);
	}
	say(dev != 0, "IOBlockStorageDevice parent", dev ? name : "");
	if (dev) {
		CFMutableDictionaryRef dp = NULL;
		say(IORegistryEntryCreateCFProperties(dev, &dp, kCFAllocatorDefault, 0) == KERN_SUCCESS, "device properties", "");
		io_string_t dpath = "";
		kern_return_t r = IORegistryEntryGetPath(dev, kIOServicePlane, dpath);
		say(r == KERN_SUCCESS, "device path (service)", dpath);
	}
	/* bus: service-plane parents that are also in the device tree plane */
	if (IORegistryEntryCreateIterator(media, kIOServicePlane, kIORegistryIterateParents | kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
		io_registry_entry_t e;
		while ((e = IOIteratorNext(it))) {
			if (IORegistryEntryInPlane(e, kIODeviceTreePlane)) {
				io_name_t n = "";
				io_string_t p = "";
				kern_return_t rn = IORegistryEntryGetNameInPlane(e, kIODeviceTreePlane, n);
				kern_return_t rp = IORegistryEntryGetPath(e, kIODeviceTreePlane, p);
				char d[700];
				snprintf(d, sizeof(d), "name %s (0x%x), path %s (0x%x)", n, rn, p, rp);
				say(rn == KERN_SUCCESS && rp == KERN_SUCCESS, "device-tree-plane parent", d);
			}
			IOObjectRelease(e);
		}
		IOObjectRelease(it);
	}
	printf("%d check(s) failed\n", bad);
	return bad != 0;
}
