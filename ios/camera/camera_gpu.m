/* See camera_gpu.h. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "camera_gpu.h"
#include "camera_gpu_metallib.h"        /* made by the build: camera_gpu.metal compiled, as bytes */

extern void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));     /* camera_device.c */
#define said hakios_camera_say

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;        /* for all of these */
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> picture_kernel, turn_kernel;
static id<MTLTexture> gamma_table;      /* the ISP's, once it is known (it never changes) */
static bool tried;
static unsigned failed;

/* the frames' memory: the header ends where a page does, so that the lines begin on one, as the texture over them wants it */
static struct {
	void *map, *frame;
	size_t bytes;
	id<MTLTexture> lines;
} frames[SWEET_GPU_FRAMES];

/* the last surfaces drawn into or from: a buffer over the whole of each, and its planes as textures once they are read */
#define SURFACES        24
static struct surface { IOSurfaceRef surface; id<MTLBuffer> buffer; id<MTLTexture> y, uv; uint64_t used; } surfaces[SURFACES];
static uint64_t uses;

struct job {
	id<MTLCommandBuffer> commands;
};

/* lock held: the device and the kernels, made once */
static bool
ready(void)
{
	if (tried) {
		return picture_kernel != nil && turn_kernel != nil && failed < 3;
	}
	tried = true;
	device = MTLCreateSystemDefaultDevice();
	queue = [device newCommandQueue];

	dispatch_data_t data = dispatch_data_create(camera_gpu_metallib, camera_gpu_metallib_len, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
	NSError *error = nil;
	id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
	dispatch_release(data);
	id<MTLComputePipelineState> *kernels[2] = { &picture_kernel, &turn_kernel };
	NSString *names[2] = { @"sweet_picture", @"sweet_turn" };

	for (int i = 0; i < 2 && library != nil; i++) {
		id<MTLFunction> function = [library newFunctionWithName:names[i]];

		if (function != nil) {
			*kernels[i] = [device newComputePipelineStateWithFunction:function error:&error];
			[function release];
		}
	}
	[library release];
	bool ok = queue != nil && picture_kernel != nil && turn_kernel != nil;
	said("gpu: the picture and the preview %s%s", ok ? "on the GPU" : "stay on the processors: ",
	    ok ? "" : error != nil ? [[error localizedDescription] UTF8String] : "no device or kernel");
	if (!ok) {
		failed = 3;
	}
	return ok;
}

/* a texture the kernels only read, over a buffer's bytes; the caller releases it. nil: a place or rows the GPU cannot read so */
static id<MTLTexture>
texture_over(id<MTLBuffer> buffer, MTLPixelFormat format, size_t width, size_t height, size_t offset, size_t row)
{
	if (buffer == nil || offset % 64 != 0 || row % 64 != 0) {
		return nil;
	}
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];

	[d setStorageMode:MTLStorageModeShared];
	[d setUsage:MTLTextureUsageShaderRead];
	return [buffer newTextureWithDescriptor:d offset:offset bytesPerRow:row];
}

void *
sweet_gpu_frame_alloc(unsigned which, const struct hakios_camera_frame *f)
{
	size_t page = (size_t)getpagesize(), rows = (f->height + FRAME_LINES - 1) / FRAME_LINES, row = (size_t)f->stride * FRAME_LINES;
	size_t lines = (rows * row + page - 1) & ~(page - 1), bytes = page + lines;

	if (which >= SWEET_GPU_FRAMES || f->header_bytes > page || lines == 0) {
		return NULL;
	}
	uint8_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);

	if (p == MAP_FAILED) {
		return NULL;
	}
	@autoreleasepool {
		pthread_mutex_lock(&lock);
		frames[which].map = p;
		frames[which].bytes = bytes;
		frames[which].frame = p + page - f->header_bytes;
		if (ready() && f->stride % 4 == 0) {
			id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:p + page length:lines options:MTLResourceStorageModeShared deallocator:nil];

			frames[which].lines = texture_over(buffer, MTLPixelFormatR32Uint, f->stride, rows, 0, row);
			[buffer release];       /* (the texture has it) */
		}
		pthread_mutex_unlock(&lock);
	}
	return frames[which].frame;
}

/* lock held */
static void
forget(struct surface *s)
{
	if (s->surface != NULL) {
		[s->y release];
		[s->uv release];
		[s->buffer release];
		CFRelease(s->surface);
		memset(s, 0, sizeof(*s));
	}
}

