/*
 * cstest: Metal compute on the phone's driver, every result compared with the same sum on the CPU (compute-test.sh).
 *   cstest DIR [NAME]     DIR holds cstest.metallib; NAME: only the tests whose name contains it
 * Copyright 2026 Project Relish. MIT
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <math.h>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;
static int failed;
static double pipe_ms;

static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return mach_absolute_time() * (double)t.numer / t.denom / 1e6; }

static id<MTLComputePipelineState>
pipe_with(NSString *name, MTLFunctionConstantValues *c)
{
	NSError *e = nil;
	id<MTLFunction> f = c ? [lib newFunctionWithName:name constantValues:c error:&e] : [lib newFunctionWithName:name];
	double t = now();
	id<MTLComputePipelineState> p = f ? [dev newComputePipelineStateWithFunction:f error:&e] : nil;
	pipe_ms = now() - t;
	if (!p)
		printf("no pipeline for %s: %s\n", name.UTF8String, e.description.UTF8String);
	return p;
}
static id<MTLComputePipelineState> pipe_for(NSString *name) { return pipe_with(name, nil); }

static double
run(void (^encode)(id<MTLComputeCommandEncoder> e))
{
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
	encode(e);
	[e endEncoding];
	double t = now();
	[cb commit];
	[cb waitUntilCompleted];
	if (cb.status == MTLCommandBufferStatusError)
		printf("  command buffer: %s\n", cb.error.description.UTF8String);
	return now() - t;
}

static id<MTLBuffer> buf(size_t n) { id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared]; memset(b.contents, 0xa5, n); return b; }

static void
say(const char *name, long wrong, long of, NSString *first, double ms)
{
	failed += wrong != 0;
	printf("%-22s %s: %ld of %ld wrong; pipeline %.1f ms, run %.1f ms%s%s\n", name, wrong ? "WRONG" : "OK", wrong, of, pipe_ms, ms, wrong ? "; first: " : "", wrong ? first.UTF8String : "");
}
#define BAD(...) do { if (!wrong++) first = [NSString stringWithFormat:__VA_ARGS__]; } while (0)

typedef struct { uint32_t grid[3], local[3], group[3], size[3], groups[3], threads[3], index, full; } Ids;

static void
ids(const char *name, MTLSize grid, MTLSize per, bool threads)
{
	id<MTLComputePipelineState> p = pipe_for(@"ids");
	if (!p) { failed++; return; }
	MTLSize t = threads ? grid : MTLSizeMake(grid.width * per.width, grid.height * per.height, grid.depth * per.depth);
	const NSUInteger n = t.width * t.height * t.depth, off = 68;
	id<MTLBuffer> b = buf(n * sizeof(Ids) + off);
	struct { uint32_t x, y; } stride = { (uint32_t)t.width, (uint32_t)(t.width * t.height) };	/* (a block takes no arrays) */
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:b offset:off atIndex:3]; [e setBytes:&stride length:8 atIndex:7];
		if (threads) [e dispatchThreads:grid threadsPerThreadgroup:per]; else [e dispatchThreadgroups:grid threadsPerThreadgroup:per];
	});
	const NSUInteger T[3] = { t.width, t.height, t.depth }, P[3] = { per.width, per.height, per.depth };
	long wrong = 0; NSString *first = nil;
	for (NSUInteger i = 0; i < n; i++) {
		Ids o; memcpy(&o, (char *)b.contents + off + i * sizeof(o), sizeof(o));
		const NSUInteger g[3] = { i % T[0], i / T[0] % T[1], i / T[0] / T[1] };
		bool ok = true; NSUInteger s[3], l[3];
		for (int k = 0; k < 3; k++) {
			l[k] = g[k] % P[k]; s[k] = MIN(P[k], T[k] - g[k] / P[k] * P[k]);
			ok &= o.grid[k] == g[k] && o.local[k] == l[k] && o.group[k] == g[k] / P[k] && o.size[k] == s[k] && o.groups[k] == (T[k] + P[k] - 1) / P[k] && o.threads[k] == T[k];
		}
		ok &= o.index == l[0] + s[0] * (l[1] + s[1] * l[2]) && o.full == (P[0] | P[1] << 8 | P[2] << 16);
		if (!ok) BAD(@"thread %lu %lu %lu: grid %u %u %u local %u %u %u group %u %u %u size %u %u %u groups %u %u %u threads %u %u %u index %u full %x", g[0], g[1], g[2],
			o.grid[0], o.grid[1], o.grid[2], o.local[0], o.local[1], o.local[2], o.group[0], o.group[1], o.group[2], o.size[0], o.size[1], o.size[2],
			o.groups[0], o.groups[1], o.groups[2], o.threads[0], o.threads[1], o.threads[2], o.index, o.full);
	}
	say(name, wrong, n, first, ms);
}

