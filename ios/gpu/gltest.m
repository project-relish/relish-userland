/*
 * gltest: small OpenGL ES drawings, each into a 64x64 framebuffer, for iOS's own OpenGL ES (GL on Metal).
 *
 *   gltest -r DIR    reference: draw all, write DIR/NAME.rgba, and everything Apple's renderer hands to Metal: shaders (NN-vertex.glir,
 *                    their inputs NN-vertex.in), and DIR/log.txt with pipeline and pass descriptors, bindings and draws
 *   gltest -c DIR    compare: draw all, compare with DIR/NAME.rgba; one line each, NAME.got.rgba for what differs (re-runnable);
 *                    some are drawn once more into an IOSurface stored bottom up, as a window's buffer is (NAME/window)
 *   gltest ... NAME  only the drawings whose name contains NAME
 *
 * Built three ways (scripts/ios/gl-reference.sh, relish-userland/ios/build.sh): for the phone; for the Mac as Catalyst, where
 * iPhone apps' OpenGLES runs on Apple's GPU driver (the reference); -DDESKTOP for the Mac's own OpenGL, if that is not there.
 * Everything drawn is made here; the output is Apple's compiler's and stays in the gitignored research/. Project Relish, MIT.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifndef DESKTOP
#import <IOSurface/IOSurfaceRef.h>
#endif
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define N 64
#define SAY(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

/* ---- OpenGL ES, looked up at run time: no SDK has it for all three builds ---------------------------------------- */
typedef unsigned int GLenum, GLuint; typedef int GLint, GLsizei; typedef float GLfloat; typedef unsigned char GLubyte, GLboolean;
typedef char GLchar; typedef long GLintptr, GLsizeiptr; typedef unsigned int GLbitfield; typedef unsigned short GLushort;
#define FUNCS(F) \
 F(GLenum, glGetError, (void)) F(const GLubyte *, glGetString, (GLenum)) F(void, glEnable, (GLenum)) F(void, glDisable, (GLenum)) \
 F(void, glClear, (GLbitfield)) F(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) F(void, glViewport, (GLint, GLint, GLsizei, GLsizei)) \
 F(void, glScissor, (GLint, GLint, GLsizei, GLsizei)) F(void, glFinish, (void)) F(void, glPixelStorei, (GLenum, GLint)) \
 F(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) F(void, glBlendFunc, (GLenum, GLenum)) \
 F(void, glDepthFunc, (GLenum)) F(void, glCullFace, (GLenum)) F(void, glFrontFace, (GLenum)) F(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
 F(void, glStencilFunc, (GLenum, GLint, GLuint)) F(void, glStencilOp, (GLenum, GLenum, GLenum)) F(void, glLineWidth, (GLfloat)) \
 F(void, glDrawArrays, (GLenum, GLint, GLsizei)) F(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *)) \
 F(void, glGenTextures, (GLsizei, GLuint *)) F(void, glBindTexture, (GLenum, GLuint)) F(void, glTexParameteri, (GLenum, GLenum, GLint)) \
 F(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) F(void, glActiveTexture, (GLenum)) \
 F(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
 F(void, glGenBuffers, (GLsizei, GLuint *)) F(void, glBindBuffer, (GLenum, GLuint)) F(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
#define FUNCS2(F) \
 F(GLuint, glCreateShader, (GLenum)) F(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) F(void, glCompileShader, (GLuint)) \
 F(void, glGetShaderiv, (GLuint, GLenum, GLint *)) F(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) F(GLuint, glCreateProgram, (void)) \
 F(void, glAttachShader, (GLuint, GLuint)) F(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *)) F(void, glLinkProgram, (GLuint)) \
 F(void, glGetProgramiv, (GLuint, GLenum, GLint *)) F(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) F(void, glUseProgram, (GLuint)) \
 F(GLint, glGetUniformLocation, (GLuint, const GLchar *)) F(void, glUniform1i, (GLint, GLint)) F(void, glUniform1f, (GLint, GLfloat)) \
 F(void, glUniform1fv, (GLint, GLsizei, const GLfloat *)) F(void, glUniform2f, (GLint, GLfloat, GLfloat)) \
 F(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) F(void, glUniform4fv, (GLint, GLsizei, const GLfloat *)) \
 F(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *)) F(void, glUniformMatrix3fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
 F(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) F(void, glEnableVertexAttribArray, (GLuint)) \
 F(void, glDisableVertexAttribArray, (GLuint)) F(void, glVertexAttrib4f, (GLuint, GLfloat, GLfloat, GLfloat, GLfloat)) \
 F(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))
#define FUNCS3(F) \
 F(GLuint, glGetUniformBlockIndex, (GLuint, const GLchar *)) F(void, glUniformBlockBinding, (GLuint, GLuint, GLuint)) \
 F(void, glBindBufferBase, (GLenum, GLuint, GLuint)) F(void, glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei)) \
 F(void, glVertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *)) F(void, glVertexAttribDivisor, (GLuint, GLuint)) \
 F(void, glDrawBuffers, (GLsizei, const GLenum *)) F(void, glReadBuffer, (GLenum)) \
 F(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
 F(void, glRenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))