void
sweet_gpu_frame_free(unsigned which)
{
	void *map;
	size_t bytes;

	if (which >= SWEET_GPU_FRAMES) {
		return;
	}
	@autoreleasepool {
		pthread_mutex_lock(&lock);
		map = frames[which].map;
		bytes = frames[which].bytes;
		[frames[which].lines release];
		memset(&frames[which], 0, sizeof(frames[which]));
		/* and the surfaces: the session's pools are gone with it */
		for (int i = 0; i < SURFACES; i++) {
			forget(&surfaces[i]);
		}
		pthread_mutex_unlock(&lock);
	}
	if (map != NULL) {
		munmap(map, bytes);
	}
}

/* lock held: the entry of a surface, its buffer made */
static struct surface *
surface_entry(IOSurfaceRef surface)
{
	struct surface *s = &surfaces[0];

	for (int i = 0; i < SURFACES; i++) {
		if (surfaces[i].surface == surface) {
			surfaces[i].used = ++uses;
			return &surfaces[i];
		}
		s = surfaces[i].used < s->used ? &surfaces[i] : s;
	}
	void *base = IOSurfaceGetBaseAddress(surface);
	size_t page = (size_t)getpagesize(), length = (IOSurfaceGetAllocSize(surface) + page - 1) & ~(page - 1);

	if (base == NULL || length == 0 || ((uintptr_t)base & (page - 1)) != 0) {
		return NULL;
	}
	id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:base length:length options:MTLResourceStorageModeShared deallocator:nil];

	if (buffer == nil) {
		return NULL;
	}
	forget(s);
	s->surface = (IOSurfaceRef)CFRetain(surface);
	s->buffer = buffer;
	s->used = ++uses;
	return s;
}

/* a two-plane buffer the kernels take: its planes' places in its surface; locked by the caller */
static bool
planes(CVPixelBufferRef pb, uint32_t *y, uint32_t *y_row, uint32_t *uv, uint32_t *uv_row)
{
	IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
	size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
	OSType format = CVPixelBufferGetPixelFormatType(pb);

	if (format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
		return false;
	}
	if (surface == NULL || CVPixelBufferGetPlaneCount(pb) != 2 || w < 4 || h < 2 || w % 4 != 0 || h % 2 != 0) {
		return false;
	}
	uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
	*y = (uint32_t)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 0) - base);
	*uv = (uint32_t)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 1) - base);
	*y_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, 0);
	*uv_row = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, 1);
	return base != 0 && ((*y | *uv | *y_row | *uv_row) & 3) == 0;
}

