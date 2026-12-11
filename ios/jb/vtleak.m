/*
 * vtleak (2026-11-27): does VideoToolbox keep decoded frames when the client lets go of them?
 *
 * YouTube: IOSurfaces grew about 25 a second until SweetSurface's 1.5 GB cap (decoded 1280x720 '420v' frames held in
 * videocodecd, 854x480 BGRA copies in videocodecd and YouTube), then video froze. This decodes a movie file's video
 * track with a VTDecompressionSession the plain way (each frame's image dropped in the output callback, as a client
 * that is done with it) and counts the system's IOSurfaces every 60 frames. Flat counts: VideoToolbox and the kernel
 * give frames back, and YouTube itself keeps them. Growing counts: they are kept below the client.
 *   vtleak FILE [WIDTHxHEIGHT] [metal]
 *     WIDTHxHEIGHT: ask for BGRA at that size (as YouTube's 854x480; 0x0: the decoder's own)
 *     metal: also make a Metal texture of each frame through a CVMetalTextureCache and drop it, as an app that draws
 *            the video with Metal does (the result shows whether those textures let go of their IOSurfaces)
 * 2026-11-27 run 1 (Bridge outro, avc1 354x443): flat counts both ways, but 153 of 263 frames came back failed: the
 * first failures are printed with their status and flags.
 * MIT, as userland/.
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern IOSurfaceRef IOSurfaceLookup(IOSurfaceID);

static unsigned frames_out, frames_failed, textures;
static CVMetalTextureCacheRef texture_cache;

static void
census(const char *when)
{
	unsigned count = 0, used = 0, missing = 0;
	uint64_t bytes = 0;
	for (uint32_t id = 1; missing < 4000; id++) {
		IOSurfaceRef s = IOSurfaceLookup(id);
		if (s == NULL) {
			missing++;
			continue;
		}
		missing = 0;
		count++;
		bytes += IOSurfaceGetAllocSize(s);
		used += IOSurfaceIsInUse(s) ? 1 : 0;
		CFRelease(s);
	}
	printf("%-14s frames out %5u (failed %u, textures %u): %u surfaces, %llu MB, in use %u\n", when, frames_out, frames_failed, textures, count,
	    (unsigned long long)(bytes >> 20), used);
	fflush(stdout);
}

static void
output(void *ref, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime dur)
{
	(void)ref;
	(void)frame;
	(void)flags;
	(void)pts;
	(void)dur;
	if (status != noErr || image == NULL) {
		if (frames_failed++ < 6) {
			printf("  frame failed: status %d, flags %#x, image %p\n", (int)status, (unsigned)flags, (void *)image);
		}
		return;
	}
	frames_out++;
	if (texture_cache != NULL) {
		CVMetalTextureRef t = NULL;
		const MTLPixelFormat mf = CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_32BGRA ?
		    MTLPixelFormatBGRA8Unorm : MTLPixelFormatR8Unorm;
		const size_t w = CVPixelBufferIsPlanar(image) ? CVPixelBufferGetWidthOfPlane(image, 0) : CVPixelBufferGetWidth(image);
		const size_t h = CVPixelBufferIsPlanar(image) ? CVPixelBufferGetHeightOfPlane(image, 0) : CVPixelBufferGetHeight(image);
		CVReturn r = CVMetalTextureCacheCreateTextureFromImage(NULL, texture_cache, image, NULL, mf, w, h, 0, &t);
		if (r == kCVReturnSuccess && t != NULL) {
			if (CVMetalTextureGetTexture(t) != nil) {
				textures++;
			}
			CFRelease(t);
		} else if (textures == 0 && frames_out < 3) {
			printf("  no Metal texture: %d\n", r);
		}
		if (frames_out % 30 == 0) {
			CVMetalTextureCacheFlush(texture_cache, 0);
		}
	}
	/* image is not ours to release: VideoToolbox drops it when this returns */
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: vtleak FILE [WIDTHxHEIGHT] [metal]\n");
			return 2;
		}
		int width = 0, height = 0;
		if (argc > 2 && sscanf(argv[2], "%dx%d", &width, &height) != 2) {
			fprintf(stderr, "size as WIDTHxHEIGHT\n");
			return 2;
		}
		if (argc > 3 && strcmp(argv[3], "metal") == 0) {
			id<MTLDevice> device = MTLCreateSystemDefaultDevice();
			if (device == nil || CVMetalTextureCacheCreate(NULL, NULL, device, NULL, &texture_cache) != kCVReturnSuccess) {
				fprintf(stderr, "no Metal device or texture cache\n");
				return 1;
			}
			CFRetain((__bridge CFTypeRef)device);   /* kept for the run */
		}
		AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(argv[1])] options:nil];
		dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
		__block NSArray<AVAssetTrack *> *tracks = nil;
		[asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *t, NSError *e) {
			tracks = t;
			if (e != nil) {
				fprintf(stderr, "tracks: %s\n", e.description.UTF8String);
			}
			dispatch_semaphore_signal(loaded);
		}];
		dispatch_semaphore_wait(loaded, DISPATCH_TIME_FOREVER);
		if (tracks.count == 0) {
			fprintf(stderr, "no video track in %s\n", argv[1]);
			return 1;
		}
		NSError *error = nil;
		AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
		AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0] outputSettings:nil];
		[reader addOutput:out];
		if (![reader startReading]) {
			fprintf(stderr, "reader: %s\n", reader.error.description.UTF8String);
			return 1;
		}
		CMSampleBufferRef first = [out copyNextSampleBuffer];
		if (first == NULL) {
			fprintf(stderr, "no samples\n");
			return 1;
		}
		/* the track's own description: the first sample can be one without (an edit or marker sample) */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		CMVideoFormatDescriptionRef format = (__bridge CMVideoFormatDescriptionRef)tracks[0].formatDescriptions.firstObject;