/* in ES 1 these are OES names */
#define FUNCSF(F) \
 F(void, glGenFramebuffers, (GLsizei, GLuint *)) F(void, glBindFramebuffer, (GLenum, GLuint)) F(void, glGenRenderbuffers, (GLsizei, GLuint *)) \
 F(void, glBindRenderbuffer, (GLenum, GLuint)) F(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
 F(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) F(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
 F(GLenum, glCheckFramebufferStatus, (GLenum)) F(void, glGenerateMipmap, (GLenum))
#define FUNCS1(F) \
 F(void, glMatrixMode, (GLenum)) F(void, glLoadIdentity, (void)) F(void, glRotatef, (GLfloat, GLfloat, GLfloat, GLfloat)) F(void, glScalef, (GLfloat, GLfloat, GLfloat)) \
 F(void, glEnableClientState, (GLenum)) F(void, glVertexPointer, (GLint, GLenum, GLsizei, const void *)) F(void, glColorPointer, (GLint, GLenum, GLsizei, const void *)) \
 F(void, glTexCoordPointer, (GLint, GLenum, GLsizei, const void *)) F(void, glNormalPointer, (GLenum, GLsizei, const void *)) F(void, glColor4f, (GLfloat, GLfloat, GLfloat, GLfloat)) \
 F(void, glTexEnvf, (GLenum, GLenum, GLfloat)) F(void, glAlphaFunc, (GLenum, GLfloat)) F(void, glLightfv, (GLenum, GLenum, const GLfloat *)) \
 F(void, glMaterialfv, (GLenum, GLenum, const GLfloat *)) F(void, glFogf, (GLenum, GLfloat)) F(void, glFogfv, (GLenum, const GLfloat *))
#define DECL(r, n, a) static r (*n) a;
FUNCS(DECL) FUNCS2(DECL) FUNCS3(DECL) FUNCSF(DECL) FUNCS1(DECL)

enum {
	TRIANGLES = 4, STRIP = 5, FAN = 6, POINTS = 0, LINE_STRIP = 3, F32 = 0x1406, U8 = 0x1401, U16 = 0x1403, I32 = 0x1404, TEX2D = 0x0DE1, TEXCUBE = 0x8513,
	ALPHA = 0x1906, RGB = 0x1907, RGBA = 0x1908, LUM = 0x1909, LUMA = 0x190A, NEAREST = 0x2600, LINEAR = 0x2601, LINEAR_MIP_NEAREST = 0x2701,
	LINEAR_MIP_LINEAR = 0x2703, MAG = 0x2800, MIN = 0x2801, WRAPS = 0x2802, WRAPT = 0x2803, REPEAT = 0x2901, CLAMP = 0x812F, BLEND = 0x0BE2,
	SCISSOR = 0x0C11, DEPTH = 0x0B71, STENCIL = 0x0B90, CULL = 0x0B44, ONE = 1, SRC_ALPHA = 0x0302, ONE_MINUS_SRC_ALPHA = 0x0303,
	FB = 0x8D40, RB = 0x8D41, COLOR0 = 0x8CE0, DEPTH_AT = 0x8D00, STENCIL_AT = 0x8D20, ARRAYB = 0x8892, ELEMB = 0x8893, UBO = 0x8A11, STATICD = 0x88E4,
};

static NSString *dir;
static BOOL capture;
static int api;			/* of the context now current */
static GLuint fbo;
static FILE *logf_;

static void note(NSString *f, ...)
{
	if (!logf_) return;
	va_list a; va_start(a, f);
	NSString *s = [[NSString alloc] initWithFormat:f arguments:a];
	va_end(a);
	fprintf(logf_, "%s\n", s.UTF8String);
	fflush(logf_);
}

/* ---- what Apple's renderer hands to Metal (reference runs only) --------------------------------------------------- */
static int shaders;

static void save(NSString *name, id data)
{
	if (!data) return;
	const void *p = NULL; size_t n = 0;
	dispatch_data_t m = dispatch_data_create_map(data, &p, &n);
	[[NSData dataWithBytes:p length:n] writeToFile:[dir stringByAppendingPathComponent:name] atomically:NO];
	(void)m;
}
/* data: not an object, but a u32 length and that many bytes (Metal's _newFunctionWithGLIR); saved without the length */
static void got_shader(const void *data, id inputs, long type, id made)
{
	uint32_t n = data ? *(const uint32_t *)data : 0;
	NSString *name = [NSString stringWithFormat:@"%02d-%s", ++shaders, type == 1 ? "vertex" : type == 2 ? "fragment" : "other"];
	[[NSData dataWithBytes:(const char *)data + 4 length:n] writeToFile:[dir stringByAppendingPathComponent:[name stringByAppendingString:@".glir"]] atomically:NO];
	save([name stringByAppendingString:@".in"], inputs);
	note(@"shader %@: %u bytes, inputs %lu bytes, type %ld -> %@ name %@", name, n, inputs ? (unsigned long)dispatch_data_get_size(inputs) : 0,
	    type, [made class], [(id<MTLFunction>)made name]);
}
static Method own(Class c, SEL s)	/* the class's method, made its own if inherited, so that only this class changes */
{
	Method m = class_getInstanceMethod(c, s);
	if (m && class_addMethod(c, s, method_getImplementation(m), method_getTypeEncoding(m))) m = class_getInstanceMethod(c, s);
	return m;
}
#define HOOK(cls, selname, ret, params, ...) do { \
	SEL cmd = sel_registerName(selname); Method m = own(cls, cmd); \
	if (m) { ret (*old) params = (ret (*) params)method_getImplementation(m); method_setImplementation(m, imp_implementationWithBlock(__VA_ARGS__)); (void)old; } \
	else note(@"no %s in %@", selname, cls); } while (0)

static void hook(id<MTLDevice> dev)
{
	Class d = [(id)dev class];
	HOOK(d, "newFunctionWithGLESIR:inputsDescription:functionType:", id, (id, SEL, const void *, id, long),
	    ^id(id me, const void *data, id in, long t) { id f = old(me, cmd, data, in, t); got_shader(data, in, t, f); return f; });
	HOOK(d, "newRenderPipelineStateWithDescriptor:options:reflection:error:", id, (id, SEL, id, unsigned long, __autoreleasing id *, NSError *__autoreleasing *),
	    ^id(id me, MTLRenderPipelineDescriptor *p, unsigned long o, __autoreleasing id *r, NSError *__autoreleasing *e) {
		note(@"pipeline options %lu vertex %@ fragment %@: %@", o, p.vertexFunction.name, p.fragmentFunction.name, [p debugDescription]);
		for (NSString *k in @[ @"alphaTestEnabled", @"alphaTestFunction", @"clipDistanceEnableMask", @"logicOperationEnabled", @"logicOperation", @"openGLModeEnabled",
		    @"pointCoordLowerLeft", @"pointSmoothEnabled", @"sampleCoverage", @"sampleCoverageInvert", @"twoSideEnabled", @"depthStencilWriteDisabled",
		    @"fragmentDepthCompareClampMask", @"vertexDepthCompareClampMask" ]) {
			@try { note(@"  %@ = %@", k, [p valueForKey:k]); } @catch (NSException *x) { }
		}
		id s = old(me, cmd, p, o, r, e);
		if (r && *r) note(@"  reflection %@", [*r debugDescription]);
		if (!s && e) note(@"  FAILED %@", *e);
		return s; });
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [q commandBuffer];
	HOOK([(id)cb class], "renderCommandEncoderWithDescriptor:", id, (id, SEL, id), ^id(id me, MTLRenderPassDescriptor *p) {
		note(@"pass %@", [p debugDescription]);
		for (NSString *k in @[ @"openGLModeEnabled", @"ditherEnabled", @"fineGrainedBackgroundVisibilityEnabled" ])
			@try { note(@"  %@ = %@", k, [p valueForKey:k]); } @catch (NSException *x) { }
		@try { note(@"  color 0 yInvert = %@, resolve %@", [p.colorAttachments[0] valueForKey:@"yInvert"], p.colorAttachments[0].resolveTexture); } @catch (NSException *x) { }
		return old(me, cmd, p); });
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget;
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	rp.colorAttachments[0].texture = [dev newTextureWithDescriptor:td];
	id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
	Class ec = [(id)en class];
	[en endEncoding]; [cb commit];
	HOOK(ec, "setVertexBytes:length:atIndex:", void, (id, SEL, const void *, unsigned long, unsigned long), ^(id me, const void *b, unsigned long n, unsigned long i) {
		note(@"  vertex bytes [%lu] %lu: %@", i, n, [NSData dataWithBytes:b length:n < 160 ? n : 160]); old(me, cmd, b, n, i); });
	HOOK(ec, "setFragmentBytes:length:atIndex:", void, (id, SEL, const void *, unsigned long, unsigned long), ^(id me, const void *b, unsigned long n, unsigned long i) {
		note(@"  fragment bytes [%lu] %lu: %@", i, n, [NSData dataWithBytes:b length:n < 160 ? n : 160]); old(me, cmd, b, n, i); });
	HOOK(ec, "setVertexBuffer:offset:atIndex:", void, (id, SEL, id, unsigned long, unsigned long), ^(id me, id b, unsigned long o, unsigned long i) {
		note(@"  vertex buffer [%lu] +%lu of %lu", i, o, (unsigned long)[b length]); old(me, cmd, b, o, i); });
	HOOK(ec, "setFragmentBuffer:offset:atIndex:", void, (id, SEL, id, unsigned long, unsigned long), ^(id me, id b, unsigned long o, unsigned long i) {
		note(@"  fragment buffer [%lu] +%lu of %lu", i, o, (unsigned long)[b length]); old(me, cmd, b, o, i); });
	HOOK(ec, "setFragmentTexture:atIndex:", void, (id, SEL, id, unsigned long), ^(id me, id t, unsigned long i) {
		note(@"  fragment texture [%lu] %@", i, [t debugDescription]); old(me, cmd, t, i); });
	HOOK(ec, "setFragmentSamplerState:atIndex:", void, (id, SEL, id, unsigned long), ^(id me, id t, unsigned long i) {
		note(@"  fragment sampler [%lu] %@", i, [t debugDescription]); old(me, cmd, t, i); });
	HOOK(ec, "drawPrimitives:vertexStart:vertexCount:", void, (id, SEL, unsigned long, unsigned long, unsigned long),
	    ^(id me, unsigned long t, unsigned long s, unsigned long n) { note(@"  draw type %lu start %lu count %lu", t, s, n); old(me, cmd, t, s, n); });
	HOOK(ec, "drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", void, (id, SEL, unsigned long, unsigned long, unsigned long, id, unsigned long),
	    ^(id me, unsigned long t, unsigned long n, unsigned long k, id b, unsigned long o) { note(@"  draw indexed type %lu count %lu index %lu +%lu", t, n, k, o); old(me, cmd, t, n, k, b, o); });
	HOOK(ec, "setProvokingVertexMode:", void, (id, SEL, unsigned long), ^(id me, unsigned long v) { note(@"  provoking vertex %lu", v); old(me, cmd, v); });
	HOOK(ec, "setPrimitiveRestartEnabled:", void, (id, SEL, BOOL), ^(id me, BOOL v) { note(@"  primitive restart %d", v); old(me, cmd, v); });
	HOOK(ec, "setFrontFacingWinding:", void, (id, SEL, unsigned long), ^(id me, unsigned long v) { note(@"  front facing %lu", v); old(me, cmd, v); });
	HOOK(ec, "setViewport:", void, (id, SEL, MTLViewport), ^(id me, MTLViewport v) {
		note(@"  viewport %g %g %g %g z %g %g", v.originX, v.originY, v.width, v.height, v.znear, v.zfar); old(me, cmd, v); });
}

/* ---- helpers ------------------------------------------------------------------------------------------------------ */
#ifdef DESKTOP
#define ES2 "#version 120\n#define lowp\n#define mediump\n#define highp\n"
#define PREC ""
#else
#define ES2 ""
#define PREC "precision mediump float;\n"
#endif
#define ES3 "#version 300 es\n"

static char failure[400];

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type); GLint ok = 0;
	glShaderSource(s, 1, &src, NULL); glCompileShader(s); glGetShaderiv(s, 0x8B81, &ok);
	if (!ok) glGetShaderInfoLog(s, sizeof(failure), NULL, failure);
	return s;
}
static GLuint program(const char *vs, const char *fs)	/* attributes a0 a1 a2 a3 at 0 1 2 3 */
{
	GLuint p = glCreateProgram(); GLint ok = 0;
	glAttachShader(p, shader(0x8B31, vs)); glAttachShader(p, shader(0x8B30, fs));
	static const char *const names[] = { "a0", "a1", "a2", "a3" };
	for (int i = 0; i < 4; i++) glBindAttribLocation(p, i, names[i]);
	glLinkProgram(p); glGetProgramiv(p, 0x8B82, &ok);
	if (!ok && !failure[0]) glGetProgramInfoLog(p, sizeof(failure), NULL, failure);
	glUseProgram(p);
	return p;
}
#define U(p, n) glGetUniformLocation(p, n)
static void attr(int i, int size, const float *v) { glEnableVertexAttribArray(i); glVertexAttribPointer(i, size, F32, 0, 0, v); }