static void
mixed(const char *name)
{
	MTLFunctionConstantValues *c = [MTLFunctionConstantValues new];
	uint32_t scale = 5; bool twice = true;
	[c setConstantValue:&scale type:MTLDataTypeUInt atIndex:0]; [c setConstantValue:&twice type:MTLDataTypeBool atIndex:1];
	id<MTLComputePipelineState> p = pipe_with(@"mixed", c);
	if (!p) { failed++; return; }
	struct { __fp16 a; uint16_t b; uint32_t pad[3]; float c[4]; uint8_t d[4]; uint32_t pad2[3]; } m = { 0.5, 300, { 0 }, { 1, 2, 4, 8 }, { 10, 20, 30, 40 }, { 0 } };
	enum { N = 1000 };
	id<MTLBuffer> in = buf(N * 2 + 70), out = buf(N * 4 + 260), cb = buf(sizeof(m) + 272);
	uint16_t *i16 = (uint16_t *)((char *)in.contents + 70);
	for (int i = 0; i < N; i++) i16[i] = i * 61;
	memcpy((char *)cb.contents + 272, &m, sizeof(m));
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:cb offset:272 atIndex:0]; [e setBuffer:in offset:70 atIndex:1]; [e setBuffer:out offset:260 atIndex:2];
		[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	});
	long wrong = 0; NSString *first = nil; const float *o = (const float *)((char *)out.contents + 260);
	for (int i = 0; i < N; i++) {
		float want = 2 * 5 * ((uint16_t)(i * 61) * 0.5f + 300 + m.c[i & 3] + m.d[i & 3]);
		if (o[i] != want) BAD(@"%d: %f, not %f", i, o[i], want);
	}
	say(name, wrong, N, first, ms);
}

static void
groupsum(const char *name, NSUInteger per)
{
	id<MTLComputePipelineState> p = pipe_for(@"groupsum");
	if (!p) { failed++; return; }
	enum { G = 9 };
	id<MTLBuffer> out = buf(G * per * 4);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:out offset:0 atIndex:0]; [e setThreadgroupMemoryLength:per * 4 atIndex:0];
		[e dispatchThreadgroups:MTLSizeMake(G, 1, 1) threadsPerThreadgroup:MTLSizeMake(per, 1, 1)];
	});
	long wrong = 0; NSString *first = nil; const uint32_t *o = out.contents;
	for (NSUInteger i = 0; i < G * per; i++) {
		uint32_t want = (uint32_t)(per * (per - 1) / 2 * 4 + per * (i / per));
		if (o[i] != want) BAD(@"%lu: %u, not %u", i, o[i], want);
	}
	say(name, wrong, G * per, first, ms);
}

static void
count(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"count");
	if (!p) { failed++; return; }
	id<MTLBuffer> c = buf(28), m = buf(4);
	memset(c.contents, 0, 28); *(int *)m.contents = -5;
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:c offset:0 atIndex:0]; [e setBuffer:m offset:0 atIndex:1];
		[e dispatchThreads:MTLSizeMake(10000, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
	});
	long wrong = 0; NSString *first = nil; int max = 0;
	for (int i = 0; i < 10000; i++) max = MAX(max, i * 37 % 1001);
	for (int i = 0; i < 7; i++) { uint32_t v = ((uint32_t *)c.contents)[i], want = 10000 / 7 + (i < 10000 % 7); if (v != want) BAD(@"counter %d: %u, not %u", i, v, want); }
	if (*(int *)m.contents != max) BAD(@"max %d, not %d", *(int *)m.contents, max);
	say(name, wrong, 8, first, ms);
}

static float encode_srgb(float v) { return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f; }