/* a kernel over a picture's 4x2 blocks */
static void
dispatch(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> kernel, id<MTLTexture> a, id<MTLTexture> b, id<MTLBuffer> to,
    const void *params, size_t bytes, size_t w, size_t h)
{
	[encoder setComputePipelineState:kernel];
	[encoder setTexture:a atIndex:0];
	[encoder setTexture:b atIndex:1];
	[encoder setBuffer:to offset:0 atIndex:0];
	[encoder setBytes:params length:bytes atIndex:1];
	[encoder dispatchThreadgroups:MTLSizeMake((w / 4 + 7) / 8, (h / 2 + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
}

/* why a frame was not taken, once: the processors draw it */
static void *
not_taken(const char *why)
{
	static bool told;

	if (!told) {
		told = true;
		said("gpu: a frame left to the processors: %s", why);
	}
	return NULL;
}

/* lock held */
static void *
begin(const struct isp *isp, const struct hakios_camera_frame *f, unsigned which, const struct sweet_gpu_work *work)
{
	struct picture_params p[SWEET_GPU_PICTURES];
	struct turn_params t;
	struct surface *from = NULL, *to = NULL;
	struct job *job;

	if (!ready()) {
		return NULL;
	}
	if (which >= SWEET_GPU_FRAMES || frames[which].frame != (const void *)f || frames[which].lines == nil) {
		return not_taken("its lines are not a texture");
	}
	if (gamma_table == nil) {
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint width:GAMMA_WIDTH
		    height:GAMMA_SIZE / GAMMA_WIDTH mipmapped:NO];

		[d setStorageMode:MTLStorageModeShared];
		[d setUsage:MTLTextureUsageShaderRead];
		gamma_table = [device newTextureWithDescriptor:d];
		if (gamma_table == nil) {
			return not_taken("no gamma table");
		}
		[gamma_table replaceRegion:MTLRegionMake2D(0, 0, GAMMA_WIDTH, GAMMA_SIZE / GAMMA_WIDTH) mipmapLevel:0 withBytes:isp->gamma
		    bytesPerRow:GAMMA_WIDTH];
	}
	/* everything that may not do first, then the commands */
	memset(p, 0, sizeof(p));
	memset(&t, 0, sizeof(t));
	for (unsigned i = 0; i < work->pictures; i++) {
		CVPixelBufferRef pb = work->to[i];

		if (!planes(pb, &p[i].y, &p[i].y_row, &p[i].uv, &p[i].uv_row) || surface_entry(CVPixelBufferGetIOSurface(pb)) == NULL) {
			return not_taken("a picture's buffer");
		}
		if (!isp_gpu_setup(isp, f, (uint32_t)CVPixelBufferGetWidth(pb), (uint32_t)CVPixelBufferGetHeight(pb), &p[i])) {
			return not_taken("lens shading or a colour matrix");
		}
		p[i].video = CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
		p[i].scaled = p[i].scaled && !work->rough[i];
	}
	if (work->preview != NULL) {
		size_t w = p[0].width, h = p[0].height, cw = w, ch = h;

		from = surface_entry(CVPixelBufferGetIOSurface(work->to[0]));
		if (from != NULL && from->y == nil) {
			from->y = texture_over(from->buffer, MTLPixelFormatR8Unorm, w, h, p[0].y, p[0].y_row);
		}
		if (from != NULL && from->uv == nil) {
			from->uv = texture_over(from->buffer, MTLPixelFormatRG8Unorm, w / 2, h / 2, p[0].uv, p[0].uv_row);
		}
		to = CVPixelBufferGetIOSurface(work->preview) != NULL ? surface_entry(CVPixelBufferGetIOSurface(work->preview)) : NULL;
		if (from == NULL || from->y == nil || from->uv == nil || to == NULL ||
		    !planes(work->preview, &t.to_y, &t.to_y_row, &t.to_uv, &t.to_uv_row)) {
			return not_taken("the preview's buffer");
		}
		/* the preview's height runs along the picture's width: the middle of the picture in its shape */
		t.dw = (uint32_t)CVPixelBufferGetWidth(work->preview);
		t.dh = (uint32_t)CVPixelBufferGetHeight(work->preview);
		if (w * t.dw > h * t.dh) {
			cw = h * t.dh / t.dw;
		} else {
			ch = w * t.dw / t.dh;
		}
		t.front = work->front;
		t.x0 = (float)((w - cw) / 2) / (float)w;
		t.y0 = (float)((h - ch) / 2) / (float)h;
		t.along = (float)cw / (float)t.dh / (float)w;
		t.across = (float)ch / (float)t.dw / (float)h;
	}
	job = calloc(1, sizeof(*job));
	if (job == NULL) {
		return NULL;
	}
	job->commands = [[queue commandBuffer] retain];

	id<MTLComputeCommandEncoder> encoder = [job->commands computeCommandEncoder];

	for (unsigned i = 0; i < work->pictures; i++) {
		dispatch(encoder, picture_kernel, frames[which].lines, gamma_table, surface_entry(CVPixelBufferGetIOSurface(work->to[i]))->buffer,
		    &p[i], sizeof(p[i]), p[i].width, p[i].height);
	}
	if (work->preview != NULL) {
		dispatch(encoder, turn_kernel, from->y, from->uv, to->buffer, &t, sizeof(t), t.dw, t.dh);
	}
	[encoder endEncoding];
	[job->commands commit];
	return job;
}

void *
sweet_gpu_begin(const struct isp *isp, const struct hakios_camera_frame *f, unsigned which, const struct sweet_gpu_work *work)
{
	void *job = NULL;

	if (work->pictures == 0 || work->pictures > SWEET_GPU_PICTURES) {
		return NULL;
	}
	@autoreleasepool {
		pthread_mutex_lock(&lock);
		job = begin(isp, f, which, work);
		pthread_mutex_unlock(&lock);
	}
	return job;
}

bool
sweet_gpu_end(void *context)
{
	struct job *job = context;
	bool ok;

	@autoreleasepool {
		[job->commands waitUntilCompleted];
		ok = job->commands != nil && [job->commands status] == MTLCommandBufferStatusCompleted;
		if (!ok) {
			said("gpu: a picture failed: %s", [job->commands error] != nil ?
			    [[[job->commands error] localizedDescription] UTF8String] : "no reason given");
			pthread_mutex_lock(&lock);
			failed++;
			pthread_mutex_unlock(&lock);
		}
		[job->commands release];
	}
	free(job);
	return ok;
}