static GLuint texture(GLenum target, int format, int type, int w, int h, const void *px, int min, int mag, int wrap)
{
	GLuint t; glGenTextures(1, &t); glBindTexture(target, t);
	glTexParameteri(target, MIN, min); glTexParameteri(target, MAG, mag); glTexParameteri(target, WRAPS, wrap); glTexParameteri(target, WRAPT, wrap);
	if (target == TEXCUBE) for (int f = 0; f < 6; f++) glTexImage2D(0x8515 + f, 0, format, w, h, 0, format, type, (const char *)px + f * 4 * w * h);
	else glTexImage2D(target, 0, format, w, h, 0, format, type, px);
	return t;
}
static const GLubyte *checker(void)	/* 8x8 RGBA: no two rows or columns alike, so that a flip shows */
{
	static GLubyte p[8 * 8 * 4];
	for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x++) {
		GLubyte *c = p + 4 * (8 * y + x);
		c[0] = x * 36, c[1] = y * 36, c[2] = (x ^ y) & 1 ? 255 : 0, c[3] = 255 - 16 * (x + y) / 2;
	}
	return p;
}
static const float quad[] = { -.8f, -.8f, .8f, -.8f, -.8f, .8f, .8f, .8f };
static const float uv[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
static const float tri[] = { -.7f, -.7f, .8f, -.5f, -.2f, .9f };

/* ---- the drawings ------------------------------------------------------------------------------------------------- */
static void d_clear(void) { glClearColor(1, .5f, .25f, 1); glClear(0x4000); }

static void d_solid(void)
{
	GLuint p = program(ES2 "attribute vec4 a0; void main() { gl_Position = a0; }", ES2 PREC "uniform vec4 c; void main() { gl_FragColor = c; }");
	glUniform4f(U(p, "c"), .2f, .8f, .4f, 1); attr(0, 2, tri); glDrawArrays(TRIANGLES, 0, 3);
}
static void d_sprite(void)	/* what 2D games draw with */
{
	GLuint p = program(ES2 "attribute vec4 a0; attribute vec4 a1; attribute vec2 a2; uniform mat4 m; varying lowp vec4 c; varying mediump vec2 t;\n"
	    "void main() { gl_Position = m * a0; c = a1; t = a2; }",
	    ES2 PREC "varying lowp vec4 c; varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = c * texture2D(s, t); }");
	static const GLubyte col[] = { 255, 255, 255, 255, 255, 128, 128, 255, 128, 255, 128, 200, 255, 255, 0, 128 };
	static const float m[16] = { .9f, .2f, 0, 0, -.2f, .9f, 0, 0, 0, 0, 1, 0, .05f, 0, 0, 1 };
	texture(TEX2D, RGBA, U8, 8, 8, checker(), LINEAR, LINEAR, CLAMP);
	glUniformMatrix4fv(U(p, "m"), 1, 0, m); glUniform1i(U(p, "s"), 0);
	attr(0, 2, quad); attr(2, 2, uv); glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, U8, 1, 0, col);
	glEnable(BLEND); glBlendFunc(ONE, ONE_MINUS_SRC_ALPHA); glDrawArrays(STRIP, 0, 4);
}
static void d_twotex(void)
{
	GLuint p = program(ES2 "attribute vec4 a0; attribute vec2 a2; varying mediump vec2 t; void main() { gl_Position = a0; t = a2; }",
	    ES2 PREC "varying vec2 t; uniform sampler2D s, r; uniform float w[3]; void main() { vec4 c = texture2D(s, t * 2.0) * w[0];\n"
	    " c += texture2D(r, t, 1.0) * w[1]; c.rgb = mix(c.rgb, vec3(w[2]), step(0.8, t.x)); gl_FragColor = c; }");
	static const float w[] = { .6f, .4f, .3f };
	texture(TEX2D, RGBA, U8, 8, 8, checker(), NEAREST, NEAREST, REPEAT);
	glActiveTexture(0x84C1); texture(TEX2D, RGBA, U8, 8, 8, checker(), LINEAR_MIP_NEAREST, LINEAR, CLAMP); glGenerateMipmap(TEX2D); glActiveTexture(0x84C0);
	glUniform1i(U(p, "s"), 0); glUniform1i(U(p, "r"), 1); glUniform1fv(U(p, "w"), 3, w); attr(0, 2, quad); attr(2, 2, uv); glDrawArrays(STRIP, 0, 4);
}
static void d_fragcoord(void)
{
	program(ES2 "attribute vec4 a0; void main() { gl_Position = a0; }",
	    ES2 PREC "void main() { vec2 q = gl_FragCoord.xy / 64.0; gl_FragColor = vec4(q, mod(floor(gl_FragCoord.y / 8.0), 2.0), gl_FragCoord.z); }");
	attr(0, 2, quad); glDrawArrays(STRIP, 0, 4);
}
static void d_points(void)
{
	program(ES2 "attribute vec4 a0; void main() { gl_Position = a0; gl_PointSize = 16.0 + 8.0 * a0.x; }",
	    ES2 PREC "void main() { gl_FragColor = vec4(gl_PointCoord, 0.5, 1.0); }");
	static const float v[] = { -.5f, -.5f, .5f, .4f, 0, 0 };
#ifdef DESKTOP
	glEnable(0x8642); glEnable(0x8861);
#endif
	attr(0, 2, v); glDrawArrays(POINTS, 0, 3);
}
static void d_facing(void)
{
	program(ES2 "attribute vec4 a0; varying mediump float x; void main() { gl_Position = a0; x = a0.x; }",
	    ES2 PREC "varying float x; void main() { if (fract(x * 5.0) < 0.3) discard; gl_FragColor = gl_FrontFacing ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 0.0, 1.0, 1.0); }");
	static const float v[] = { -.9f, -.8f, -.1f, -.8f, -.5f, .8f, .9f, -.8f, .1f, -.8f, .5f, .8f };
	attr(0, 2, v); glDrawArrays(TRIANGLES, 0, 6);
	glEnable(CULL); glCullFace(0x0405); glViewport(16, 16, 32, 32); glDrawArrays(TRIANGLES, 0, 6);
}
static void d_projcube(void)
{
	GLuint p = program(ES2 "attribute vec4 a0; varying mediump vec3 d; void main() { gl_Position = a0; d = vec3(a0.xy * 1.6, 1.0); }",
	    ES2 PREC "varying vec3 d; uniform samplerCube k; uniform sampler2D s; void main() { gl_FragColor = textureCube(k, d) * 0.5 + texture2DProj(s, vec3(d.xy + 1.0, 2.5)) * 0.5; }");
	static GLubyte f[6 * 4 * 4 * 4];
	for (int i = 0; i < (int)sizeof(f); i++) f[i] = i % 4 == 3 ? 255 : (i / 64 + 1) * 40 * ((i % 4) + 1) + i / 4 * 7;
	texture(TEXCUBE, RGBA, U8, 4, 4, f, NEAREST, NEAREST, CLAMP);
	glActiveTexture(0x84C1); texture(TEX2D, RGBA, U8, 8, 8, checker(), LINEAR, LINEAR, CLAMP); glActiveTexture(0x84C0);
	glUniform1i(U(p, "k"), 0); glUniform1i(U(p, "s"), 1); attr(0, 2, quad); glDrawArrays(STRIP, 0, 4);
}
static void d_skin(void)	/* uniform arrays, indexed */
{
	GLuint p = program(ES2 "attribute vec4 a0; attribute float a1; uniform mat4 b[4]; uniform mat3 n; uniform vec4 pal[4]; varying lowp vec4 c;\n"
	    "void main() { int i = int(a1); vec4 v = vec4(0.0); for (int k = 0; k < 2; k++) v += b[i + k] * a0 * 0.5; gl_Position = v; c = vec4(n * pal[i].rgb, 1.0); }",
	    ES2 PREC "varying lowp vec4 c; void main() { gl_FragColor = c; }");
	float b[64] = { 0 }; static const float idx[] = { 0, 1, 2 }, n[9] = { 0, 1, 0, 1, 0, 0, 0, 0, 1 };
	static const float pal[] = { 1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 1, 1, 1 };
	for (int i = 0; i < 4; i++) b[16 * i] = 1 - .1f * i, b[16 * i + 5] = 1, b[16 * i + 10] = 1, b[16 * i + 15] = 1, b[16 * i + 12] = .05f * i;
	glUniformMatrix4fv(U(p, "b"), 4, 0, b); glUniformMatrix3fv(U(p, "n"), 1, 0, n); glUniform4fv(U(p, "pal"), 4, pal);
	attr(0, 2, tri); attr(1, 1, idx); glDrawArrays(TRIANGLES, 0, 3);
}
static void d_depth(void)
{
	GLuint r; glGenRenderbuffers(1, &r); glBindRenderbuffer(RB, r); glRenderbufferStorage(RB, 0x88F0, N, N);
	glFramebufferRenderbuffer(FB, DEPTH_AT, RB, r); glFramebufferRenderbuffer(FB, STENCIL_AT, RB, r);
	GLuint p = program(ES2 "attribute vec4 a0; uniform float z; void main() { gl_Position = vec4(a0.xy, z + a0.x * 0.5, 1.0); }", ES2 PREC "uniform vec4 c; void main() { gl_FragColor = c; }");
	glClear(0x4500); glEnable(DEPTH); glDepthFunc(0x0203); glEnable(STENCIL); glStencilFunc(0x0207, 1, 255); glStencilOp(0x1E00, 0x1E00, 0x1E01);
	attr(0, 2, tri); glUniform1f(U(p, "z"), 0); glUniform4f(U(p, "c"), 1, 0, 0, 1); glDrawArrays(TRIANGLES, 0, 3);
	attr(0, 2, quad); glUniform1f(U(p, "z"), .1f); glUniform4f(U(p, "c"), 0, 1, 0, 1); glDrawArrays(STRIP, 0, 4);
	glDisable(DEPTH); glStencilFunc(0x0202, 0, 255); glUniform4f(U(p, "c"), 0, 0, 1, 1); glEnable(SCISSOR); glScissor(4, 30, 56, 30); glDrawArrays(FAN, 0, 3);
	static const float all[] = { -1, -1, 1, -1, -1, 1, 1, 1 }; attr(0, 2, all); glDrawArrays(STRIP, 0, 4);
}
static void d_indexed(void)	/* fans, byte indices, lines, buffers with offsets */
{
	GLuint p = program(ES2 "attribute vec4 a0; void main() { gl_Position = a0; }", ES2 PREC "uniform vec4 c; void main() { gl_FragColor = c; }");
	static const float v[] = { 9, 9, -.8f, -.8f, 0, -.9f, .6f, -.6f, .7f, .2f, 0, .3f, -.9f, 0 };
	static const GLubyte i8[] = { 1, 2, 3, 4, 5, 6 }; static const GLushort i16[] = { 7, 6, 5, 4 };
	GLuint b[2]; glGenBuffers(2, b); glBindBuffer(ARRAYB, b[0]); glBufferData(ARRAYB, sizeof(v), v, STATICD); glBindBuffer(ELEMB, b[1]); glBufferData(ELEMB, sizeof(i8), i8, STATICD);
	glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, F32, 0, 0, NULL);
	glUniform4f(U(p, "c"), .9f, .6f, .1f, 1); glDrawElements(FAN, 6, U8, NULL);
	glBindBuffer(ELEMB, 0); glUniform4f(U(p, "c"), .1f, .2f, .9f, 1); (void)i16;
	static const GLushort l[] = { 1, 4, 6, 3 }; glLineWidth(1); glDrawElements(LINE_STRIP, 4, U16, l);
	glVertexAttribPointer(0, 2, F32, 0, 0, (const void *)8); glUniform4f(U(p, "c"), 0, 1, 1, 1); glDrawArrays(TRIANGLES, 2, 3); glBindBuffer(ARRAYB, 0);
}
static void d_formats(void)	/* luminance, alpha and packed textures: Apple's renderer makes them with swizzles */
{
	GLuint p = program(ES2 "attribute vec4 a0; attribute vec2 a2; varying mediump vec2 t; void main() { gl_Position = a0; t = a2; }",
	    ES2 PREC "varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = texture2D(s, t); }");
	static const GLubyte g[16] = { 0, 40, 80, 120, 160, 200, 240, 255, 10, 60, 110, 160, 210, 250, 30, 90 };
	static GLushort q[16]; for (int i = 0; i < 16; i++) q[i] = i * 4369 ^ 0x35a7;
	static const struct { int f, t; } k[] = { { LUM, U8 }, { ALPHA, U8 }, { LUMA, U8 }, { RGB, U8 }, { RGB, 0x8363 }, { RGBA, 0x8033 }, { RGBA, 0x8034 }, { RGBA, U8 } };
	glUniform1i(U(p, "s"), 0); attr(2, 2, uv); glEnable(BLEND); glBlendFuncSeparate(ONE, 0, ONE, ONE); glClearColor(0, 0, 0, 0); glClear(0x4000);
	for (int i = 0; i < 8; i++) {
		float x = -1 + .5f * (i % 4), y = -1 + (float)(i / 4), v[] = { x, y, x + .45f, y, x, y + .9f, x + .45f, y + .9f };
		texture(TEX2D, k[i].f, k[i].t, k[i].f == RGB && k[i].t == U8 ? 2 : i == 7 ? 2 : i == 2 ? 2 : 4, i == 7 || i == 3 ? 2 : 4, k[i].t == U8 ? (const void *)g : q, NEAREST, NEAREST, CLAMP);
		attr(0, 2, v); glDrawArrays(STRIP, 0, 4);
	}
}
static void d_totexture(void)	/* into a texture, then with it: the way up has to agree; and mipmaps of it */
{
	GLuint f, t = texture(TEX2D, RGBA, U8, 32, 32, NULL, LINEAR_MIP_NEAREST, NEAREST, CLAMP);
	glGenFramebuffers(1, &f); glBindFramebuffer(FB, f); glFramebufferTexture2D(FB, COLOR0, TEX2D, t, 0); glViewport(0, 0, 32, 32); glClearColor(.3f, 0, .3f, 1); glClear(0x4000);
	d_solid();
	static const GLubyte px[2 * 2 * 4] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255 };
	glTexSubImage2D(TEX2D, 0, 1, 1, 2, 2, RGBA, U8, px); glGenerateMipmap(TEX2D);
	glBindFramebuffer(FB, fbo); glViewport(0, 0, N, N);
	GLuint p = program(ES2 "attribute vec4 a0; attribute vec2 a2; varying mediump vec2 t; void main() { gl_Position = a0; t = a2; }",
	    ES2 PREC "varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = t.x > 0.7 ? texture2D(s, t, 3.0) : texture2D(s, t); }");
	glUniform1i(U(p, "s"), 0); attr(0, 2, quad); attr(2, 2, uv); glDrawArrays(STRIP, 0, 4);
}
static void d_constattr(void)	/* an attribute with no array; colour mask */
{
	program(ES2 "attribute vec4 a0; attribute vec4 a3; varying lowp vec4 c; void main() { gl_Position = a0; c = a3; }", ES2 PREC "varying lowp vec4 c; void main() { gl_FragColor = c; }");
	glVertexAttrib4f(3, .3f, .9f, .6f, 1); attr(0, 2, quad); glColorMask(1, 0, 1, 1); glDrawArrays(STRIP, 0, 4);
}
static void d3_ubo(void)
{
	GLuint p = program(ES3 "in vec4 a0; in ivec2 a1; layout(std140) uniform B { vec4 off[3]; mat2 r; }; flat out int k; out vec2 q;\n"
	    "void main() { vec2 v = r * a0.xy * 0.3 + off[gl_InstanceID].xy; gl_Position = vec4(v, 0.0, 1.0); k = gl_InstanceID * 2 + a1.x + gl_VertexID / 3; q = a0.xy; }",
	    ES3 "precision highp float; precision highp int; flat in int k; in vec2 q; out vec4 c; uniform highp sampler2D s;\n"
	    "void main() { ivec2 z = textureSize(s, 0); c = vec4(float(k & 3) / 3.0, texelFetch(s, ivec2(abs(q) * vec2(z)) % z, 0).rg, 1.0); }");
	static const float b[] = { -.5f, -.5f, 0, 0, .5f, -.3f, 0, 0, 0, .5f, 0, 0, .9f, .3f, 0, 0, -.3f, .9f, 0, 0 };
	static const int iv[] = { 0, 0, 1, 0, 2, 0, 3, 0 };
	GLuint u; glGenBuffers(1, &u); glBindBuffer(UBO, u); glBufferData(UBO, sizeof(b), b, STATICD); glUniformBlockBinding(p, glGetUniformBlockIndex(p, "B"), 2); glBindBufferBase(UBO, 2, u);
	texture(TEX2D, RGBA, U8, 8, 8, checker(), NEAREST, NEAREST, CLAMP); glUniform1i(U(p, "s"), 0);
	attr(0, 2, quad); glEnableVertexAttribArray(1); glVertexAttribIPointer(1, 2, I32, 0, iv); glDrawArraysInstanced(STRIP, 0, 4, 3);
}
static void d3_mrt(void)
{
	GLuint f, t[2]; glGenFramebuffers(1, &f); glBindFramebuffer(FB, f);
	t[0] = texture(TEX2D, RGBA, U8, N, N, NULL, NEAREST, NEAREST, CLAMP); t[1] = texture(TEX2D, RGBA, U8, N, N, NULL, NEAREST, NEAREST, CLAMP);
	glFramebufferTexture2D(FB, COLOR0, TEX2D, t[0], 0); glFramebufferTexture2D(FB, COLOR0 + 1, TEX2D, t[1], 0);
	static const GLenum bufs[] = { COLOR0, COLOR0 + 1 }; glDrawBuffers(2, bufs); glClearColor(0, 0, 0, 1); glClear(0x4000);
	program(ES3 "in vec4 a0; out vec2 q; void main() { gl_Position = a0; q = a0.xy; }",
	    ES3 "precision highp float; in vec2 q; layout(location=0) out vec4 c; layout(location=1) out vec4 e; void main() { c = vec4(q, 0.0, 1.0); e = vec4(1.0 - abs(q.yx), 1.0, 1.0) * (0.5 + 20.0 * fwidth(q.x)); }");
	attr(0, 2, tri); glDrawArrays(TRIANGLES, 0, 3);
	glBindFramebuffer(0x8CA8, f); glBindFramebuffer(0x8CA9, fbo); glReadBuffer(COLOR0); glBlitFramebuffer(0, 0, 64, 64, 0, 0, 32, 64, 0x4000, NEAREST);
	glReadBuffer(COLOR0 + 1); glBlitFramebuffer(0, 0, 64, 64, 32, 0, 64, 64, 0x4000, NEAREST); glBindFramebuffer(FB, fbo);
}
static void d3_msaa(void)
{
	GLuint f, r; glGenFramebuffers(1, &f); glBindFramebuffer(FB, f); glGenRenderbuffers(1, &r); glBindRenderbuffer(RB, r);
	glRenderbufferStorageMultisample(RB, 4, 0x8058, N, N); glFramebufferRenderbuffer(FB, COLOR0, RB, r); glClearColor(0, 0, .2f, 1); glClear(0x4000); d_solid();
	glBindFramebuffer(0x8CA8, f); glBindFramebuffer(0x8CA9, fbo); glBlitFramebuffer(0, 0, N, N, 0, 0, N, N, 0x4000, NEAREST); glBindFramebuffer(FB, fbo);
}
static void d1_textured(void)
{
	static const GLubyte col[] = { 255, 255, 255, 255, 255, 128, 128, 255, 128, 255, 128, 255, 255, 255, 0, 255 };
	texture(TEX2D, RGBA, U8, 8, 8, checker(), LINEAR, LINEAR, CLAMP); glEnable(TEX2D); glTexEnvf(0x2300, 0x2200, 0x2100);
	glMatrixMode(0x1701); glLoadIdentity(); glScalef(.9f, .9f, 1); glMatrixMode(0x1700); glLoadIdentity(); glRotatef(20, 0, 0, 1);
	glEnableClientState(0x8074); glEnableClientState(0x8076); glEnableClientState(0x8078);
	glVertexPointer(2, F32, 0, quad); glColorPointer(4, U8, 0, col); glTexCoordPointer(2, F32, 0, uv); glEnable(0x0BC0); glAlphaFunc(0x0204, .9f); glDrawArrays(STRIP, 0, 4);
}
static void d1_lit(void)
{
	static const float nrm[] = { -.5f, -.5f, .7f, .5f, -.5f, .7f, -.5f, .5f, .7f, .5f, .5f, .7f }, pos[] = { .5f, .7f, 1, 0 }, red[] = { .9f, .3f, .2f, 1 }, fog[] = { .2f, .3f, .9f, 1 };
	static const float v3[] = { -.8f, -.8f, -.9f, .8f, -.8f, -.2f, -.8f, .8f, -.9f, .8f, .8f, -.2f };
	glMatrixMode(0x1701); glLoadIdentity(); glMatrixMode(0x1700); glLoadIdentity(); glEnable(0x0B50); glEnable(0x4000); glLightfv(0x4000, 0x1203, pos); glMaterialfv(0x0408, 0x1602, red);
	glEnable(0x0B60); glFogf(0x0B65, 0x2601); glFogf(0x0B63, .1f); glFogf(0x0B64, 1); glFogfv(0x0B66, fog);
	glEnableClientState(0x8074); glEnableClientState(0x8075); glVertexPointer(3, F32, 0, v3); glNormalPointer(F32, 0, nrm); glDrawArrays(STRIP, 0, 4);
}