static void
paint(const char *name, MTLPixelFormat f, MTLPixelFormat view)
{
	id<MTLComputePipelineState> p = pipe_for(@"paint");
	if (!p) { failed++; return; }
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:32 height:32 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView; d.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [dev newTextureWithDescriptor:d], w = view == f ? t : [t newTextureViewWithPixelFormat:view];
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:w atIndex:2]; [e dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	});
	uint8_t px[32 * 32 * 4];
	[t getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
	const bool s = view == MTLPixelFormatBGRA8Unorm_sRGB || view == MTLPixelFormatRGBA8Unorm_sRGB, bgra = view == MTLPixelFormatBGRA8Unorm_sRGB || view == MTLPixelFormatBGRA8Unorm;
	long wrong = 0; NSString *first = nil;
	for (int i = 0; i < 1024; i++) {
		float c[4] = { (i % 32) / 31.0f, (i / 32) / 31.0f, 0.25f, 0.5f };
		for (int k = 0; k < 4; k++) {
			int want = (int)lroundf(255 * (s && k < 3 ? encode_srgb(c[k]) : c[k])), got = px[i * 4 + (bgra && k < 3 ? 2 - k : k)];
			if (abs(want - got) > 1) { BAD(@"pixel %d %d channel %d: %d, not %d", i % 32, i / 32, k, got, want); break; }
		}
	}
	say(name, wrong, 1024, first, ms);
}

static void
paint_slices(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"paint_slice");
	if (!p) { failed++; return; }
	MTLTextureDescriptor *d = [MTLTextureDescriptor new];
	d.textureType = MTLTextureType2DArray; d.pixelFormat = MTLPixelFormatRGBA8Unorm; d.width = d.height = 64; d.arrayLength = 5; d.mipmapLevelCount = 2;
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView; d.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [dev newTextureWithDescriptor:d];
	uint8_t zero[64 * 64 * 4] = { 0 };
	for (int l = 0; l < 2; l++) for (int s = 0; s < 5; s++) [t replaceRegion:MTLRegionMake2D(0, 0, 64 >> l, 64 >> l) mipmapLevel:l slice:s withBytes:zero bytesPerRow:256 >> l bytesPerImage:0];
	id<MTLTexture> v = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(1, 1) slices:NSMakeRange(2, 2)];
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:v atIndex:0]; [e dispatchThreads:MTLSizeMake(32, 32, 2) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	});
	long wrong = 0; NSString *first = nil;
	for (int s = 0; s < 5; s++) {
		uint8_t px[32 * 32 * 4];
		[t getBytes:px bytesPerRow:128 bytesPerImage:4096 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:1 slice:s];
		for (int i = 0; i < 1024; i++) {
			bool in = s == 2 || s == 3; float c[4] = { (s - 1) / 10.0f, (i % 32) / 31.0f, (i / 32) / 31.0f, 1 };
			for (int k = 0; k < 4; k++) { int want = in ? (int)lroundf(255 * c[k]) : 0; if (abs(want - px[i * 4 + k]) > 1) { BAD(@"slice %d pixel %d %d channel %d: %d, not %d", s, i % 32, i / 32, k, px[i * 4 + k], want); break; } }
		}
	}
	say(name, wrong, 5 * 1024, first, ms);
}

static void
look(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"look");
	if (!p) { failed++; return; }
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
	d.pixelFormat = MTLPixelFormatRGBA16Float; d.usage = MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeShared;
	id<MTLTexture> t = [dev newTextureWithDescriptor:d];
	static __fp16 px[32 * 32 * 4];
	for (int i = 0; i < 1024; i++) { px[i * 4] = i % 32; px[i * 4 + 1] = i / 32; px[i * 4 + 2] = (i % 32) * (i / 32); px[i * 4 + 3] = 1; }
	[t replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32 * 8];
	id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
	id<MTLBuffer> out = buf(256 * 48);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:t atIndex:1]; [e setSamplerState:s atIndex:2]; [e setBuffer:out offset:0 atIndex:4];
		[e dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 4, 1)];
	});
	long wrong = 0; NSString *first = nil; const float *o = out.contents;
	for (int i = 0; i < 256; i++) {
		int x = i % 16, y = i / 16; const float *a = o + i * 12;
		/* the first may take either texel at a tie; the second is the mean of four */
		if (fabsf(a[0] - (2 * x + 0.5f)) > 0.51f || fabsf(a[1] - (2 * y + 0.5f)) > 0.51f || a[3] != 1) BAD(@"sample %d %d: %f %f", x, y, a[0], a[1]);
		else if (fabsf(a[4] - (2 * x + 0.5f)) > 0.02f || fabsf(a[5] - (2 * y + 0.5f)) > 0.02f) BAD(@"pixel sample %d %d: %f %f", x, y, a[4], a[5]);
		else if (a[8] != x || a[9] != y || a[10] != x * y) BAD(@"read %d %d: %f %f %f", x, y, a[8], a[9], a[10]);
	}
	say(name, wrong, 256, first, ms);
}

