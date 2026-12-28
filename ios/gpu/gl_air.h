/*
 * An OpenGL ES shader as Apple's GL-on-Metal renderer gives it to -newFunctionWithGLESIR:inputsDescription:functionType:, as AIR
 * bitcode. The shader is OpenGLES's own serialized form (first word 1: ES 1 vertex state, 2: ES 1 fragment state, 3: a compiled
 * shader); iOS's libGLVMPlugin, which Metal's compiler service uses for the same step, makes an LLVM module of it, and iOS's libLLVM
 * writes that out. Both are loaded from the system on first use. Project Relish, MIT.
 */
#pragma once
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct {
	void *(*context)(void); void (*context_free)(void *);
	void *(*generate)(void *context, const void *data, size_t length);
	void *(*write)(void *module); int (*write_file)(void *module, const char *path); int (*print_file)(void *module, const char *path, char **error);
	void (*context_init)(void *), (*context_end)(void *); char *(*print)(void *module); void (*text_free)(char *); void (*module_free)(void *);
	const char *(*start)(void *buffer); size_t (*size)(void *buffer); void (*buffer_free)(void *);
	char why[200];
} gl_air_api;

static void gl_air_load(void)
{
	static const char *const paths[] = {
#ifdef GL_AIR_PLUGIN
		GL_AIR_PLUGIN,
#endif
		"/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib",
		"/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/libGLVMPlugin.dylib",
		"/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/Versions/A/libGLVMPlugin.dylib",
		"/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGLVMPlugin.dylib",
	};
	void *h = NULL;
	for (size_t i = 0; !h && i < sizeof(paths) / sizeof(*paths); i++) h = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
	if (!h) { snprintf(gl_air_api.why, sizeof(gl_air_api.why), "no libGLVMPlugin: %s", dlerror()); return; }
	/* the Mac's libLLVM exports fewer of these than iOS's; what is only convenient has a second way below */
#define GL_AIR_GET(field, name) (*(void **)&gl_air_api.field = dlsym(h, name))
#define GL_AIR_NEED(have, name) if (!(have)) { size_t n = strlen(gl_air_api.why); snprintf(gl_air_api.why + n, sizeof(gl_air_api.why) - n, "%s%s", n ? ", " : "missing ", name); }
	GL_AIR_GET(generate, "oglCodeGenServiceGenerateIR");
	GL_AIR_GET(context, "LLVMContextCreate"); GL_AIR_GET(context_free, "LLVMContextDispose");
	GL_AIR_GET(context_init, "_ZN4llvm11LLVMContextC1Ev"); GL_AIR_GET(context_end, "_ZN4llvm11LLVMContextD1Ev");
	GL_AIR_GET(write, "LLVMWriteBitcodeToMemoryBuffer"); GL_AIR_GET(start, "LLVMGetBufferStart"); GL_AIR_GET(size, "LLVMGetBufferSize");
	GL_AIR_GET(buffer_free, "LLVMDisposeMemoryBuffer"); GL_AIR_GET(write_file, "LLVMWriteBitcodeToFile");
	GL_AIR_GET(print, "LLVMPrintModuleToString"); GL_AIR_GET(print_file, "LLVMPrintModuleToFile"); GL_AIR_GET(text_free, "LLVMDisposeMessage");
	GL_AIR_GET(module_free, "LLVMDisposeModule");
	if (!gl_air_api.start || !gl_air_api.size || !gl_air_api.buffer_free) gl_air_api.write = NULL;
	if (!gl_air_api.text_free) gl_air_api.print = NULL;
	GL_AIR_NEED(gl_air_api.generate, "oglCodeGenServiceGenerateIR")
	GL_AIR_NEED(gl_air_api.context || gl_air_api.context_init, "a way to make an LLVM context")
	GL_AIR_NEED(gl_air_api.write || gl_air_api.write_file || gl_air_api.print || gl_air_api.print_file, "every way to write a module")
}

static void *gl_air_slurp(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb"); char *out = NULL; long n;
	if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && (out = (char *)calloc(1, (size_t)n + 1))) {
		rewind(f); *size = fread(out, 1, (size_t)n, f);
	}
	if (f) fclose(f);
	return out;
}

static void gl_air_temp(char path[600])
{
	const char *dir = getenv("TMPDIR"); snprintf(path, 600, "%s/gl-air-XXXXXX", dir && *dir ? dir : "/tmp");
	int fd = mkstemp(path); if (fd >= 0) close(fd);
}

/* malloc'd bitcode, its length in *size; NULL with the reason in why. text (may be NULL): the module as text, malloc'd */
static void *gl_air(const void *data, size_t length, size_t *size, char **text, char *why, size_t whysize)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, gl_air_load);
	if (gl_air_api.why[0]) { snprintf(why, whysize, "%s", gl_air_api.why); return NULL; }
	uint32_t kind = 0;
	if (length >= 8) memcpy(&kind, data, 4);
	if (kind < 1 || kind > 3) { snprintf(why, whysize, "a GL shader of kind %u, %zu bytes", kind, length); return NULL; }
	/* llvm::LLVMContext is one pointer; the room is generous */
	void *context = gl_air_api.context ? gl_air_api.context() : calloc(1, 256), *module = NULL;
	char *out = NULL;
	if (!context) { snprintf(why, whysize, "no LLVM context"); return NULL; }
	if (!gl_air_api.context) gl_air_api.context_init(context);
	module = gl_air_api.generate(context, data, length);
	if (!module) snprintf(why, whysize, "libGLVMPlugin refused it");
	else {
		char path[600]; void *buffer; size_t n;
		if (gl_air_api.write && (buffer = gl_air_api.write(module))) {
			if ((*size = gl_air_api.size(buffer)) && (out = (char *)malloc(*size))) memcpy(out, gl_air_api.start(buffer), *size);
			gl_air_api.buffer_free(buffer);
		} else if (gl_air_api.write_file) {
			gl_air_temp(path); if (!gl_air_api.write_file(module, path)) out = (char *)gl_air_slurp(path, size); unlink(path);
		}
		if (text && gl_air_api.print) { char *s = gl_air_api.print(module); *text = s ? strdup(s) : NULL; if (s) gl_air_api.text_free(s); }
		else if (text && gl_air_api.print_file) {
			char *error = NULL; gl_air_temp(path); if (!gl_air_api.print_file(module, path, &error)) *text = (char *)gl_air_slurp(path, &n); unlink(path);
		}
		if (!out) snprintf(why, whysize, "no bitcode written");
		if (gl_air_api.module_free) gl_air_api.module_free(module);
	}
	if (!gl_air_api.context) { if (gl_air_api.module_free && gl_air_api.context_end) gl_air_api.context_end(context), free(context); }
	else if (gl_air_api.context_free) gl_air_api.context_free(context);
	return out;
}