static const struct { int api; const char *name; void (*draw)(void); } drawings[] = {
	{ 2, "clear", d_clear }, { 2, "solid", d_solid }, { 2, "sprite", d_sprite }, { 2, "twotex", d_twotex }, { 2, "fragcoord", d_fragcoord }, { 2, "points", d_points },
	{ 2, "facing", d_facing }, { 2, "projcube", d_projcube }, { 2, "skin", d_skin }, { 2, "depth", d_depth }, { 2, "indexed", d_indexed }, { 2, "formats", d_formats },
	{ 2, "totexture", d_totexture }, { 2, "constattr", d_constattr }, { 3, "es3-ubo", d3_ubo }, { 3, "es3-mrt", d3_mrt }, { 3, "es3-msaa", d3_msaa },
	{ 1, "es1-textured", d1_textured }, { 1, "es1-lit", d1_lit },
};

/* ---- contexts ----------------------------------------------------------------------------------------------------- */
static void *lib;
static id held;			/* the EAGLContext now current */
static void *look(const char *n)
{
	char b[80]; void *p = NULL;
	if (api == 1) { snprintf(b, sizeof(b), "%s%s", n, "OES"); p = dlsym(lib, b); }
#ifdef DESKTOP
	if (api == 1) { snprintf(b, sizeof(b), "%s%s", n, "EXT"); p = dlsym(lib, b); }
#endif
	return p ? p : dlsym(lib, n);
}
static BOOL context(int want)
{
#ifdef DESKTOP
	if (want == 3) return NO;
	int (*choose)(const int *, void **, int *) = (int (*)(const int *, void **, int *))dlsym(lib, "CGLChoosePixelFormat");
	int (*make)(void *, void *, void **) = (int (*)(void *, void *, void **))dlsym(lib, "CGLCreateContext"); int (*cur)(void *) = (int (*)(void *))dlsym(lib, "CGLSetCurrentContext");
	static const int at[] = { 73 /* accelerated */, 99 /* profile */, 0x1000, 0 }; void *pf = NULL, *cx = NULL; int n = 0;
	if (choose(at, &pf, &n) || !pf || make(pf, NULL, &cx) || cur(cx)) return NO;
#else
	Class E = NSClassFromString(@"EAGLContext");
	id c = ((id (*)(id, SEL, unsigned long))objc_msgSend)([E alloc], sel_registerName("initWithAPI:"), (unsigned long)want);
	if (!c || !((BOOL (*)(id, SEL, id))objc_msgSend)(E, sel_registerName("setCurrentContext:"), c)) return NO;
	held = c;
#endif
	api = want;
#define LOAD(r, n, a) n = (r (*) a)dlsym(lib, #n);
#define LOADF(r, n, a) n = (r (*) a)look(#n);
	FUNCS(LOAD) FUNCS2(LOAD) FUNCS3(LOAD) FUNCS1(LOAD) FUNCSF(LOADF)
	return glGetError && glGenFramebuffers && glDrawArrays;
}