static void
chain(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"step_up"), q = pipe_for(@"step_tex");
	if (!p || !q) { failed++; return; }
	enum { N = 4096, D = 40 };
	id<MTLBuffer> b = buf(N * 4); memset(b.contents, 0, N * 4);
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:64 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; d.storageMode = MTLStorageModeShared;
	id<MTLTexture> t[2] = { [dev newTextureWithDescriptor:d], [dev newTextureWithDescriptor:d] };
	static float px[64 * 64 * 4];
	for (int i = 0; i < 4096; i++) for (int k = 0; k < 4; k++) px[i * 4 + k] = i / 64;
	[t[0] replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:1024];
	id<MTLTexture> t0 = t[0], t1 = t[1];
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		for (int i = 0; i < D; i++) {
			[e setComputePipelineState:p]; [e setBuffer:b offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
			[e setComputePipelineState:q]; [e setTexture:i & 1 ? t1 : t0 atIndex:0]; [e setTexture:i & 1 ? t0 : t1 atIndex:1];
			[e dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
		}
	});
	[t[0] getBytes:px bytesPerRow:1024 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
	long wrong = 0; NSString *first = nil;
	for (uint32_t i = 0; i < N; i++) { uint32_t v = 0; for (int k = 0; k < D; k++) v = v * 3 + i; if (((uint32_t *)b.contents)[i] != v) BAD(@"buffer %u: %u, not %u", i, ((uint32_t *)b.contents)[i], v); }
	for (int i = 0; i < 4096; i++) { float want = (i / 64 + D) % 64 + D * 0.0078125f; if (fabsf(px[i * 4] - want) > 0.001f) BAD(@"texture %d %d: %f, not %f", i % 64, i / 64, px[i * 4], want); }
	say(name, wrong, 2 * N, first, ms);
}

static void
simd_lanes(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"simd_lanes");
	if (!p) { failed++; return; }
	typedef struct { uint32_t width, lane, sum, before; } S;
	id<MTLBuffer> out = buf(256 * sizeof(S));
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:out offset:0 atIndex:0]; [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
	});
	const NSUInteger w = p.threadExecutionWidth; long wrong = 0; NSString *first = nil; const S *o = out.contents;
	for (int i = 0; i < 256; i++) if (o[i].width != w || o[i].lane != i % w || o[i].sum != w || o[i].before != i % w) BAD(@"%d: width %u lane %u sum %u before %u (threadExecutionWidth %lu)", i, o[i].width, o[i].lane, o[i].sum, o[i].before, w);
	say(name, wrong, 256, first, ms);
}

static void
table(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"table");
	if (!p) { failed++; return; }
	enum { N = 2000 };
	id<MTLBuffer> in = buf(N * 4), out = buf(N * 4); uint32_t *a = in.contents, *o = out.contents;
	for (uint32_t i = 0; i < N; i++) a[i] = i * 2654435761u;
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:in offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; [e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(100, 1, 1)];
	});
	long wrong = 0; NSString *first = nil;
	for (uint32_t i = 0; i < N; i++) {
		uint32_t t[16], h = 0; for (uint32_t k = 0; k < 16; k++) t[k] = k * k + i; for (uint32_t k = 0; k < 8; k++) t[a[i] >> (4 * k) & 15] += k; for (int k = 0; k < 16; k++) h = h * 31 + t[k];
		if (o[i] != h) BAD(@"%u: %u, not %u", i, o[i], h);
	}
	say(name, wrong, N, first, ms);
}