#pragma clang diagnostic pop
		if (format == NULL) {
			format = CMSampleBufferGetFormatDescription(first);
		}
		if (format == NULL) {
			fprintf(stderr, "no format description for the video track\n");
			return 1;
		}
		const FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
		const CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(format);
		printf("%s: '%.4s' %dx%d, output %s\n", argv[1], (const char *)&(FourCharCode){ CFSwapInt32HostToBig(codec) },
		    dim.width, dim.height, width ? argv[2] : "decoder's own");
		if (texture_cache != NULL) {
			printf("each frame also made into a Metal texture\n");
		}
		NSDictionary *attrs = width == 0 ? nil : @{
			(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
			(id)kCVPixelBufferWidthKey : @(width),
			(id)kCVPixelBufferHeightKey : @(height),
			(id)kCVPixelBufferIOSurfacePropertiesKey : @{},
		};
		VTDecompressionOutputCallbackRecord cb = { output, NULL };
		VTDecompressionSessionRef session = NULL;
		OSStatus status = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)attrs, &cb, &session);
		if (status != noErr) {
			fprintf(stderr, "VTDecompressionSessionCreate: %d\n", (int)status);
			return 1;
		}
		census("before");
		unsigned in = 0;
		for (CMSampleBufferRef sample = first; sample != NULL; sample = [out copyNextSampleBuffer]) {
			if (CMSampleBufferGetNumSamples(sample) > 0 && CMSampleBufferGetDataBuffer(sample) != NULL) {
				status = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, NULL);
				if (status != noErr) {
					frames_failed++;
				}
				if (++in % 60 == 0) {
					VTDecompressionSessionWaitForAsynchronousFrames(session);
					census("decoding");
				}
			}
			CFRelease(sample);
		}
		VTDecompressionSessionWaitForAsynchronousFrames(session);
		census("all decoded");
		VTDecompressionSessionInvalidate(session);
		CFRelease(session);
		sleep(2);
		census("session gone");
	}
	return 0;
}