/* how many pixels of px (its row 0 the bottom one) are not ref's */
static int differ(const GLubyte *px, const GLubyte *ref, int *worst)
{
	int off = 0;
	for (int k = 0; k < N * N * 4; k += 4) {
		int w = 0; for (int c = 0; c < 4; c++) { int d = abs(px[k + c] - ref[k + c]); if (d > w) w = d; }
		if (w > 6) off++; if (w > *worst) *worst = w;
	}
	return off;
}

#ifndef DESKTOP
/* the drawing once more as in a window: its buffer is an IOSurface whose first row is the top one, so OpenGL has it drawn upside
 * down (yInvert). NO: no such surface here */
static IOSurfaceRef shown;		/* the last one's surface */
static void look_at(GLubyte *px)
{
	IOSurfaceRef s = shown;
	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL); const GLubyte *p = IOSurfaceGetBaseAddress(s); size_t row = IOSurfaceGetBytesPerRow(s);
	for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
		const GLubyte *q = p + (N - 1 - y) * row + x * 4; GLubyte *o = px + (y * N + x) * 4; o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; o[3] = q[3];
	}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
}
static BOOL window(void (*draw)(void), GLubyte *px)
{
	NSDictionary *d = @{ @"IOSurfaceWidth": @N, @"IOSurfaceHeight": @N, @"IOSurfaceBytesPerElement": @4, @"IOSurfacePixelFormat": @(0x42475241u) };
	IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)d); SEL sel = sel_registerName("texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:");
	if (!s || ![held respondsToSelector:sel]) return NO;
	GLuint t; glGenTextures(1, &t); glBindTexture(TEX2D, t); glTexParameteri(TEX2D, MIN, NEAREST); glTexParameteri(TEX2D, WRAPS, CLAMP); glTexParameteri(TEX2D, WRAPT, CLAMP);
	if (!((BOOL (*)(id, SEL, IOSurfaceRef, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned, BOOL))objc_msgSend)(held, sel, s, TEX2D, RGBA, N, N, 0x80E1, U8, 0, YES)) return NO;
	glGenFramebuffers(1, &fbo); glBindFramebuffer(FB, fbo); glFramebufferTexture2D(FB, COLOR0, TEX2D, t, 0); if (glCheckFramebufferStatus(FB) != 0x8CD5) return NO;
	glViewport(0, 0, N, N); glPixelStorei(0x0CF5, 1); glClearColor(.1f, .1f, .1f, 1); glClear(0x4000);
	draw(); glFinish();
	if (shown) CFRelease(shown);
	shown = s; look_at(px);
	return YES;
}
/* one drawing many times over, each into a new surface, looking for now-and-then damage (2026-12-26: 16 pixels in a row wrong, once: 64
 * bytes, a cache line). Damaged ones are looked at again with the CPU's caches turned over: right then, only this look was stale. */