static id<MTLTexture>
half_texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, NSUInteger layers)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
	if (layers) { d.textureType = MTLTextureType2DArray; d.arrayLength = layers; }
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; d.storageMode = MTLStorageModeShared;
	return [dev newTextureWithDescriptor:d];
}

/* 100 x 70 pixels: whole groups, and smaller ones at both edges */
enum { IW = 100, IH = 70 };

static void
ib_whole(const char *name, NSUInteger per)
{
	id<MTLComputePipelineState> p = pipe_for(@"ib_whole");
	if (!p) { failed++; return; }
	id<MTLTexture> t = half_texture(MTLPixelFormatRGBA16Float, IW, IH, 0);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:t atIndex:1]; [e dispatchThreads:MTLSizeMake(IW, IH, 1) threadsPerThreadgroup:MTLSizeMake(per, per, 1)];
	});
	static __fp16 px[IW * IH * 4]; long wrong = 0; NSString *first = nil;
	[t getBytes:px bytesPerRow:IW * 8 fromRegion:MTLRegionMake2D(0, 0, IW, IH) mipmapLevel:0];
	for (int i = 0; i < IW * IH; i++) {
		int x = i % IW, y = i / IW; const __fp16 *a = px + i * 4;
		if (a[0] != x || a[1] != y || a[2] != (x ^ y) || a[3] != 1) BAD(@"pixel %d %d: %f %f %f %f", x, y, a[0], a[1], a[2], a[3]);
	}
	say(name, wrong, IW * IH, first, ms);
}

static void
ib_yuv(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"ib_yuv");
	if (!p) { failed++; return; }
	id<MTLTexture> y = half_texture(MTLPixelFormatR16Float, IW * 2, IH * 2, 0), uv = half_texture(MTLPixelFormatRG16Float, IW, IH, 0);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:y atIndex:0]; [e setTexture:uv atIndex:1]; [e setImageblockWidth:32 height:32];
		[e dispatchThreads:MTLSizeMake(IW, IH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
	});
	static __fp16 a[IW * IH * 4], b[IW * IH * 2]; long wrong = 0; NSString *first = nil;
	[y getBytes:a bytesPerRow:IW * 4 fromRegion:MTLRegionMake2D(0, 0, IW * 2, IH * 2) mipmapLevel:0];
	[uv getBytes:b bytesPerRow:IW * 4 fromRegion:MTLRegionMake2D(0, 0, IW, IH) mipmapLevel:0];
	for (int i = 0; i < IW * IH * 4; i++) { int X = i % (IW * 2), Y = i / (IW * 2); if (a[i] != X * 3 + Y) BAD(@"y %d %d: %f, not %d", X, Y, a[i], X * 3 + Y); }
	for (int i = 0; i < IW * IH; i++) { int X = i % IW, Y = i / IW; if (b[i * 2] != X + 0.5f || b[i * 2 + 1] != Y + 0.25f) BAD(@"uv %d %d: %f %f", X, Y, b[i * 2], b[i * 2 + 1]); }
	say(name, wrong, IW * IH * 5, first, ms);
}

static void
ib_layers(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"ib_layers");
	if (!p) { failed++; return; }
	enum { L = 5 };
	id<MTLTexture> t = half_texture(MTLPixelFormatRGBA16Float, IW, IH, L);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setTexture:t atIndex:0]; [e dispatchThreads:MTLSizeMake(IW, IH, 1) threadsPerThreadgroup:MTLSizeMake(32, 32, 1)];
	});
	static __fp16 px[IW * IH * 4]; long wrong = 0; NSString *first = nil;
	for (int l = 0; l < L; l++) {
		[t getBytes:px bytesPerRow:IW * 8 bytesPerImage:IW * IH * 8 fromRegion:MTLRegionMake2D(0, 0, IW, IH) mipmapLevel:0 slice:l];
		for (int i = 0; i < IW * IH; i++) {
			int x = i % IW, y = i / IW; const __fp16 *a = px + i * 4;
			if (a[0] != x || a[1] != y + l || a[2] != x * 2 + l || a[3] != 1) BAD(@"layer %d pixel %d %d: %f %f %f %f", l, x, y, a[0], a[1], a[2], a[3]);
		}
	}
	say(name, wrong, L * IW * IH, first, ms);
}

