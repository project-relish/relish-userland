/*
 * surfcensus (2026-11-27): which IOSurfaces exist, grouped by size and pixel format, with their memory and how many are
 * in use. The kernel's SweetSurface caps buffer surfaces at 1.5 GB in all (SWEET_SURFACE_WIRED_MAX); at the cap every
 * IOSurfaceCreate fails with kIOReturnNoMemory (YouTube: "IOSurface creation failed: e00002bd", CVPixelBufferPool -6662,
 * the video froze and stopped). This finds what holds them.
 *   surfcensus [max-id]     looks up IDs 1.. until 4000 in a row are missing (or max-id), read-only.
 * MIT, as userland/.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <stdio.h>
#include <stdlib.h>

extern IOSurfaceRef IOSurfaceLookup(IOSurfaceID);

int main(int argc, char **argv)
{
	@autoreleasepool {
		const uint32_t max = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 4000000;
		NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *groups = [NSMutableDictionary dictionary];
		uint64_t total = 0, in_use = 0, in_use_bytes = 0;
		uint32_t count = 0, missing = 0, last = 0;
		for (uint32_t id = 1; id <= max && missing < 4000; id++) {
			IOSurfaceRef s = IOSurfaceLookup(id);
			if (s == NULL) {
				missing++;
				continue;
			}
			missing = 0;
			last = id;
			const size_t bytes = IOSurfaceGetAllocSize(s);
			const OSType f = IOSurfaceGetPixelFormat(s);
			char fmt[5] = { (char)(f >> 24), (char)(f >> 16), (char)(f >> 8), (char)f, 0 };
			for (int i = 0; i < 4; i++) {
				if (fmt[i] < 32 || fmt[i] > 126) {
					fmt[i] = '.';
				}
			}
			const BOOL used = IOSurfaceIsInUse(s);
			NSString *key = [NSString stringWithFormat:@"%5zux%-5zu %s", IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), fmt];
			NSMutableArray<NSNumber *> *g = groups[key];
			if (g == nil) {
				g = [NSMutableArray arrayWithObjects:@0, @0, @0, nil];
				groups[key] = g;
			}
			g[0] = @(g[0].unsignedLongLongValue + 1);
			g[1] = @(g[1].unsignedLongLongValue + bytes);
			g[2] = @(g[2].unsignedLongLongValue + (used ? 1 : 0));
			total += bytes;
			count++;
			if (used) {
				in_use++;
				in_use_bytes += bytes;
			}
			CFRelease(s);
		}
		printf("%u surfaces (highest ID %u), %llu MB; in use %llu (%llu MB); cap 1536 MB\n", count, last,
		    (unsigned long long)(total >> 20), (unsigned long long)in_use, (unsigned long long)(in_use_bytes >> 20));
		NSArray<NSString *> *keys = [groups keysSortedByValueUsingComparator:^NSComparisonResult(NSArray *a, NSArray *b) {
			return [b[1] compare:a[1]];
		}];
		printf("  size        fmt   count      MB  in use\n");
		unsigned shown = 0;
		for (NSString *k in keys) {
			NSArray<NSNumber *> *g = groups[k];
			printf("  %s %6llu %7llu %7llu\n", k.UTF8String, g[0].unsignedLongLongValue, g[1].unsignedLongLongValue >> 20,
			    g[2].unsignedLongLongValue);
			if (++shown == 25) {
				break;
			}
		}
	}
	return 0;
}