static int repeated(int times)
{
	NSData *ref = [NSData dataWithContentsOfFile:[dir stringByAppendingString:@"/sprite.rgba"]]; const GLubyte *r = ref.bytes; if (ref.length != N * N * 4) return 0;
	static GLubyte px[N * N * 4]; int bad = 0, stale = 0, told = 0; size_t big = 16 << 20; volatile GLubyte *turn = malloc(big);
	for (int t = 0; t < times; t++) @autoreleasepool {
		int worst = 0; if (!context(2) || !window(d_sprite, px)) { SAY("repeated       no window"); free((void *)turn); return 1; }
		if (!differ(px, r, &worst)) continue;
		int x0 = N, x1 = -1, y0 = N, y1 = -1, zero = 0, n = 0;
		for (int i = 0; i < N * N; i++) { int d = 0; for (int c = 0; c < 4; c++) d |= abs(px[4 * i + c] - r[4 * i + c]) > 6; if (!d) continue;
			int x = i % N, y = N - 1 - i / N; n++; zero += !px[4 * i] && !px[4 * i + 1] && !px[4 * i + 2] && !px[4 * i + 3]; if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y; }
		for (size_t i = 0; i < big; i += 64) turn[i]++;
		look_at(px); int after = differ(px, r, &worst); bad++; stale += !after;
		if (told++ < 6) SAY("  time %d: %d pixels wrong (%d of them all zero), columns %d-%d, rows %d-%d of the surface; looked at again: %d", t, n, zero, x0, x1, y0, y1, after);
	}
	free((void *)turn);
	SAY("repeated       %s: %d of %d times damaged, %d of those only until looked at again", bad ? "BAD" : "OK", bad, times, stale);
	return bad;
}