static void
pick(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"pick");
	if (!p) { failed++; return; }
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:16 height:16 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; d.storageMode = MTLStorageModeShared;
	NSMutableArray<id<MTLTexture>> *t = [NSMutableArray new];	/* 0-4 the array, 5 the other (value 1000 * n + pixel), 6-8 written */
	static float px[256 * 4];
	for (int n = 0; n < 9; n++) {
		id<MTLTexture> x = [dev newTextureWithDescriptor:d];
		for (int i = 0; i < 1024; i++) px[i] = n < 6 ? n * 1000 + i / 4 : 0;
		[x replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:256];
		[t addObject:x];
	}
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
	sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
	id<MTLSamplerState> edge = [dev newSamplerStateWithDescriptor:sd];
	sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
	id<MTLSamplerState> wrap = [dev newSamplerStateWithDescriptor:sd];
	id<MTLBuffer> which = buf(256 * 4), out = buf(256 * 16);
	uint32_t *w = which.contents; const float *o = out.contents;
	for (uint32_t i = 0; i < 256; i++) w[i] = (i * 2654435761u) >> 20;
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p];
		for (int n = 0; n < 5; n++) [e setTexture:t[n] atIndex:n];
		[e setTexture:t[5] atIndex:7];
		for (int n = 0; n < 3; n++) [e setTexture:t[6 + n] atIndex:9 + n];
		[e setSamplerState:edge atIndex:0]; [e setSamplerState:wrap atIndex:3]; [e setBuffer:which offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1];
		[e dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
	});
	long wrong = 0; NSString *first = nil;
	for (int i = 0; i < 256; i++) {
		int n = w[i] % 5, sum = 0; for (int k = 0; k <= n; k++) sum += k * 1000 + i;
		int smp = (w[i] & 1 ? 5 : 2) * 1000 + (w[i] & 2 ? 255 : i);
		const float *a = o + i * 4;
		if (a[0] != n * 1000 + i || a[1] != smp || a[2] != sum || a[3] != 16) BAD(@"%d (%u): %f %f %f %f, not %d %d %d 16", i, w[i], a[0], a[1], a[2], a[3], n * 1000 + i, smp, sum);
	}
	for (int n = 0; n < 3; n++) {
		[t[6 + n] getBytes:px bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
		for (int i = 0; i < 256; i++) { float want = w[i] % 3 == n ? n + 1 : 0; if (px[i * 4] != want) BAD(@"written texture %d pixel %d: %f, not %f", n, i, px[i * 4], want); }
	}
	say(name, wrong, 4 * 256, first, ms);
}

/* three dispatches that differ in their last two textures alone: each has to see its own */
static void
many(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"many");
	if (!p) { failed++; return; }
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:8 height:8 mipmapped:NO];
	d.usage = MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeShared;
	NSMutableArray<id<MTLTexture>> *t = [NSMutableArray new];	/* number n holds n + 100 * pixel */
	static float px[64 * 4];
	for (int n = 0; n < 22; n++) {
		id<MTLTexture> x = [dev newTextureWithDescriptor:d];
		for (int i = 0; i < 256; i++) px[i] = n + 100 * (i / 4);
		[x replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:128];
		[t addObject:x];
	}
	enum { D = 3 };
	id<MTLBuffer> out = buf(D * 64 * 16);
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p];
		for (int n = 0; n < 16; n++) [e setTexture:t[n] atIndex:n];
		for (int k = 0; k < D; k++) {
			[e setTexture:t[16 + 2 * k] atIndex:16]; [e setTexture:t[17 + 2 * k] atIndex:17]; [e setBuffer:out offset:k * 64 * 16 atIndex:0];
			[e dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
		}
	});
	long wrong = 0; NSString *first = nil; const float *o = out.contents;
	for (int k = 0; k < D; k++) for (int i = 0; i < 64; i++) {
		const float *a = o + (k * 64 + i) * 4, w0 = 120 + 1600 * i, w1 = (16 + 2 * k + 100 * i) + (17 + 2 * k + 100 * i) * 16, w2 = 1 + 100 * i;
		if (a[0] != w0 || a[1] != w1 || a[2] != w2) BAD(@"dispatch %d pixel %d: %f %f %f, not %f %f %f", k, i, a[0], a[1], a[2], w0, w1, w2);
	}
	say(name, wrong, D * 64, first, ms);
}