/* ---- passes as large as a game's ---------------------------------------------------------------------------------------
 * The drawings above are 64x64: one tile of the GPU's own memory. A game's are full screen: dozens of tiles, sorted by a pass of their
 * own first. Balatro (2026-12-26, on LOVE) stopped the GPU in every frame although all the small ones were right. Each of these adds
 * one thing of that game's frame. Its vertices are laid out as LOVE's; what comes out is one colour in each of 40 fields. */
static const struct { const char *name; int w, h, win, stencil /* 1: alone, 2: with depth */, shapes, shown, unused /* of the vertices only the position is read */; } bigs[] = {
	{ "canvas, 1 shape", 1792, 828, 0, 0, 1, 0 }, { "canvas, 40 shapes", 1792, 828, 0, 0, 40, 0 }, { "canvas, stencil", 1792, 828, 0, 1, 1, 0 },
	{ "canvas, depth and stencil", 1792, 828, 0, 2, 1, 0 }, { "window, 1 shape", 1792, 828, 1, 0, 1, 0 }, { "window, stencil", 1792, 828, 1, 1, 1, 0 },
	{ "window, 40 shapes, stencil", 1792, 828, 1, 1, 40, 0 }, { "upright window, stencil", 828, 1792, 1, 1, 40, 0 },
	{ "canvas shown in a window, stencil", 1792, 828, 1, 1, 40, 1 }, { "canvas, unused attributes", 1792, 828, 0, 0, 40, 0, 1 },
};
enum { NBIG = sizeof(bigs) / sizeof(*bigs), ACROSS = 8, UP = 5 };
struct vertex { GLubyte c[4]; float x, y, u, v; };

static void big_colour(int k, GLubyte *c) { c[0] = 10 + 6 * k; c[1] = 255 - 5 * k; c[2] = (37 * k + 60) & 255; c[3] = 255; }
static void put(struct vertex *q, float x0, float y0, float x1, float y1, const GLubyte *c)
{
	static const int at[6][2] = { { 0, 0 }, { 0, 1 }, { 1, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } };
	for (int i = 0; i < 6; i++) { memcpy(q[i].c, c, 4); q[i].x = at[i][0] ? x1 : x0; q[i].y = at[i][1] ? y1 : y0; q[i].u = at[i][0]; q[i].v = at[i][1]; }
}
static double ms_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

static int big(int n)
{
	const int w = bigs[n].w, h = bigs[n].h, shapes = bigs[n].shapes;
	if (!context(2)) { SAY("%d %-34s no context", n, bigs[n].name); return 1; }
	failure[0] = 0;
	GLuint target = 0, canvas = 0, f[2] = { 0, 0 }, r = 0, b = 0, white; IOSurfaceRef s = NULL;
	glGenFramebuffers(2, f);
	if (!bigs[n].win || bigs[n].shown) canvas = texture(TEX2D, RGBA, U8, w, h, NULL, NEAREST, NEAREST, CLAMP);
	if (bigs[n].win) {
		NSDictionary *d = @{ @"IOSurfaceWidth": @(w), @"IOSurfaceHeight": @(h), @"IOSurfaceBytesPerElement": @4, @"IOSurfacePixelFormat": @(0x42475241u) };
		s = IOSurfaceCreate((__bridge CFDictionaryRef)d); SEL sel = sel_registerName("texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:");
		if (!s || ![held respondsToSelector:sel]) { SAY("%d %-34s no such surface here", n, bigs[n].name); return 1; }
		glGenTextures(1, &target); glBindTexture(TEX2D, target); glTexParameteri(TEX2D, MIN, NEAREST); glTexParameteri(TEX2D, WRAPS, CLAMP); glTexParameteri(TEX2D, WRAPT, CLAMP);
		((BOOL (*)(id, SEL, IOSurfaceRef, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned, BOOL))objc_msgSend)(held, sel, s, TEX2D, RGBA, w, h, 0x80E1, U8, 0, YES);
	} else target = canvas;
	glBindFramebuffer(FB, f[0]); glFramebufferTexture2D(FB, COLOR0, TEX2D, target, 0);
	if (bigs[n].stencil) {
		glGenRenderbuffers(1, &r); glBindRenderbuffer(RB, r); glRenderbufferStorage(RB, bigs[n].stencil == 1 ? 0x8D48 : 0x88F0, w, h);
		glFramebufferRenderbuffer(FB, STENCIL_AT, RB, r); if (bigs[n].stencil == 2) glFramebufferRenderbuffer(FB, DEPTH_AT, RB, r);
	}
	GLenum st = glCheckFramebufferStatus(FB);
	if (bigs[n].shown) { glBindFramebuffer(FB, f[1]); glFramebufferTexture2D(FB, COLOR0, TEX2D, canvas, 0); if (glCheckFramebufferStatus(FB) != 0x8CD5) st = 0; }

	static struct vertex v[41 * 6]; GLubyte c[4];
	for (int k = 0; k < 40; k++) { big_colour(k, c); float cw = (float)w / ACROSS, ch = (float)h / UP; int x = k % ACROSS, y = k / ACROSS;
		if (shapes == 1) put(v, 0, 0, w, h, (big_colour(0, c), c)); else put(v + 6 * k, x * cw, y * ch, (x + 1) * cw, (y + 1) * ch, c); }
	memset(c, 255, 4); put(v + 240, 0, 0, w, h, c);
	glGenBuffers(1, &b); glBindBuffer(ARRAYB, b); glBufferData(ARRAYB, sizeof(v), v, STATICD);
	static const GLubyte ones[64] = { [0 ... 63] = 255 }; white = texture(TEX2D, RGBA, U8, 4, 4, ones, NEAREST, NEAREST, CLAMP);
	GLuint p = program(ES2 "attribute vec4 a0; attribute vec4 a1; attribute vec2 a2; attribute vec4 a3; uniform mat4 m; uniform mediump float size; varying lowp vec4 c; varying mediump vec2 t;\n"
	    "void main() { c = a1 * a3; t = a2; gl_PointSize = size; gl_Position = m * a0; }",
	    bigs[n].unused ? ES2 PREC "varying lowp vec4 c; varying vec2 t; uniform vec4 k; void main() { gl_FragColor = k; }" :
	    ES2 PREC "varying lowp vec4 c; varying vec2 t; uniform sampler2D s; uniform mediump float size;\n"
	    "void main() { vec2 q = t * 10.0; for (int i = 0; i < 5; i++) { q += 0.3 * sin(q.yx * 3.0 + size); if (q.x > 50.0) break; } gl_FragColor = c * texture2D(s, t) + step(100.0, q.x); }");
	const float m[16] = { 2.f / w, 0, 0, 0, 0, 2.f / h, 0, 0, 0, 0, -.1f, 0, -1, -1, 0, 1 };
	glUniformMatrix4fv(U(p, "m"), 1, 0, m); glUniform1i(U(p, "s"), 0); glVertexAttrib4f(3, 1, 1, 1, 1);
	glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
	glVertexAttribPointer(1, 4, U8, 1, 20, (void *)0); glVertexAttribPointer(0, 2, F32, 0, 20, (void *)4); glVertexAttribPointer(2, 2, F32, 0, 20, (void *)12);
	glViewport(0, 0, w, h); glClearColor(0, 0, 0, 1); glEnable(BLEND); glBlendFunc(SRC_ALPHA, ONE_MINUS_SRC_ALPHA);

	double slowest = 0;
	for (int frame = 0; frame < 3; frame++) {
		double t0 = ms_now();
		glBindFramebuffer(FB, bigs[n].shown ? f[1] : f[0]); glBindTexture(TEX2D, white);
		glClear(0x4000 | (bigs[n].stencil && !bigs[n].shown ? 0x400 : 0) | (bigs[n].stencil == 2 ? 0x100 : 0));
		for (int k = 0; k < shapes; k++) {
			glUniform1f(U(p, "size"), 1 + k * .01f);
			if (bigs[n].unused) { big_colour(k, c); glUniform4f(U(p, "k"), c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, 1); }
			glDrawArrays(TRIANGLES, 6 * k, 6);
		}
		if (bigs[n].shown) { glBindFramebuffer(FB, f[0]); glClear(0x4400); glBindTexture(TEX2D, canvas); glDrawArrays(TRIANGLES, 240, 6); }
		glFinish(); double t = ms_now() - t0; if (t > slowest) slowest = t;
	}
	GLenum e = glGetError(); int wrong = 0, black = 0;
	if (s) IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	for (int k = 0; k < 40; k++) {
		int x = (k % ACROSS) * w / ACROSS + w / ACROSS / 2, y = (k / ACROSS) * h / UP + h / UP / 2; GLubyte px[4] = { 9, 9, 9, 9 };
		if (s) { const GLubyte *q = (const GLubyte *)IOSurfaceGetBaseAddress(s) + (h - 1 - y) * IOSurfaceGetBytesPerRow(s) + 4 * x; px[0] = q[2]; px[1] = q[1]; px[2] = q[0]; px[3] = q[3]; }
		else glReadPixels(x, y, 1, 1, RGBA, U8, px);
		big_colour(shapes == 1 ? 0 : k, c); int d = 0; for (int i = 0; i < 4; i++) d |= abs(px[i] - c[i]) > 4; wrong += d; black += !px[0] && !px[1] && !px[2];
	}
	if (s) IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	BOOL bad = wrong || slowest > 400 || st != 0x8CD5 || e || failure[0];
	SAY("%d %-34s %s: %d of 40 fields wrong (%d black), slowest frame %.0f ms%s%s%s%s", n, bigs[n].name, bad ? "BAD" : "OK", wrong, black, slowest,
	    slowest > 400 ? " (the GPU was stopped)" : "", st != 0x8CD5 ? ", framebuffer incomplete" : "", e ? ", a GL error " : " ", failure);
	return bad;
}
#endif

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 3 || (strcmp(argv[1], "-r") && strcmp(argv[1], "-c") && strcmp(argv[1], "-b"))) { SAY("gltest -r DIR | -c DIR [NAME] | -b DIR [NUMBER]"); return 2; }
		capture = argv[1][1] == 'r'; dir = @(argv[2]); const char *only = argc > 3 ? argv[3] : "";
		mkdir(argv[2], 0755);