static void
pack10(const char *name)
{
	id<MTLComputePipelineState> p = pipe_for(@"pack10");
	if (!p) { failed++; return; }
	enum { N = 1024 };
	id<MTLBuffer> in = buf(N * 16), out = buf(N * 4), back = buf(N * 16);
	float *a = in.contents; const uint32_t *o = out.contents; const float *r = back.contents;
	for (int i = 0; i < N; i++) { a[i * 4] = i / 1023.0f; a[i * 4 + 1] = (1023 - i) / 1023.0f; a[i * 4 + 2] = i / 500.0f - 0.5f; a[i * 4 + 3] = (i & 3) / 3.0f; }
	double ms = run(^(id<MTLComputeCommandEncoder> e) {
		[e setComputePipelineState:p]; [e setBuffer:in offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1]; [e setBuffer:back offset:0 atIndex:2];
		[e dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
	});
	long wrong = 0; NSString *first = nil;
	for (int i = 0; i < N; i++) {
		int b = (int)lroundf(1023 * MIN(MAX(a[i * 4 + 2], 0), 1)), gb = o[i] >> 20 & 1023;
		if ((o[i] & 1023) != i || (o[i] >> 10 & 1023) != 1023 - i || abs(gb - b) > 1 || o[i] >> 30 != (i & 3) ||
		    fabsf(r[i * 4] - a[i * 4]) > 1e-4f || fabsf(r[i * 4 + 1] - a[i * 4 + 1]) > 1e-4f || fabsf(r[i * 4 + 3] - a[i * 4 + 3]) > 1e-4f) BAD(@"%d: %08x, back %f %f %f %f", i, o[i], r[i * 4], r[i * 4 + 1], r[i * 4 + 2], r[i * 4 + 3]);
	}
	say(name, wrong, N, first, ms);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) return 2;
		setvbuf(stdout, NULL, _IOLBF, 0);
		dev = MTLCreateSystemDefaultDevice(); queue = [dev newCommandQueue];
		NSError *e = nil;
		lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/cstest.metallib", argv[1]]] error:&e];
		if (!lib) { printf("no library: %s\n", e.description.UTF8String ?: "no device"); return 1; }
		const char *only = argc > 2 ? argv[2] : "";
#define T(n, ...) do { if (strstr(n, only)) @autoreleasepool { __VA_ARGS__; } } while (0)
		T("ids-groups", ids("ids-groups", MTLSizeMake(5, 3, 2), MTLSizeMake(8, 4, 2), false));
		T("ids-uneven", ids("ids-uneven", MTLSizeMake(37, 21, 3), MTLSizeMake(8, 4, 2), true));
		T("ids-small", ids("ids-small", MTLSizeMake(5, 1, 1), MTLSizeMake(64, 1, 1), true));
		T("ids-big", ids("ids-big", MTLSizeMake(100, 70, 1), MTLSizeMake(32, 32, 1), true));
		T("mixed", mixed("mixed"));
		T("groupsum-64", groupsum("groupsum-64", 64));
		T("groupsum-100", groupsum("groupsum-100", 100));
		T("groupsum-256", groupsum("groupsum-256", 256));
		T("count", count("count"));
		T("paint-rgba", paint("paint-rgba", MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm));
		T("paint-bgra", paint("paint-bgra", MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm));
		T("paint-srgb", paint("paint-srgb", MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatRGBA8Unorm_sRGB));
		T("paint-srgb-view", paint("paint-srgb-view", MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB));
		T("paint-slices", paint_slices("paint-slices"));
		T("look", look("look"));
		T("chain", chain("chain"));
		T("simd", simd_lanes("simd"));
		T("table", table("table"));
		T("imageblock-32", ib_whole("imageblock-32", 32));
		T("imageblock-8", ib_whole("imageblock-8", 8));
		T("imageblock-yuv", ib_yuv("imageblock-yuv"));
		T("imageblock-layers", ib_layers("imageblock-layers"));
		T("pack10", pack10("pack10"));
		T("pick", pick("pick"));
		T("many", many("many"));
		printf("compute: %s\n", failed ? "SOMETHING IS WRONG (above)" : "all right");
		return failed != 0;
	}
}