#ifdef DESKTOP
		lib = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_NOW);
#else
		lib = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW);
		if (!lib) lib = dlopen("/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_NOW);
#endif
		if (!lib) { SAY("no OpenGL ES here: %s", dlerror()); return 3; }
#ifndef DESKTOP
		if (argv[1][1] == 'b') { int bad = 0; for (int n = 0; n < NBIG; n++) if (!only[0] || atoi(only) == n) bad += big(n); return bad ? 1 : 0; }
#endif
		if (capture) {
			logf_ = fopen([dir stringByAppendingPathComponent:@"log.txt"].UTF8String, "w");
			id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
			if (!dev) { SAY("no Metal device"); return 3; }
			note(@"device %@ %@", dev.name, [(id)dev class]); hook(dev);
		}
		int bad = 0, done = 0, none = 0;
		for (unsigned i = 0; i < sizeof(drawings) / sizeof(*drawings); i++) {
			const char *name = drawings[i].name;
			if (!strstr(name, only)) continue;
			@autoreleasepool {
			if (!context(drawings[i].api)) { SAY("%-14s no OpenGL ES %d context", name, drawings[i].api); none++; continue; }
			if (!i) SAY("%s, %s", glGetString(0x1F01), glGetString(0x1F02));
			note(@"==== %s", name);
			failure[0] = 0;
			GLuint r; glGenFramebuffers(1, &fbo); glBindFramebuffer(FB, fbo); glGenRenderbuffers(1, &r); glBindRenderbuffer(RB, r); glRenderbufferStorage(RB, 0x8058, N, N);
			glFramebufferRenderbuffer(FB, COLOR0, RB, r); GLenum st = glCheckFramebufferStatus(FB);
			glViewport(0, 0, N, N); glPixelStorei(0x0CF5, 1); glClearColor(.1f, .1f, .1f, 1); glClear(0x4000);
			drawings[i].draw();
			GLubyte px[N * N * 4]; memset(px, 0xAA, sizeof(px)); GLenum e = glGetError();
			glFinish(); glReadPixels(0, 0, N, N, RGBA, U8, px);
			NSString *file = [dir stringByAppendingFormat:@"/%s.rgba", name]; NSData *now = [NSData dataWithBytes:px length:sizeof(px)];
			char tail[600] = "";
			if (st != 0x8CD5) snprintf(tail + strlen(tail), 60, ", framebuffer 0x%x", st);
			if (e) snprintf(tail + strlen(tail), 60, ", GL error 0x%x", e);
			if (failure[0]) snprintf(tail + strlen(tail), 420, ", %s", failure);
			done++;
			if (capture) {
				[now writeToFile:file atomically:NO]; if (tail[0]) bad++;
				SAY("%-14s %s%s", name, tail[0] ? "PROBLEM" : "saved", tail);
			} else {
				NSData *ref = [NSData dataWithContentsOfFile:file]; int worst = 0, off = ref.length == sizeof(px) ? differ(px, ref.bytes, &worst) : N * N;
				/* edges and lines may land one pixel apart between two GPUs */
				/* the frontend gives every process one sample a pixel unless told otherwise: multisampled edges are then as steps */
				const char *multi = getenv("RELISH_MULTISAMPLE"); BOOL steps = !strcmp(name, "es3-msaa") && !(multi && strcmp(multi, "0")); int most = steps ? 160 : 40;
				BOOL ok = ref.length == sizeof(px) && off <= most && !tail[0]; if (!ok) bad++;
				if (!ok) [now writeToFile:[dir stringByAppendingFormat:@"/%s.got.rgba", name] atomically:NO];
				SAY("%-14s %s: %d of %d pixels differ, most by %d%s%s%s", name, ok ? "OK" : "BAD", off, N * N, worst, ref ? "" : ", no reference", steps ? " (one sample a pixel: unsmoothed edges)" : "", tail);
#ifndef DESKTOP
				if (ref.length == sizeof(px) && strstr("clear sprite points facing depth indexed es3-ubo es3-msaa es1-textured es1-lit", name)) {
					context(drawings[i].api);	/* a new one: the drawing before left its culling, scissor and tests on */
					failure[0] = 0; worst = 0; BOOL there = window(drawings[i].draw, px); e = glGetError(); off = there ? differ(px, ref.bytes, &worst) : N * N;
					ok = there && off <= most && !(steps && worst > 110) && !e && !failure[0]; if (!ok) bad++; done++;
					if (!ok) [[NSData dataWithBytes:px length:sizeof(px)] writeToFile:[dir stringByAppendingFormat:@"/%s-window.got.rgba", name] atomically:NO];
					SAY("  in a window  %s: %d of %d pixels differ, most by %d%s%s%s", ok ? "OK" : "BAD", off, N * N, worst, there ? "" : ", no such surface", e ? ", a GL error" : "", failure);
				}
#endif
			}
			}
		}
#ifndef DESKTOP
		if (!capture && !only[0]) { done++; if (repeated(300)) bad++; }
#endif
		SAY("%s: %d drawn, %d bad, %d without a context, %d shaders", bad || none ? "NOT ALL GOOD" : "ALL GOOD", done, bad, none, shaders);
		return bad || none ? 1 : 0;
	}
}
