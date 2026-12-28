/*
 * Note SWEET (iOS 27.2 on the OnePlus 7 Pro): from wardevsa/ios-a5xelte herolte gpu/camera/camera_device.c, itself
 * Note FE's copy of danstronics/ios-s9plus-exynos core/userland/src/camera_device.c (MIT, LICENSE.HakiOS beside it);
 * changes marked "Note FE" and "Note SWEET". Here it is /System/Library/MediaCapture/ISP.mediacapture: CMCapture's
 * FigCaptureGetCaptureDeviceCreateFunction dlopens it (and dlsyms ISPCaptureDeviceCreate) once an IOService
 * "AppleCamera" is published (our kernel's SweetCamera.cpp). The frames come from synth_camera.c (a test pattern
 * made as RAW10 the way /dev/hakios-camera gives them), until the phone's own sensors are driven.
 * 27.2's ABI (CMCapture's own CMIOExtensionFigCapture{Device,Stream}): the stream class is version 3 with a fourth
 * function, EnqueueReactionEffect; the device class is used at version 1 (no processing session, no Pearl).
 *
 * The phone's cameras as Darwin's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libhakios.media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in Darwin userland 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/hakios-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("hakios: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <os/log.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include "camera_isp.h"
#include "camera_gpu.h"
#include "camera_pd.h"
#include "synth_camera.h"

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
hakios_camera_say(const char *format, ...)
{
	char line[1600];
	va_list ap;
	int n = snprintf(line, sizeof(line), "hakios: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
	/*
	 * Note SWEET: cameracaptured's stderr goes nowhere. Into a file as well as the unified log: the first of
	 * these the process may write (its sandbox decides), and its name into the unified log once.
	 */
	static int fd = -2;
	static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&file_lock);
	if (fd == -2) {
		char tmp[512] = "";
		const char *paths[4] = { "/var/tmp/sweetcam.log", "/var/mobile/Library/Logs/sweetcam.log", tmp, NULL };
		size_t t = confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp) - 16);
		if (t > 0 && t < sizeof(tmp) - 16) {
			strlcat(tmp, "sweetcam.log", sizeof(tmp));
		} else {
			paths[2] = NULL;
		}
		fd = -1;
		for (int i = 0; fd < 0 && paths[i] != NULL; i++) {
			fd = open(paths[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
			if (fd >= 0) {
				os_log(OS_LOG_DEFAULT, "hakios: camera: log file %{public}s", paths[i]);
			}
		}
	}
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
	}
	pthread_mutex_unlock(&file_lock);
	line[n - 1] = 0;
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
}
#define say hakios_camera_say

/* ---- CoreMedia's derived objects, as Darwin userland 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* Note SWEET: 3 in 27.2 (CMIOExtensionFigCaptureStreamClass) */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
	OSStatus        (*enqueue_reaction_effect)(CMBaseObjectRef, CFTypeRef, CFTypeRef);     /* Note SWEET: new in 27.2 */
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef port_ultra, port_tele;       /* the plists' names for them where CMCapture exports none */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM,
	MD_AF_STABLE, MD_FOCUS_PEAKS, MD_FOCUS_POSITION, MD_FOCUS_COMMAND, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor", "kFigCaptureStreamMetadata_AFStable", "kFigCaptureStreamMetadata_FocusPeakSumArray",
	"kFigCaptureStreamMetadata_CurrentFocusPosition", "kFigCaptureStreamMetadata_FocusNowCommandID",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
	port_ultra = port != NULL ? *port : CFSTR("PortTypeBackSuperWide");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingTelephotoCamera");
	port_tele = port != NULL ? *port : CFSTR("PortTypeBackTelephoto");
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[1200] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);
		CFIndex used = 0;

		/* (Note SWEET: a description too long for the buffer gave nothing at all; now its start) */
		CFStringGetBytes(d, CFRangeMake(0, CFStringGetLength(d)), kCFStringEncodingUTF8, '?', false, (UInt8 *)text,
		    sizeof(text) - 1, &used);
		text[used] = 0;
		CFRelease(d);
		for (char *c = text, *o = text; ; c++) {        /* (runs of spaces from the description's indenting, made one) */
			if (*c == '\n') {
				*c = ' ';
			}
			if (*c == ' ' && o > text && o[-1] == ' ') {
				continue;
			}
			*o++ = *c;
			if (*c == 0) {
				break;
			}
		}
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* Note SWEET (TEST 21): a value in short -- arrays as their length and first item, AFWindowParams left out */
static void
short_value(CFTypeRef v, char *out, size_t size, size_t *at)
{
#define PUT(...) do { if (*at < size) { int w_ = snprintf(out + *at, size - *at, __VA_ARGS__); *at += w_ > 0 ? (size_t)w_ : 0; } } while (0)
	if (v == NULL) {
		PUT("null");
	} else if (CFGetTypeID(v) == CFDictionaryGetTypeID()) {
		CFIndex n = CFDictionaryGetCount(v);
		const void **k = calloc((size_t)n + 1, sizeof(*k)), **x = calloc((size_t)n + 1, sizeof(*x));
		PUT("{");
		if (k != NULL && x != NULL) {
			CFDictionaryGetKeysAndValues(v, k, x);
			for (CFIndex i = 0; i < n; i++) {
				char name[96] = "?";
				if (CFGetTypeID(k[i]) == CFStringGetTypeID()) {
					CFStringGetCString(k[i], name, sizeof(name), kCFStringEncodingUTF8);
				}
				PUT("%s%s=", i ? " " : "", name);
				if (strcmp(name, "AFWindowParams") == 0) {
					PUT("...");
				} else {
					short_value(x[i], out, size, at);
				}
				PUT(";");
			}
		}
		free(k);
		free(x);
		PUT("}");
	} else if (CFGetTypeID(v) == CFArrayGetTypeID()) {
		CFIndex n = CFArrayGetCount(v);
		PUT("[%ld:", (long)n);
		for (CFIndex i = 0; i < n && i < 2; i++) {
			PUT(" ");
			short_value(CFArrayGetValueAtIndex(v, i), out, size, at);
		}
		PUT("%s]", n > 2 ? " ..." : "");
	} else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
		double d = 0;
		CFNumberGetValue(v, kCFNumberDoubleType, &d);
		PUT("%g", d);
	} else if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
		PUT("%s", CFBooleanGetValue(v) ? "yes" : "no");
	} else if (CFGetTypeID(v) == CFStringGetTypeID()) {
		char t[96] = "";
		CFStringGetCString(v, t, sizeof(t), kCFStringEncodingUTF8);
		PUT("\"%s\"", t);
	} else {
		CFStringRef d = CFCopyTypeIDDescription(CFGetTypeID(v));
		char t[64] = "?";
		if (d != NULL) {
			CFStringGetCString(d, t, sizeof(t), kCFStringEncodingUTF8);
			CFRelease(d);
		}
		PUT("<%s>", t);
	}
#undef PUT
}

static void
say_short(const char *what, CFTypeRef value)
{
	char *text = malloc(6000);
	size_t at = 0;

	if (text == NULL) {
		return;
	}
	text[0] = 0;
	short_value(value, text, 6000, &at);
	text[5999] = 0;
	size_t len = strlen(text);
	for (size_t i = 0; i < len; i += 1400) {        /* (in pieces: a log line holds 1600) */
		say("%s (%zu/%zu): %.1400s", what, i / 1400 + 1, (len + 1399) / 1400, text + i);
	}
	free(text);
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "ModuleInfo", "Collection", "ReadOnly" },     /* Note SWEET */
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */
#define PF_XF20         0x78663230      /* 'xf20': 4:2:0, two planes, 10 bits in the top of 16, full range */
#define PF_X420         0x78343230      /* 'x420': the same, video range */
#define PF_PF20         0x70663230      /* 'pf20': 4:2:0, two planes, 10 bits, three samples to 32 bits, full range */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
	int             width, height;          /* its picture when the configuration names no size (the photograph) */
	CVPixelBufferPoolRef own;               /* our own pool, for an output the graph gave none (see own_pool) */
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* of a sensor's picture (the most the iPhone X's wide camera zooms digitally) */
#define MAX_ZOOM_ASKED  64              /* what iOS may ask for: the combined camera counts from the ultra-wide, the telephoto takes some */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate): the wide camera as the back camera, the front one as the front camera. The kernel
 * gives one sensor's frames at a time; a stream's frames start with its own sensor's (see worker()).
 */
#define SENSOR_WIDE     1               /* the kernel's numbers (HAKIOS_CAMERA_SENSOR) */
#define SENSOR_FRONT    2
#define SENSOR_ULTRA    3
#define SENSOR_TELE     4
#define CAMERAS         4

static const struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor, HAKIOS_CAMERA_SENSOR) */
	int             sensor_id;      /* the iPhone's sensor whose tuning CameraSetup.plist has (its DefaultSensorIDs) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	int             formats[2][3];  /* sensor width, height, frames a second of "Photo" and of a video format */
} cameras[CAMERAS] = {
	/* Note SWEET: the sizes and rates of D73/AVCaptureSession.plist's FigCaptureStreamFormats (iPhone 14 Pro) */
	{ SENSOR_WIDE, 0x0803, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 6.86, 1.78, 1.22, 69.0,
	  { { 4224, 3024, 60 }, { 4224, 2640, 30 } } },        /* "Photo", "Video-30" */
	{ SENSOR_FRONT, 0x0714, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true,    /* Note SWEET: the IMX471 is mounted the other way up from the IMX586 (DT roll 270 against 90) and the kernel does not flip it (no 0x0101) */ 2.87, 2.2, 1.0, 70.0,
	  { { 4032, 3024, 30 }, { 4032, 2528, 30 } } },        /* "Photo", "Video-30" */
	/*
	 * The ultra-wide (IMX481: mounted the other way up, device tree roll 270, but its start has it turn the picture itself, 0x0101 = 3;
	 * camlens showed it the same way up as the telephoto, 2026-12-26) and the telephoto (S5K3M5): the
	 * lenses' numbers from the phone's own files (focal length, f-number, view across). Their stream formats are the back camera's
	 * with what differs, as the plist has them.
	 */
	{ SENSOR_ULTRA, 0x0633, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5", false, 2.25, 2.2, 1.0, 94.0,
	  { { 4224, 3024, 60 }, { 4224, 2640, 30 } } },
	{ SENSOR_TELE, 0x0713, "Back Telephoto Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:2", false, 6.95, 2.44, 1.0, 33.5,
	  { { 4224, 3024, 60 }, { 4224, 2640, 30 } } },
};

/*
 * The back camera's zoom takes the telephoto by itself, as the iPhone's virtual cameras do: from TELE_ON up (the iPhone's 3x is past
 * it), and the wide again below TELE_OFF. The telephoto shows what the wide's middle 1/TELE_ZOOM does (their views across, 33.5 and
 * 66.7 degrees), so the rest of the zoom is done from its frames. Not in the dark (its lens takes in less than half the light), and
 * only once the zoom has kept still for ZOOM_STILL frames: changing sensors takes a few tenths of a second.
 */
#define TELE_ZOOM       2.19f
#define TELE_ON         2.5f
#define TELE_OFF        2.3f
#define TELE_LUX        330             /* lux_index(): darker, and the wide stays */
#define ZOOM_STILL      5
/*
 * 2026-12-26, the Camera app's 0.5x: apps are offered a "Back Triple Camera" too (capture_hooks.c), which is this same stream. While a
 * session of that one runs (sweet_combined_camera), the zoom asked for is the ultra-wide's: 1 all of it, 2 the wide's whole picture
 * (the app's 1x), 6 the app's 3x. The ultra-wide's middle 1/ULTRA_ZOOM is what the wide shows (94 and 66.7 degrees across). A
 * session begins at 1 for a moment before the app asks for its 2: no ultra-wide in the first ULTRA_FIRST frames.
 */
#define ULTRA_ZOOM      1.63f
#define COMBINED_WIDE   2.0f
#define COMBINED_BACK   1.95f           /* from the wide to the ultra-wide below this */
#define ULTRA_FIRST     15
static bool missing[SENSOR_TELE + 1];   /* the zoom's other lenses: the kernel has none, or it did not start */

/*
 * Note SWEET: 27.2 resolves each device format of the model's AVCaptureSession.plist (D73: "1080p30" -> its
 * CaptureStreamFormat "Video-FullSensor-FES-30", ...) to a stream format by the named FigCaptureStreamFormats entry's
 * values (csu_resolveFormatIndexForNamedStreamFormat): SensorWidth/Height, FESWidth/Height against
 * FrontEndScalerOutputWidth/Height, Binned against VideoIsBinned, MaxFrameRate against VideoMaxFrameRate, SIFREnabled,
 * SIFRBinningFactor, HDR, ... With HakiOS's two formats every one was "missing" (FigCaptureSourceManager: "CaptureSource
 * Back Camera is missing formats (1080p30, ...)") and the sources had no default active format: no video in the graph.
 * So the stream offers one format per named entry of the camera's own plist, with the same values.
 */
#define D73_PLIST "/System/Library/PrivateFrameworks/CMCapture.framework/D73/AVCaptureSession.plist"

static int
plist_int(CFDictionaryRef d, const char *key, int otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	int n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberIntType, &n);
	} else if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		n = CFBooleanGetValue(v) ? 1 : 0;
	}
	return n;
}

static void
put_output_size(CFMutableDictionaryRef f, int width, int height)
{
	CFMutableDictionaryRef outputs = (CFMutableDictionaryRef)new_dict();

	put(outputs, "PrimaryScaler", output_info(width, height));
	put(outputs, "SecondaryScaler", output_info(width, height));
	put(outputs, "StillImage", output_info(width, height));
	put(f, "SupportedOutputs", outputs);
}

static int
name_order(const void *a, const void *b, void *context)
{
	(void)context;
	return (int)CFStringCompare(a, b, 0);
}

/* the FigCaptureStreamFormats of the plist's device of that name, and the name of the device it is derived from */
static CFDictionaryRef
plist_named(CFArrayRef devices, CFTypeRef want, CFTypeRef *base_name)
{
	for (CFIndex i = 0; devices != NULL && CFGetTypeID(devices) == CFArrayGetTypeID() && i < CFArrayGetCount(devices); i++) {
		CFDictionaryRef dev = CFArrayGetValueAtIndex(devices, i);
		CFTypeRef un = CFGetTypeID(dev) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(dev, CFSTR("uniqueName")) : NULL;

		if (un != NULL && CFGetTypeID(un) == CFStringGetTypeID() && CFEqual(un, want)) {
			CFDictionaryRef ms = CFDictionaryGetValue(dev, CFSTR("MultiStream"));
			CFDictionaryRef f = ms != NULL && CFGetTypeID(ms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(ms, CFSTR("FigCaptureStreamFormats")) : NULL;

			if (base_name != NULL) {
				*base_name = CFDictionaryGetValue(dev, CFSTR("baseCaptureDeviceUniqueName"));
			}
			return f != NULL && CFGetTypeID(f) == CFDictionaryGetTypeID() ? f : NULL;
		}
	}
	return NULL;
}

/* a format of the derived camera's over the one of the same name of its base's */
static void
over_base(const void *name, const void *format, void *context)
{
	CFTypeRef base = CFDictionaryGetValue(context, name);

	if (base == NULL || CFGetTypeID(base) != CFDictionaryGetTypeID() || CFGetTypeID(format) != CFDictionaryGetTypeID()) {
		CFDictionarySetValue(context, name, format);
		return;
	}
	CFMutableDictionaryRef both = CFDictionaryCreateMutableCopy(NULL, 0, base);
	CFIndex n = CFDictionaryGetCount(format);
	const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

	CFDictionaryGetKeysAndValues(format, keys, values);
	for (CFIndex i = 0; i < n; i++) {
		CFDictionarySetValue(both, keys[i], values[i]);
	}
	free(keys);
	free(values);
	CFDictionarySetValue(context, name, both);
	CFRelease(both);
}

static CFArrayRef
plist_formats(const struct camera *camera)
{
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)D73_PLIST, strlen(D73_PLIST), false);
	CFReadStreamRef rs = url ? CFReadStreamCreateWithFile(NULL, url) : NULL;
	CFPropertyListRef plist = NULL;
	CFMutableArrayRef result = NULL;

	if (rs != NULL && CFReadStreamOpen(rs)) {
		plist = CFPropertyListCreateWithStream(NULL, rs, 0, kCFPropertyListImmutable, NULL, NULL);
		CFReadStreamClose(rs);
	}
	if (rs) {
		CFRelease(rs);
	}
	if (url) {
		CFRelease(url);
	}
	if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		say("formats: %s not read: the two built-in formats", D73_PLIST);
		if (plist) {
			CFRelease(plist);
		}
		return NULL;
	}
	CFArrayRef devices = CFDictionaryGetValue(plist, CFSTR("AVCaptureDevices"));
	CFStringRef want = CFStringCreateWithCString(NULL, camera->name, kCFStringEncodingUTF8);
	CFTypeRef base_name = NULL;
	CFDictionaryRef named = plist_named(devices, want, &base_name);

	if (named != NULL && base_name != NULL && CFGetTypeID(base_name) == CFStringGetTypeID()) {
		/* what the plist says of a camera derived from another is only what differs */
		CFDictionaryRef from = plist_named(devices, base_name, NULL);

		if (from != NULL) {
			CFMutableDictionaryRef all = CFDictionaryCreateMutableCopy(NULL, 0, from);

			CFDictionaryApplyFunction(named, over_base, all);
			named = CFAutorelease(all);
		}
	}
	CFRelease(want);
	if (named == NULL || CFGetTypeID(named) != CFDictionaryGetTypeID() || CFDictionaryGetCount(named) == 0) {
		say("formats: no FigCaptureStreamFormats for the %s in the plist: the two built-in formats", camera->name);
		CFRelease(plist);
		return NULL;
	}

	CFIndex n = CFDictionaryGetCount(named);
	const void **keys = calloc((size_t)n, sizeof(void *));
	CFDictionaryGetKeysAndValues(named, keys, NULL);
	CFMutableArrayRef sorted = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);
	for (CFIndex i = 0; i < n; i++) {
		CFArrayAppendValue(sorted, keys[i]);
	}
	free(keys);
	CFArraySortValues(sorted, CFRangeMake(0, n), (CFComparatorFunction)name_order, NULL);

	result = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);
	for (CFIndex i = 0; i < n; i++) {
		CFStringRef name = CFArrayGetValueAtIndex(sorted, i);
		CFDictionaryRef e = CFDictionaryGetValue(named, name);
		char cname[96] = "";

		if (e == NULL || CFGetTypeID(e) != CFDictionaryGetTypeID()) {
			continue;
		}
		CFStringGetCString(name, cname, sizeof(cname), kCFStringEncodingUTF8);
		int w = plist_int(e, "SensorWidth", camera->formats[0][0]), h = plist_int(e, "SensorHeight", camera->formats[0][1]);
		int fps = plist_int(e, "MaxFrameRate", 30), binned = plist_int(e, "Binned", 0), fes = plist_int(e, "FES", 0);
		int fw = plist_int(e, "FESWidth", 0), fh = plist_int(e, "FESHeight", 0);
		int cw = plist_int(e, "SensorCropWidth", w), ch = plist_int(e, "SensorCropHeight", h);
		CFDictionaryRef base = format(w, h, fps, binned != 0, camera->fov);
		CFMutableDictionaryRef f = CFDictionaryCreateMutableCopy(NULL, 0, base);

		CFRelease(base);

		/* (format() made VideoBinningFactor* 2 for a binned one: the plist names no factor; kept) */
		put(f, "SensorCropWidth", number_i(cw));
		put(f, "SensorCropHeight", number_i(ch));
		put(f, "PreGDCSensorCropWidth", number_i(cw));
		put(f, "PreGDCSensorCropHeight", number_i(ch));
		put(f, "SIFREnabled", CFRetain(plist_int(e, "SIFREnabled", 0) ? kCFBooleanTrue : kCFBooleanFalse));
		if (plist_int(e, "SIFRBinningFactor", 0) != 0) {
			put(f, "SIFRBinningFactor", number_i(plist_int(e, "SIFRBinningFactor", 0)));
		}
		if (plist_int(e, "HDR", 0) != 0) {
			put(f, "SensorHDRMode", number_i(plist_int(e, "HDR", 0)));
		}
		if (fes && fw > 0 && fh > 0) {
			put(f, "FrontEndScalerOutputWidth", number_i(fw));
			put(f, "FrontEndScalerOutputHeight", number_i(fh));
			put(f, "PostGDCCropWidth", number_i(fw));
			put(f, "PostGDCCropHeight", number_i(fh));
			put(f, "GeometricDistortionCorrectedNativeWidth", number_i(fw));
			put(f, "GeometricDistortionCorrectedNativeHeight", number_i(fh));
			put_output_size(f, fw, fh);
		} else {
			put_output_size(f, cw, ch);
		}
		CFArrayAppendValue(result, f);
		CFRelease(f);
		say("formats: %ld %s: %dx%d (crop %dx%d)%s%s%s up to %d fps", (long)CFArrayGetCount(result) - 1, cname, w, h, cw, ch,
		    binned ? ", binned" : "", fes ? ", FES" : "", plist_int(e, "SIFREnabled", 0) ? ", SIFR" : "", fps);
	}
	CFRelease(sorted);
	CFRelease(plist);
	if (CFArrayGetCount(result) == 0) {
		CFRelease(result);
		return NULL;
	}
	return result;
}

static float torch_level;       /* the flashlight's, 0 to 1 */

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int             format_index;
	double          min_fps, max_fps;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	CFStringRef     port;
	/* focus as asked for (af_lock held), taken by the worker at its next frame (af_asked()) */
	pthread_mutex_t af_lock;
	bool            af_now;         /* a focus asked for (FocusNow, AutoFocusNow and the like) */
	bool            af_whole;       /* ... over the lens's whole travel: a tap */
	bool            af_locked;      /* the lens stays: no search but one asked for (LockAFNow, a tap, a position) */
	int             af_position;    /* ManualFocusNow: 0 (the furthest) to 255, till taken; -1: none */
	int             af_command;     /* the FocusNow's or ManualFocusNow's CommandID, given back once it is done */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t       worker;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	bool            worker_started;
	unsigned        outputs_set;    /* counts the changes of the outputs' configurations and handlers */
	uint64_t        frames;
	unsigned        still_index;    /* (TEST 23) the next still's place in the photograph's frames */
	bool            still_pre;      /* the photograph begins with a pre-bracket frame */
	struct { unsigned frames; bool pre; } asks[8];  /* the photographs asked for, the first one being given */
	unsigned        ask_count;
	/* the main camera's photograph: the sharpest frame of those from the asking to the one that is the picture (still_keep()) */
	uint8_t *       best;
	size_t          best_room;
	float           best_sharp;     /* 0: none yet */
	unsigned        best_seen;
};

/* of a photograph's frames the one that is the picture (the first after the pre-bracket frame); the others are left out of it */
static bool
still_is_picture(const struct stream *s)
{
	return s->still_index == (s->still_pre && s->ask_count > 0 && s->asks[0].frames > 1 ? 1u : 0u);
}

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "ModuleInfo")) {
		/*
		 * Note SWEET: the camera module's identity, from which 27.2 takes the sensor ID string (0x%04x of sensorID) and so
		 * the camera's tuning in D73/CameraSetup.plist (TuningParameters.PortTypeBack.0x0803, PortTypeFront.0x0714,
		 * the model's DefaultSensorIDs), and the lens/actuator IDs its FocalLengthCharacterization is picked by (0, 0).
		 * Without it (err -12787) FigMotionGetCameraCharacterizationData failed ("sensorIDDict && moduleInfo") and every
		 * graph build ended in -12780 (BWMultiStreamCameraSourceNode).
		 */
		CFMutableDictionaryRef m = (CFMutableDictionaryRef)new_dict();

		put(m, "sensorID", number_i(s->camera->sensor_id));
		put(m, "ModuleLensID", number_i(0));
		/*
		 * Note SWEET: FigMotionGetCameraCharacterizationData takes the ModuleInfo path (GetFocalLengthParametersFromArray-
		 * UsingModuleInfo: LensID/ActuatorID arrays and LensCoefficients, as D73's CameraSetup.plist has them) only when
		 * ModuleFocusID and ModuleActuatorID are both non-zero; otherwise the older ModuleLensID path, which wants a number
		 * LensID and LensCoefficient and failed (-12783, "value && CFNumber..."). If the IDs match no entry, the ModuleInfo
		 * path is tried again with no module info (the plist's own entry).
		 */
		put(m, "ModuleActuatorID", number_i(1));
		put(m, "ModuleFocusID", number_i(1));
		put(m, "ModuleIntegratorID", number_i(0));     /* (GetFocalLengthParametersFromArrayUsingModuleInfo needs all three) */
		put(m, "ModuleSerialNumberString", CFStringCreateWithCString(NULL, s->camera->sensor == SENSOR_FRONT ? "SWEETFRONT000001" :
		    s->camera->sensor == SENSOR_ULTRA ? "SWEETULTRA000001" : s->camera->sensor == SENSOR_TELE ? "SWEETTELE0000001" : "SWEETBACK0000001", kCFStringEncodingUTF8));
		put(m, "ModuleIDSchemeVersion", number_i(1));
		value = m;
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		value = number_f(torch_level);
	} else if (key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. What it holds matters only for an output whose
		 * colour space is not sRGB (_verifyColorSpacePropertiesForOutputID: returns at once when
		 * the output's colour space is 0), and sRGB is the only one this stream offers, so what
		 * the graph set is given back as it is.
		 */
		/*
		 * Note SWEET: 27.2's _verifyColorSpacePropertiesForAllOutputs compares, for every enabled output, this
		 * dictionary's entry (by output ID) with +[... pixelBufferAttachmentsForColorSpaceProperties:] of the output's
		 * colour space, or failing that its CVImageBufferYCbCrMatrix, ColorPrimaries and TransferFunction one by one;
		 * an empty answer failed the session's start (-12780, BWMultiStreamCameraSourceNode.m:15630). What the graph set
		 * is given back; until it sets anything, each output's BT.709 attachments (the sRGB colour space's, the one
		 * the pictures are made in).
		 */
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			value = CFRetain(s->colour_info);
		} else {
			CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();
			const void *k[3] = { kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey };
			const void *v[3] = { kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_ITU_R_709_2,
				kCVImageBufferYCbCrMatrix_ITU_R_709_2 };

			/*
			 * (TEST 10) The check returns at once for an output in colour space 0 (sRGB); the Camera app's outputs are
			 * not (the iPhone 14 Pro's wide colour: Display P3, colour space properties 1), and the entry must equal
			 * +[BWVideoFormat pixelBufferAttachmentsForColorSpaceProperties:] of it. That is what is answered, asked of
			 * BWVideoFormat itself; BT.709 if it is not there.
			 */
			Class video_format = objc_getClass("BWVideoFormat");
			SEL attachments = sel_registerName("pixelBufferAttachmentsForColorSpaceProperties:");
			CFDictionaryRef p3 = NULL;
			static bool said;

			if (video_format != NULL && class_getClassMethod(video_format, attachments) != NULL) {
				p3 = ((CFDictionaryRef (*)(Class, SEL, int))objc_msgSend)(video_format, attachments, 1);
			}
			if (!said) {
				said = true;
				say_once("stream: colour info answered (Display P3's attachments)", CFSTR("VideoOutputsColorInfo"), p3);
			}
			for (int i = 0; i < OUTPUTS; i++) {
				put(all, output_names[i], p3 != NULL ? CFRetain(p3) : CFDictionaryCreate(NULL, k, v, 3,
				    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
			}
			value = all;
		}
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM_ASKED);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation") || key_is(key, "FlashMode")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

static bool
dict_true(CFDictionaryRef d, const char *name)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	int n = 0;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		return CFBooleanGetValue(v);
	}
	return v != NULL && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberIntType, &n) && n != 0;
}

/*
 * AFWindowParams: what all the windows cover together, as fractions of the frame; none is the middle. 27.2 cuts the place of a tap
 * into up to 4x4 windows (_setupFocusWindowMatrix), so the first alone was its top left sixteenth. af_lock held.
 */
static void
af_window(struct stream *s, CFTypeRef value)
{
	double x0 = 1000, y0 = 1000, x1 = 0, y1 = 0, width, height;
	CFIndex n = value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() ? CFArrayGetCount(value) : 0;

	for (CFIndex i = 0; i < n; i++) {
		CFDictionaryRef w = CFArrayGetValueAtIndex(value, i);

		if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
		    (height = dict_number(w, "height", 0)) <= 0) {
			continue;
		}
		double x = dict_number(w, "hStart", 0), y = dict_number(w, "vStart", 0);

		x0 = x < x0 ? x : x0;
		y0 = y < y0 ? y : y0;
		x1 = x + width > x1 ? x + width : x1;
		y1 = y + height > y1 ? y + height : y1;
	}
	if (x1 <= x0 || y1 <= y0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	width = (x1 - x0) / 1000;
	height = (y1 - y0) / 1000;
	x0 /= 1000;
	y0 /= 1000;
	/* (at least a seventh of the frame each way: a hand does not hold a tenth still, about the middle of what was asked) */
	if (width < 0.15) {
		x0 -= (0.15 - width) / 2;
		width = 0.15;
	}
	if (height < 0.15) {
		y0 -= (0.15 - height) / 2;
		height = 0.15;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			/* Note FE: Camera.app on our iOS build asks for indices past the two formats offered (the S9's 16.5 did
			 * not); refusing (ERR_PARAM) failed its whole session (-12780). The nearest one is taken instead. */
			say("stream: format %lld asked, %ld offered: %ld taken", (long long)i, (long)CFArrayGetCount(s->formats),
			    (long)(i < 0 ? 0 : CFArrayGetCount(s->formats) - 1));
			i = i < 0 ? 0 : CFArrayGetCount(s->formats) - 1;
		}
		s->format_index = (int)i;
		say("stream: format %lld", (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		zoom = zoom < 1 ? 1 : zoom > MAX_ZOOM_ASKED ? MAX_ZOOM_ASKED : zoom;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: zoom %.2fx", zoom);
		}
		s->zoom = (float)zoom;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		s->outputs_set++;
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
				if (out->own != NULL) {         /* sized by the old configuration */
					CVPixelBufferPoolRelease(out->own);
					out->own = NULL;
				}
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				out->handler = h != NULL ? (void *)CFRetain(h) : NULL;
			}
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		/*
		 * Note SWEET (TEST 21): the photograph's processing (NRF, capture type 10) waits for 5 frames and one
		 * came: what was asked is logged in short (arrays as their length and first item, AFWindowParams left
		 * out), and as many frames are given as the longest array in BracketedCaptureOverrides says (one if none).
		 */
		unsigned frames = 1;
		CFDictionaryRef overrides = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ?
		    CFDictionaryGetValue(value, CFSTR("BracketedCaptureOverrides")) : NULL;
		if (overrides != NULL && CFGetTypeID(overrides) == CFDictionaryGetTypeID()) {
			CFIndex n = CFDictionaryGetCount(overrides);
			const void **k = calloc((size_t)n, sizeof(*k)), **v = calloc((size_t)n, sizeof(*v));
			if (k != NULL && v != NULL) {
				CFDictionaryGetKeysAndValues(overrides, k, v);
				for (CFIndex i = 0; i < n; i++) {
					if (CFGetTypeID(v[i]) == CFArrayGetTypeID() && !CFEqual(k[i], CFSTR("AFWindowParams")) &&
					    CFArrayGetCount(v[i]) > (CFIndex)frames && CFArrayGetCount(v[i]) <= 16) {
						frames = (unsigned)CFArrayGetCount(v[i]);
					}
				}
			}
			free(k);
			free(v);
		}
		/*
		 * (TEST 22: what came was UnifiedBracketedCaptureParams, an array of 4 frames' settings, and
		 * PreBracketFrameCaptureParams, one frame before them: the 5 NRF waits for.)
		 */
		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			CFTypeRef ub = CFDictionaryGetValue(value, CFSTR("UnifiedBracketedCaptureParams"));
			CFTypeRef pre = CFDictionaryGetValue(value, CFSTR("PreBracketFrameCaptureParams"));
			unsigned n = (ub != NULL && CFGetTypeID(ub) == CFArrayGetTypeID() ? (unsigned)CFArrayGetCount(ub) : 0) +
			    (pre != NULL ? 1 : 0);
			if (n > frames && n <= 16) {
				frames = n;
			}
		}
		CFTypeRef pre_params = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ?
		    CFDictionaryGetValue(value, CFSTR("PreBracketFrameCaptureParams")) : NULL;
		pthread_mutex_lock(&s->lock);
		/* one asked for while another is being given waits its turn: its frames are counted from its own first */
		bool taken = s->ask_count < sizeof(s->asks) / sizeof(s->asks[0]);
		if (taken) {
			if (s->ask_count == 0) {
				s->still_index = 0;
				s->still_pre = pre_params != NULL;
			}
			s->asks[s->ask_count].frames = frames;
			s->asks[s->ask_count++].pre = pre_params != NULL;
			s->stills_wanted += frames;
		}
		pthread_mutex_unlock(&s->lock);
		if (!taken) {
			say("stream: too many photographs at once: this one is not taken");
			return ERR_UNSUPPORTED;
		}
		say_short("stream: a photograph asked for", value);
		say("stream: the photograph: %u frame%s to give", frames, frames == 1 ? "" : "s");
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * 27.2's focus (FigImageControl_Focus, with the D73's tuning: MatrixFocus, UseFocusNow): AFWindowParams, an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame, then FocusNow, a dictionary: LockAfterFocus
		 * true for a tap (LockAFNow follows a frame later, with the search still under way) and false for the continuous kind
		 * (at the start, and once the scene of a tap has changed), and a CommandID it wants back in the frames' metadata
		 * once the search is done: until then no other focus is asked for. A lens position from an app (setFocusModeLocked-
		 * WithLensPosition:) is ManualFocusNow: 0 (the furthest) to 255, or { CommandID, FocusPosition }.
		 */
		CFDictionaryRef d = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? value : NULL;
		int command = d != NULL ? (int)dict_number(d, "CommandID", 0) : 0;

		if (!key_is(key, "AFWindowParams")) {
			say_value("stream: focus:", key, value);
		}
		pthread_mutex_lock(&s->af_lock);
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "ManualFocusNow")) {
			double position = -1;

			if (d != NULL) {
				position = dict_number(d, "FocusPosition", -1);
			} else if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
				CFNumberGetValue(value, kCFNumberDoubleType, &position);
			}
			if (position >= 0) {
				s->af_position = position > 255 ? 255 : (int)position;
				s->af_command = command;
				s->af_locked = true;
				s->af_now = false;
			}
		} else if (!key_is(key, "AutoFocusMode")) {
			s->af_whole = d != NULL && key_is(key, "FocusNow") ? dict_true(d, "LockAfterFocus") : !key_is(key, "ContinuousAutoFocusNow");
			s->af_locked = s->af_whole && key_is(key, "FocusNow");
			s->af_command = command;
			s->af_position = -1;
			s->af_now = true;
		}
		pthread_mutex_unlock(&s->af_lock);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/*
 * The flashlight: TorchLevel (0 to 1) as thousandths, with our pid, in the state of a notification: this process's sandbox keeps it
 * from the LEDs, jb/torchd.c drives them.
 */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	static int token = -1;
	float level = 0;
	uint32_t thousandths, r = 0;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	pthread_mutex_lock(&s->lock);
	torch_level = level;
	if (token < 0) {
		r = notify_register_check("org.relish.torch", &token);
	}
	if (r == NOTIFY_STATUS_OK) {
		r = notify_set_state(token, (uint64_t)getpid() << 32 | thousandths);
	}
	if (r == NOTIFY_STATUS_OK) {
		r = notify_post("org.relish.torch");
	}
	pthread_mutex_unlock(&s->lock);
	say("the flashlight at %u of 1000%s", thousandths, r == NOTIFY_STATUS_OK ? "" : " NOT TAKEN (notify)");
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct hakios_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	uint8_t *y8, *uv8;              /* pf20: the 8-bit picture first, then packed into the buffer (pack_pf20) */
	size_t row8;
};

/*
 * Note SWEET (TEST 19): the photograph's buffers (the still output) are pf20: 4:2:0 in two planes, 10 bits a sample,
 * three samples to a little-endian 32-bit word (bits 0-9, 10-19, 20-29; 30-31 unused), so 2352 samples a row take
 * 3136 bytes (the rows logged on the phone); the second plane is Cb, Cr interleaved, the same way.
 */
/* Note SWEET (TEST 25): xf20/x420, 10 bits in the top of each little-endian 16-bit sample */
static void
pack_x420_row(const uint8_t *in, uint8_t *out, size_t samples)
{
	uint16_t *w = (uint16_t *)out;

	for (size_t i = 0; i < samples; i++) {
		w[i] = (uint16_t)(((uint32_t)in[i] << 2 | in[i] >> 6) << 6);
	}
}

static void
pack_pf20_row(const uint8_t *in, uint8_t *out, size_t samples)
{
	uint32_t *w = (uint32_t *)out;
	size_t i = 0;

	for (; i + 3 <= samples; i += 3) {
		uint32_t a = (uint32_t)in[i] << 2 | in[i] >> 6, b = (uint32_t)in[i + 1] << 2 | in[i + 1] >> 6,
		    c = (uint32_t)in[i + 2] << 2 | in[i + 2] >> 6;
		*w++ = a | b << 10 | c << 20;
	}
	if (i < samples) {
		uint32_t word = 0;
		for (int k = 0; i < samples; i++, k++) {
			word |= ((uint32_t)in[i] << 2 | in[i] >> 6) << (10 * k);
		}
		*w = word;
	}
}

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->format == PF_BGRA) {
		isp_render_bgra(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->format == PF_PF20 || j->format == PF_XF20 || j->format == PF_X420) {
		void (*pack)(const uint8_t *, uint8_t *, size_t) = j->format == PF_PF20 ? pack_pf20_row : pack_x420_row;
		isp_render_still_nv12(j->isp, j->f, j->raw, j->y8, j->row8, j->uv8, j->row8, j->width, j->height, first, end,
		    j->format == PF_X420);
		uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);
		size_t yr = CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), uvr = CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1);
		for (uint32_t r = first; r < end; r++) {
			pack(j->y8 + (size_t)r * j->row8, y + (size_t)r * yr, j->width);
		}
		for (uint32_t r = first / 2; r < (end + 1) / 2; r++) {
			pack(j->uv8 + (size_t)r * j->row8, uv + (size_t)r * uvr, j->width & ~1u);
		}
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		isp_render_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V);
	}
}

/* Note FE: the cells pass and the scaling pass of the moving picture */
struct cells_job {
	struct render_job *job;
	uint8_t *cells;
	uint32_t cw, ch;
};

static void
cells_piece(void *context, size_t i)
{
	struct cells_job *c = context;
	uint32_t rows = (c->ch + c->job->pieces - 1) / c->job->pieces;

	isp_render_cells(c->job->isp, c->job->f, c->job->raw, c->cells, c->cw, c->ch, (uint32_t)i * rows, (uint32_t)(i + 1) * rows);
}

static void
scale_piece(void *context, size_t i)
{
	struct cells_job *c = context;
	struct render_job *j = c->job;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = ((uint32_t)i * rows) & ~1u,
	    end = i + 1 == j->pieces ? j->height : (first + rows + 1) & ~1u;

	first = ((uint32_t)i * rows) & ~1u;
	end = i + 1 == j->pieces ? j->height : (((uint32_t)i + 1) * rows) & ~1u;
	isp_render_nv12_from_cells(c->cells, c->cw, c->ch, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
	    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
	    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
}

/*
 * 2026-12-24 (relish, 7T Pro 5G): the photograph's output came without a pool (the photonic engine, which sizes it, did not get
 * its GPU programs), and nothing was given. One of our own then, of the size and format the configuration names.
 */
static CVPixelBufferPoolRef
own_pool(struct output *out)
{
	static const char *const names[3] = { "Width", "Height", "PixelFormat" };
	int v[3] = { 0, 0, 0 };

	if (out->own != NULL) {
		return out->own;
	}
	for (int i = 0; i < 3; i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
		CFTypeRef n = CFDictionaryGetValue(out->config, k);
		if (n != NULL && CFGetTypeID(n) == CFNumberGetTypeID()) {
			CFNumberGetValue(n, kCFNumberIntType, &v[i]);
		}
		CFRelease(k);
	}
	/* (the back camera's configuration came without them: 4:3 as the graph asked for before, a cell a pixel or so) */
	if (v[0] <= 0 || v[1] <= 0) {
		v[0] = out->width;
		v[1] = out->height;
	}
	if (v[2] == 0) {
		v[2] = PF_420F;
	}
	if (v[0] <= 0 || v[1] <= 0) {
		return NULL;
	}
	CFMutableDictionaryRef a = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFStringRef keys[3] = { kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey };
	for (int i = 0; i < 3; i++) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &v[i]);
		CFDictionarySetValue(a, keys[i], n);
		CFRelease(n);
	}
	CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, none);
	CVReturn r = CVPixelBufferPoolCreate(NULL, NULL, a, &out->own);
	CFRelease(none);
	CFRelease(a);
	say("%s: no pool of the graph's: one of our own, %dx%d (%d)", out->name, v[0], v[1], r);
	return r == kCVReturnSuccess ? out->own : NULL;
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL && strcmp(out->name, "StillImage") == 0) {
		pool = own_pool(out);
	}
	if (pool == NULL) {
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	/*
	 * Note FE: a ceiling on the pool. Without one the pool made a new IOSurface for every frame the graph never gave
	 * back and mediaserverd grew to 1 GB in seconds ("low swap: killing largest compressed process ... mediaserverd",
	 * cam-app12). At the ceiling the frame is not given (counted as refused below) instead.
	 */
	static CFDictionaryRef aux;
	if (aux == NULL) {
		int ceiling = HELD + 6;
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &ceiling);
		const void *k[] = { kCVPixelBufferPoolAllocationThresholdKey }, *v[] = { n };
		aux = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFRelease(n);
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, aux, &pb) != kCVReturnSuccess &&
	    i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

/*
 * Note SWEET: the preview's own pictures come out of the graph's scale-and-rotate (VTPixelTransfer -> the 2D scaler,
 * AppleM2ScalerCSCDriver, our kernel's CPU stand-in, which does not do 420f to 420f): all zeros, a green screen.
 * Until the kernel's scaler does, capture_hooks.c draws the preview's buffers itself from the newest of these.
 */
static pthread_mutex_t latest_lock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferRef latest_picture;
static bool latest_front;

CVPixelBufferRef sweet_camera_latest_picture(bool *front);

CVPixelBufferRef
sweet_camera_latest_picture(bool *front)
{
	CVPixelBufferRef pb;

	pthread_mutex_lock(&latest_lock);
	pb = latest_picture != NULL ? CVPixelBufferRetain(latest_picture) : NULL;
	if (front != NULL) {
		*front = latest_front;
	}
	pthread_mutex_unlock(&latest_lock);
	return pb;
}

/*
 * The preview's pictures (relish, 2026-12-25): the graph's Preview Scaler is replaced by capture_hooks.c, whose picture is the newest
 * one of these. The size is the hook's: from its first call on one is drawn by the GPU with every frame, in the same go.
 */
static struct {
	size_t width, height;
	OSType format;
	CVPixelBufferPoolRef pool;
	CVPixelBufferRef newest;
} preview;                              /* latest_lock held */

CVPixelBufferRef
sweet_camera_take_preview(size_t width, size_t height, OSType format)
{
	CVPixelBufferRef pb = NULL;

	pthread_mutex_lock(&latest_lock);
	if (width != preview.width || height != preview.height || format != preview.format) {
		preview.width = width;
		preview.height = height;
		preview.format = format;
		CVPixelBufferPoolRelease(preview.pool);
		preview.pool = NULL;
		CVPixelBufferRelease(preview.newest);
		preview.newest = NULL;
	} else if (preview.newest != NULL) {
		pb = CVPixelBufferRetain(preview.newest);
	}
	pthread_mutex_unlock(&latest_lock);
	return pb;
}

/* a buffer for the next one, NULL: none wanted yet, or none to spare */
static CVPixelBufferRef
preview_buffer(void)
{
	CVPixelBufferRef pb = NULL;

	pthread_mutex_lock(&latest_lock);
	if (preview.width != 0 && preview.pool == NULL) {
		CFMutableDictionaryRef a = (CFMutableDictionaryRef)new_dict(), none = (CFMutableDictionaryRef)new_dict();

		put(a, "Width", number_i((int)preview.width));
		put(a, "Height", number_i((int)preview.height));
		put(a, "PixelFormatType", number_i((int)preview.format));
		CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, none);
		CFRelease(none);
		CVReturn r = CVPixelBufferPoolCreate(NULL, NULL, a, &preview.pool);
		CFRelease(a);
		say("the preview's pictures: %zux%zu, drawn with the camera's (%d)", preview.width, preview.height, r);
		if (r != kCVReturnSuccess) {
			preview.pool = NULL;
		}
	}
	if (preview.pool != NULL && CVPixelBufferPoolCreatePixelBuffer(NULL, preview.pool, &pb) != kCVReturnSuccess) {
		pb = NULL;
	}
	pthread_mutex_unlock(&latest_lock);
	return pb;
}

/* the newest one now: `pb` (NULL: none, the hook draws its own) */
static void
preview_done(CVPixelBufferRef pb)
{
	pthread_mutex_lock(&latest_lock);
	CVPixelBufferRelease(preview.newest);
	/* (the size may have changed meanwhile) */
	preview.newest = pb != NULL && CVPixelBufferGetWidth(pb) == preview.width && CVPixelBufferGetHeight(pb) == preview.height &&
	    CVPixelBufferGetPixelFormatType(pb) == preview.format ? CVPixelBufferRetain(pb) : NULL;
	pthread_mutex_unlock(&latest_lock);
}

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

struct af_state {
	bool            searching;
	int             position;       /* 0 (the furthest) to 255 */
	int             command;        /* the last CommandID done */
};

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *st, CFStringRef port,
    const struct af_state *focus)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(f->time), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	/*
	 * What FigImageControl_Focus goes by on every frame: AFStatus 2 while the lens searches, 4 once it is in focus (it asks for
	 * no continuous focus before it has seen 4, and tells the app that a focus is done, and takes the next tap, only when it
	 * is not 2 any more); all of AFStable, FocusPeakSumArray and FocusNowCommandID have to be there for that, as numbers.
	 * The peak sums are what it watches to ask for another focus when they change: ours are always the same, as af_frame()
	 * watches the picture itself. CurrentFocusPosition: 0 (the furthest) to 255, lensPosition 1 to 0.
	 */
	static CFArrayRef peaks;
	if (peaks == NULL) {
		CFNumberRef one = number_i(1000);
		const void *v[16];

		for (int i = 0; i < 16; i++) {
			v[i] = one;
		}
		peaks = CFArrayCreate(NULL, v, 16, &kCFTypeArrayCallBacks);
		CFRelease(one);
	}
	md_put(m, MD_AF_STATUS, number_i(focus->searching ? 2 : 4));
	md_put(m, MD_AF_STABLE, number_i(focus->searching ? 0 : 1));
	md_put(m, MD_FOCUS_PEAKS, CFRetain(peaks));
	md_put(m, MD_FOCUS_POSITION, number_i(focus->position));
	md_put(m, MD_FOCUS_COMMAND, number_i(focus->command));
	md_put(m, MD_FOCUSING, number_i(0));
	md_put(m, MD_AE_STABLE, number_i(1));   /* (a number: a boolean is not taken for one there) */
	md_put(m, MD_AE_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, number_i(1));
	md_put(m, MD_AWB_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(kCFBooleanFalse));
	/*
	 * The zoom the picture was made with, all of it, whichever lens did a part (2026-12-26): the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(isp->zoom_asked));
	return m;
}

/*
 * Note SWEET (TEST 23): a photograph's frames, told apart. The still image coordinator
 * (BWAddStillImageCaptureFrameMetadataToSampleBuffer) takes each frame's place from the stream metadata's
 * BracketedCaptureSequenceNumber (1.. for the bracket) and PreBracketingFrame; without them every frame was taken
 * for an error-recovery frame (flags 0x20) and NRF skipped all five ("_cntBracketSampleBuffers > 0"). NRF's single
 * image path wants TotalSensorCropRect too (GreenGhostV3).
 */
static CFStringRef
fig_key(const char *symbol, CFStringRef fallback)
{
	CFStringRef *k = dlsym(RTLD_DEFAULT, symbol);

	return k != NULL && *k != NULL ? *k : fallback;
}

static void
still_frame_metadata(struct stream *s, CFMutableDictionaryRef m, uint32_t width, uint32_t height)
{
	bool pre = s->still_pre && s->still_index == 0;
	int64_t sequence = s->still_pre ? (int64_t)s->still_index : (int64_t)s->still_index + 1;
	CFNumberRef n = number_i(sequence);

	CFDictionarySetValue(m, fig_key("kFigCaptureStreamMetadata_BracketedCaptureSequenceNumber",
	    CFSTR("BracketedCaptureSequenceNumber")), n);
	CFRelease(n);
	CFDictionarySetValue(m, fig_key("kFigCaptureStreamMetadata_PreBracketingFrame", CFSTR("PreBracketingFrame")),
	    pre ? kCFBooleanTrue : kCFBooleanFalse);

	CFMutableDictionaryRef rect = CFDictionaryCreateMutable(NULL, 4, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFNumberRef x = number_f(0), y = number_f(0), w = number_f(width), h = number_f(height);
	CFDictionarySetValue(rect, CFSTR("X"), x);
	CFDictionarySetValue(rect, CFSTR("Y"), y);
	CFDictionarySetValue(rect, CFSTR("Width"), w);
	CFDictionarySetValue(rect, CFSTR("Height"), h);
	CFRelease(x);
	CFRelease(y);
	CFRelease(w);
	CFRelease(h);
	CFStringRef crop = fig_key("kFigCaptureStreamMetadata_TotalSensorCropRect", NULL);
	if (crop != NULL) {
		CFDictionarySetValue(m, crop, rect);
	}
	CFRelease(rect);
	say("StillImage: frame %u of the photograph: sequence %lld%s%s", s->still_index, (long long)sequence,
	    pre ? ", the pre-bracket frame" : "", crop != NULL ? "" : " (no TotalSensorCropRect key)");
}

/* a finished picture (unlocked; its reference is taken) with its metadata to the graph */
static void
give(struct stream *s, struct output *out, CVPixelBufferRef pb, uint64_t time, CFDictionaryRef metadata)
{
	uint32_t pf = CVPixelBufferGetPixelFormatType(pb), width = (uint32_t)CVPixelBufferGetWidth(pb),
	    height = (uint32_t)CVPixelBufferGetHeight(pb);

	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
	    kCVAttachmentMode_ShouldPropagate);

	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		/*
		 * Note SWEET (TEST 24): the sensor's ID, a number (FigCaptureCameraParameters sensorIDStringFromMetadata: takes
		 * its intValue). NRF's UBProcessorV3 requestTuningParametersIfNeeded:cfp: looks its tuning up by it and gave -1
		 * without ("UBProcessorV3.m:1676"). The D73's: 0x0803 the back camera, 0x0714 the front (CameraSetup.plist).
		 */
		CFNumberRef sensor_id = number_i(s->camera->sensor_id);
		CFDictionarySetValue(m, fig_key("kFigCaptureStreamMetadata_SensorID", CFSTR("SensorID")), sensor_id);
		CFRelease(sensor_id);
		if (strcmp(out->name, "StillImage") == 0) {
			still_frame_metadata(s, m, width, height);
			/* for capture_hooks.c photonic_render: which of the photograph's frames is the picture */
			CVBufferSetAttachment(pb, CFSTR("SweetStillPicture"),
			    still_is_picture(s) ? kCFBooleanTrue : kCFBooleanFalse, kCVAttachmentMode_ShouldNotPropagate);
		}

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}

	CMTime pts = CMClockMakeHostTimeFromSystemUnits(time);

	/* Note SWEET: the newest moving picture, for the preview fill (capture_hooks.c, sweet_camera_latest_picture) */
	if (strcmp(out->name, "PrimaryScaler") == 0) {
		pthread_mutex_lock(&latest_lock);
		if (latest_picture != NULL) {
			CVPixelBufferRelease(latest_picture);
		}
		latest_picture = CVPixelBufferRetain(pb);
		latest_front = s->camera->sensor == SENSOR_FRONT;
		pthread_mutex_unlock(&latest_lock);
	}
	((pixel_buffer_handler)out->handler)(pb, pts);
	/*
	 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
	 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
	 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
	 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
	 * torn across. Kept, they make the pool take others. (One kept was not enough.)
	 */
	if (strcmp(out->name, "StillImage") != 0) {
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
	} else {
		CVPixelBufferRelease(pb);
	}
	if (out->delivered++ == 0) {
		say("%s: the first picture given (%ux%u %c%c%c%c)", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255);
	}
}

static void
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata)
{
	uint32_t pf, width, height;

	if (strcmp(out->name, "StillImage") == 0) {
		out->width = s->camera->sensor == SENSOR_FRONT ? 2112 : 2352;
		out->height = s->camera->sensor == SENSOR_FRONT ? 1584 : 1764;
	}
	CVPixelBufferRef pb = output_buffer(out);
	if (pb == NULL) {
		return;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA &&
	    !((pf == PF_PF20 || pf == PF_XF20 || pf == PF_X420) && strcmp(out->name, "StillImage") == 0))) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
			/* Note SWEET (TEST 18): the buffer's layout, for a format to be written later (the photograph's pf20) */
			size_t planes = CVPixelBufferGetPlaneCount(pb);
			IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
			say("%s: %zu planes, %zu bytes a row (0 plane), surface %u of %zu bytes, %s", out->name, planes,
			    planes ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb),
			    surface ? IOSurfaceGetID(surface) : 0, surface ? IOSurfaceGetAllocSize(surface) : 0,
			    CVPixelBufferIsPlanar(pb) ? "planar" : "not planar");
			for (size_t i = 0; i < planes; i++) {
				say("%s: plane %zu: %zu x %zu, %zu bytes a row, at +%zu", out->name, i, CVPixelBufferGetWidthOfPlane(pb, i),
				    CVPixelBufferGetHeightOfPlane(pb, i), CVPixelBufferGetBytesPerRowOfPlane(pb, i),
				    surface ? (size_t)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, i) - (uintptr_t)IOSurfaceGetBaseAddress(surface)) : 0);
			}
			CFDictionaryRef desc = CVPixelFormatDescriptionCreateWithPixelFormatType(NULL, pf);
			if (desc != NULL) {
				CFStringRef text = CFCopyDescription(desc);
				char buf[2048] = "";
				if (text != NULL) {
					CFStringGetCString(text, buf, sizeof(buf), kCFStringEncodingUTF8);
					CFRelease(text);
				}
				for (char *c = buf; *c; c++) {
					if (*c == '\n') {
						*c = ' ';
					}
				}
				say("%s: the format: %s", out->name, buf);
				CFRelease(desc);
			}
		}
		CVPixelBufferRelease(pb);
		return;
	}
	CVPixelBufferLockBaseAddress(pb, 0);

	struct render_job job = { isp, f, raw, pb, pf, width, height, 8, strcmp(out->name, "StillImage") == 0 && pf != PF_BGRA,
		NULL, NULL, 0 };
	uint8_t *picture8 = NULL;

	if (pf == PF_PF20 || pf == PF_XF20 || pf == PF_X420) {
		job.row8 = ((size_t)width + 63) & ~(size_t)63;
		picture8 = malloc(job.row8 * (height + (height + 1) / 2));
		if (picture8 == NULL) {
			say("%s: no memory for the 8-bit picture (%ux%u)", out->name, width, height);
			CVPixelBufferUnlockBaseAddress(pb, 0);
			CVPixelBufferRelease(pb);
			return;
		}
		job.y8 = picture8;
		job.uv8 = picture8 + job.row8 * height;
	}
	uint64_t began = mach_absolute_time();
	bool spare = job.still && !still_is_picture(s);        /* never seen (photonic_render leaves it out): not drawn, 150 ms each */

	uint32_t cw = 0, ch = 0;
	if (!job.still && pf != PF_BGRA) {
		isp_cell_size(isp, f, width, height, &cw, &ch);
	}
	if (spare) {
		/* given for the count of frames only */
	} else if (cw != 0 && cw < width && ch < height) {
		/* Note FE: the cells once, then scaled (see isp_render_nv12_from_cells) */
		static uint8_t *cells;
		static size_t cells_size;
		size_t need = (size_t)cw * ch * 3;
		if (need > cells_size) {
			free(cells);
			cells = malloc(need);
			cells_size = cells != NULL ? need : 0;
		}
		if (cells != NULL) {
			struct cells_job cj = { &job, cells, cw, ch };
			dispatch_apply_f(job.pieces, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &cj, cells_piece);
			dispatch_apply_f(job.pieces, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &cj, scale_piece);
		} else {
			dispatch_apply_f(job.pieces, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);
		}
	} else {
		dispatch_apply_f(job.pieces, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);
	}
	if (job.still && !spare) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		say("%s: %ux%u %c%c%c%c made of every pixel in %.0f ms", out->name, width, height, pf >> 24, pf >> 16 & 255,
		    pf >> 8 & 255, pf & 255, (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
		if (pf == PF_PF20) {
			const uint8_t *y8 = picture8 + job.row8 * (height / 2) + width / 2;
			const uint32_t *w = (const uint32_t *)((const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) +
			    CVPixelBufferGetBytesPerRowOfPlane(pb, 0) * (height / 2)) + width / 6;
			say("%s: pf20 the middle: 8-bit %02x %02x %02x, packed %08x (%03x %03x %03x)", out->name, y8[0], y8[1], y8[2],
			    w[0], w[0] & 1023, w[0] >> 10 & 1023, w[0] >> 20 & 1023);
		}
	}
	free(picture8);
	if (!spare && out->delivered < 3 && CVPixelBufferIsPlanar(pb)) {
		/* Note FE (green preview): what this side wrote, plane by plane */
		for (size_t p = 0; p < CVPixelBufferGetPlaneCount(pb) && p < 2; p++) {
			const uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(pb, p);
			size_t r = CVPixelBufferGetBytesPerRowOfPlane(pb, p), h = CVPixelBufferGetHeightOfPlane(pb, p),
			    w = CVPixelBufferGetWidthOfPlane(pb, p);
			const uint8_t *m = b && r ? b + r * (h / 2) + w / 2 * (p ? 2 : 1) : NULL;
			say("%s: wrote plane %zu: %zu x %zu, row %zu, at +%td; the middle %02x %02x %02x %02x %02x %02x %02x %02x",
			    out->name, p, w, h, r, b ? b - (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) : -1,
			    m ? m[0] : 0, m ? m[1] : 0, m ? m[2] : 0, m ? m[3] : 0, m ? m[4] : 0, m ? m[5] : 0, m ? m[6] : 0,
			    m ? m[7] : 0);
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	if (!job.still && out == &s->out[0]) {
		preview_done(NULL);
	}
	give(s, out, pb, f->time, metadata);
}

/*
 * The frames the GPU draws (relish, 2026-12-25). The worker reads and measures a frame, hands its pictures and the preview's to the
 * GPU in one go (gpu_begin) and reads the next one; the giver waits for each in turn and gives them to the graph. Before, the worker
 * waited for each picture by itself behind the window server's own work on the GPU, and the next frame waited for all of them.
 */
struct shot {
	bool            busy;           /* the GPU's or the giver's: its frame's memory is not to be written */
	void            *job;
	struct output   *out[SWEET_GPU_PICTURES];
	CVPixelBufferRef pb[SWEET_GPU_PICTURES], preview;
	unsigned        pictures, outputs_set;
	uint64_t        time, began;
	CFDictionaryRef metadata;
};

/* the frame kept if it is the sharpest since the photograph was asked for */
#define STILL_WAIT      3               /* frames looked at before the photograph's first is given */

static void
still_keep(struct stream *s, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	static const float middle[4] = { 0.25f, 0.25f, 0.75f, 0.75f };
	size_t bytes = (size_t)f->header_bytes + (size_t)f->stride * f->height;
	float sharp[3];

	isp_sharpness(f, raw, middle, 2, sharp, NULL);
	s->best_seen++;
	if (sharp[0] <= s->best_sharp) {
		return;
	}
	if (s->best_room < bytes) {
		free(s->best);
		s->best = malloc(bytes);
		s->best_room = s->best != NULL ? bytes : 0;
	}
	if (s->best != NULL) {
		memcpy(s->best, f, bytes);
		s->best_sharp = sharp[0];
	}
}

struct shots {
	struct stream   *s;
	pthread_t       giver;
	bool            started, stop;
	pthread_mutex_t lock;           /* (never while taking the stream's) */
	pthread_cond_t  changed;
	struct shot     shot[SWEET_GPU_FRAMES];
	unsigned        next;           /* the giver's: the frame memory the next picture must come in, after a change of lens too */
	uint64_t        waited;         /* from the frames' begin to their end, over `done' of them */
	unsigned        done;
};

static void
shot_drop(struct shot *t)
{
	for (unsigned i = 0; i < t->pictures; i++) {
		if (t->pb[i] != NULL) {
			CVPixelBufferUnlockBaseAddress(t->pb[i], 0);
			CVPixelBufferRelease(t->pb[i]);
		}
	}
	if (t->preview != NULL) {
		CVPixelBufferUnlockBaseAddress(t->preview, 0);
		CVPixelBufferRelease(t->preview);
	}
	if (t->metadata != NULL) {
		CFRelease(t->metadata);
	}
	memset(t, 0, sizeof(*t));
}

static void *
giver(void *context)
{
	struct shots *g = context;
	struct stream *s = g->s;

	pthread_setname_np("hakios-camera-give");
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	for (;;) {
		struct shot *t = &g->shot[g->next];

		pthread_mutex_lock(&g->lock);
		while (!t->busy && !g->stop) {
			pthread_cond_wait(&g->changed, &g->lock);
		}
		bool busy = t->busy;
		pthread_mutex_unlock(&g->lock);
		if (!busy) {
			return NULL;
		}
		bool drawn = sweet_gpu_end(t->job);
		uint64_t took = mach_absolute_time() - t->began;

		if (t->preview != NULL) {
			CVPixelBufferUnlockBaseAddress(t->preview, 0);
			preview_done(drawn ? t->preview : NULL);
			CVPixelBufferRelease(t->preview);
			t->preview = NULL;
		}
		pthread_mutex_lock(&s->lock);
		for (unsigned i = 0; i < t->pictures && drawn; i++) {
			struct output *out = t->out[i];

			/* (not to a graph that has stopped or been set up anew meanwhile) */
			if (s->graph_running && s->outputs_set == t->outputs_set && out->handler != NULL) {
				CVPixelBufferUnlockBaseAddress(t->pb[i], 0);
				give(s, out, t->pb[i], t->time, t->metadata);
				t->pb[i] = NULL;
			}
		}
		pthread_mutex_unlock(&s->lock);
		pthread_mutex_lock(&g->lock);
		shot_drop(t);
		g->waited += took;
		g->done++;
		g->next = (g->next + 1) % SWEET_GPU_FRAMES;     /* (before anybody is told: worker() begins there with another lens) */
		pthread_cond_broadcast(&g->changed);
		pthread_mutex_unlock(&g->lock);
	}
}

/* waits till the frame memory `which` is free, or (which < 0) all of it */
static void
shots_wait(struct shots *g, int which)
{
	pthread_mutex_lock(&g->lock);
	for (int i = 0; i < SWEET_GPU_FRAMES; i++) {
		while ((which < 0 || which == i) && g->shot[i].busy) {
			pthread_cond_wait(&g->changed, &g->lock);
		}
	}
	pthread_mutex_unlock(&g->lock);
}

static bool
moving_wanted(const struct stream *s, int i)
{
	return i < SWEET_GPU_PICTURES && s->out[i].handler != NULL && s->out[i].config != NULL && (s->out[i].enabled || i == 0);
}

/*
 * The moving pictures of the frame in memory `which` to the GPU; the stream's lock held. GPU_NOT: it does not take them, and
 * nothing has been given (shots_wait() first, then deliver(): the pictures stay in their order).
 */
enum gpu_took { GPU_NOT, GPU_NOTHING, GPU_TOOK };

static enum gpu_took
gpu_begin(struct stream *s, struct shots *g, unsigned which, const struct isp *isp, const struct hakios_camera_frame *f,
    CFDictionaryRef metadata)
{
	struct shot t = { 0 };
	struct sweet_gpu_work work = { 0 };

	if (!g->started) {
		return GPU_NOT;
	}
	for (int i = 0; i < SWEET_GPU_PICTURES; i++) {
		CVPixelBufferRef pb = moving_wanted(s, i) ? output_buffer(&s->out[i]) : NULL;

		if (pb != NULL) {
			CVPixelBufferLockBaseAddress(pb, 0);
			/* the second scaler's picture only feeds the Preview Scaler, whose picture is ours (sweet_camera_take_preview) */
			work.rough[t.pictures] = i != 0;
			work.to[t.pictures] = pb;
			t.out[t.pictures] = &s->out[i];
			t.pb[t.pictures++] = pb;
		}
	}
	if (t.pictures == 0) {
		return GPU_NOTHING;     /* (the graph still has all its buffers) */
	}
	work.pictures = t.pictures;
	work.front = s->camera->sensor == SENSOR_FRONT;
	if (t.out[0] == &s->out[0] && (t.preview = preview_buffer()) != NULL) {
		CVPixelBufferLockBaseAddress(t.preview, 0);
		work.preview = t.preview;
	}
	t.outputs_set = s->outputs_set;
	t.time = f->time;
	t.metadata = metadata != NULL ? CFRetain(metadata) : NULL;
	t.began = mach_absolute_time();
	t.job = sweet_gpu_begin(isp, f, which, &work);
	if (t.job == NULL) {
		shot_drop(&t);
		return GPU_NOT;
	}
	t.busy = true;
	pthread_mutex_lock(&g->lock);
	g->shot[which] = t;
	pthread_cond_broadcast(&g->changed);
	pthread_mutex_unlock(&g->lock);
	return GPU_TOOK;
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct hakios_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not HAKIOS_CAMERA_NO_FOCUS: the main camera's): by
 * contrast, as there is nothing else to go by -- the sensor's phase-detection pixels are not read.
 *
 * The lens is wide open (f/1.6): fine detail is sharp over a few dozen of its positions only, and everywhere else the finest contrast
 * is flat, so steps that cover the travel in a second go past it unseen. So coarse to fine (2026-12-25), each measurement at three
 * finenesses at once (isp_sharpness), a coarser one's curve being wider:
 *
 * AF_SWEEP   the whole travel in steps of AF_SWEEP_STEP by the coarsest: a tap's, the first of a session, and the continuous kind's
 *            when the climb from where the lens is finds no clear top there;
 * AF_CLIMB   from a place, its two neighbours measured, and on towards the sharper side until the sharpest place has a less sharp one
 *            on either side: twice, by the middle fineness and then by the finest;
 * AF_SETTLE  the top of the curve through those three places, and there the lens stays (AF_WATCH).
 *
 * A place counts only in a frame whose window began to be exposed after the lens had come to rest there (af_rested): at 30 frames a
 * second the second frame after the move is still partly the move's.
 *
 * The lens is never thrown across its travel: AF_STEP at a time, two a frame (Android's steps are about 100).
 *
 * In focus (AF_WATCH) it stays until the window has been a good deal less sharp (or sharper: something else is there now) or
 * quite differently lit for a third of a second, and then until the picture has kept still for a few frames (AF_STEADY): no
 * searching while the phone is being moved. The main camera's focus pixels (camera_pd.c, relish 2026-12-26) say where to go without a
 * search, once a few have taught how far the lens moves their shift: AF_PHASE goes there, looks again, and the finest climb ends it. They
 * also say whether a picture that looks different is out of focus at all (af_drifted). After a tap or a position given it stays whatever happens, until 27.2 sees that the
 * scene has changed (SubjectAreaChanged) and asks for the continuous kind again.
 */
enum { AF_WATCH, AF_STEADY, AF_SWEEP, AF_CLIMB, AF_SETTLE, AF_PHASE, AF_OIS };
#define PHASE_SAME      25              /* ... still in focus, whatever the sharpness says */
#define PHASE_OFF       45              /* ... out of focus */
#define PHASE_STEP      40              /* ... so near that the lens goes there in one step, with no other look on the way */
#define AF_FLAT         0.010f          /* the coarsest sharpness of a picture with nothing in it to focus on */
#define PHASE_FILE      "/var/tmp/sweetcam.pd"
static struct pd_module pd_module;
/* how far from where they sent the lens the sharpest place then was, usually (steps), from pd_errors searches */
static float pd_error;
static unsigned pd_errors;
/* the furthest and the nearest focus: of the motor's 0 to 1023 Android's Camera uses 97 to 1000 on the 7 Pro (its LC898217XC) */
#define AF_NEAR         40
#define AF_FAR          1000
#define AF_STEP         80
#define AF_SWEEP_STEP   64
#define AF_REST_MS      30              /* from the last step to rest; the sweep, whose steps are coarse, looks earlier (not at its first place, a long way off) */
#define AF_SWEEP_REST_MS 10
#define AF_PLACES       24

/*
 * The stabilizer (relish, 2026-12-25: the main camera's pictures were blurred at the sharpest place, the front's, which has none, were
 * not). After the first focus the same place is looked at with it on and off by turns, OIS_TURNS times OIS_FRAMES frames each, and
 * the way that is sharper is kept while this process lives. On unless off is clearly better.
 */
#define OIS_TURNS       6
#define OIS_FRAMES      5
static int ois_choice = -1;             /* 1 on, 0 off, -1 not looked at yet */

static const uint32_t af_climb_step[2] = { 12, 30 };    /* by the finest, by the middle one */

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	uint64_t        moved;          /* when it last was (mach_absolute_time) */
	unsigned        waited;         /* frames since */
	bool            looked;         /* a frame measured at this place */
	int             fine;           /* the search's fineness now: 2 the coarsest (the sweep's), 0 the finest */
	int             way;            /* the sweep's: +1 nearer, -1 further */
	unsigned        worse;          /* its steps in a row far less sharp than the sharpest */
	uint32_t        start;
	struct { uint32_t at; float sharpness; } place[AF_PLACES];      /* this stage's measurements */
	unsigned        places, best;
	unsigned        block;          /* the finest blocks isp_sharpness looks at: the same through a search and the watch after it */
	float           sharpness, level;       /* in focus: the window's, to watch (0: never focused) ... */
	float           coarse;                 /* ... and by the coarsest fineness: in the dark the finest is mostly noise */
	float           last_coarse, last_level;
	unsigned        unlike, steady, restless, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            whole;          /* ... over the whole travel */
	bool            swept;          /* this search has been */
	unsigned        again;          /* its climbs begun anew: what was sharp was not when the lens came back to it */
	uint64_t        frame, focused, began;  /* frames seen; the ones the last search ended and began at */
	float           top_sharpness[3], sum_level;
	unsigned        measured;
	float           contrast;       /* the sweep's */
	char            curve[400];     /* the places and their sharpness (thousandths), for the log */
	int             command, done;  /* the CommandID under way, and the last one done */
	float           window[4];
	bool            locked;
	unsigned        turn, turn_frames;      /* AF_OIS */
	float           ois[2][OIS_TURNS * OIS_FRAMES];
	unsigned        ois_count[2];
	const uint8_t   *pd;            /* this frame's focus pixels, NULL: none */
	uint32_t        pd_stride, pd_lines;
	struct pd_look  look;           /* what they say, with the lens at rest */
	struct pd_search seen;          /* and said at the places of this search */
	unsigned        tries, off;     /* AF_PHASE's moves; the looks in a row that said out of focus */
	bool            aimed, twice;   /* the climb is around where they sent it, aim; AF_PHASE's first look is in `first` */
	uint32_t        aim;
	struct pd_look  first;
	unsigned        strays, chases; /* looks in a row that said another place than aim; the times it went after one */
	unsigned        blank;          /* looks at a picture with nothing in it */
	bool            rest_known;     /* what they said when the search ended: in focus, whatever it is (steps) */
	float           rest;
	float           drift;          /* how far from that they say it is, evened out over some looks */
};

static void
ois_set(int device, struct af *af, bool on, bool report)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_OIS, .a = on, .b = report };

	(void)cam_write(device, &c, sizeof(c));
	af->moved = mach_absolute_time();
	af->waited = 0;
	af->looked = false;
}

static int
float_order(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;

	return x < y ? -1 : x > y;
}

/* a frame of the comparison; true once it is done */
static bool
ois_look(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	unsigned on = (af->turn & 1) == 0;
	float sharp[3];

	/* (always by the finest blocks: a shake of a few pixels is what to see) */
	isp_sharpness(f, raw, af->window, 2, sharp, NULL);
	af->ois[on][af->ois_count[on]++] = sharp[0];
	if (++af->turn_frames < OIS_FRAMES) {
		return false;
	}
	af->turn_frames = 0;
	if (++af->turn < OIS_TURNS) {
		ois_set(device, af, (af->turn & 1) == 0, af->turn < 2);
		return false;
	}
	for (int i = 0; i < 2; i++) {
		qsort(af->ois[i], af->ois_count[i], sizeof(float), float_order);
	}
	float with = af->ois[1][af->ois_count[1] / 2], without = af->ois[0][af->ois_count[0] / 2];

	ois_choice = without > with * 1.15f ? 0 : 1;
	say("stabilizer: sharpness with it %.1f (%.1f to %.1f), without %.1f (%.1f to %.1f): %s", with * 1000, af->ois[1][0] * 1000,
	    af->ois[1][af->ois_count[1] - 1] * 1000, without * 1000, af->ois[0][0] * 1000, af->ois[0][af->ois_count[0] - 1] * 1000,
	    ois_choice ? "on" : "off");
	ois_set(device, af, ois_choice != 0, false);
	return true;
}

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	for (int i = 0; i < 2 && af->at != af->target; i++) {
		if (i > 0) {
			usleep(5000);
		}
		c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
		    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
		af->at = c.a;
		(void)cam_write(device, &c, sizeof(c));
		af->moved = mach_absolute_time();
		af->waited = 0;
	}
	af->steps++;
	af->looked = false;
	af->top_sharpness[0] = af->top_sharpness[1] = af->top_sharpness[2] = af->sum_level = 0;
	af->measured = 0;
}

/* whether the window's first line in this frame began to be exposed after the lens had come to rest */
static bool
af_rested(struct af *af, const struct hakios_camera_frame *f)
{
	static mach_timebase_info_data_t tb;

	if (af->moved == 0 || ++af->waited >= 6) {
		return true;            /* (long exposures: no longer than this) */
	}
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	/* the frame was done when its last line was read; a line is exposed for exposure_lines before it is read */
	double since = ((double)f->time - (double)af->moved) * tb.numer / tb.denom;
	double lines = (double)f->height * (1 - af->window[1]) + f->exposure_lines;

	return since - lines * f->line_ns >= (af->state == AF_SWEEP && af->places > 0 ? AF_SWEEP_REST_MS : AF_REST_MS) * 1e6;
}

static void
af_stage(struct af *af, int state, int fine)
{
	af->state = state;
	af->fine = fine;
	af->places = af->best = 0;
	af->worse = 0;
}

static void
af_sweep(int device, struct af *af)
{
	af_stage(af, AF_SWEEP, 2);
	af->swept = true;
	af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
	af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);
}

static void
af_climb(int device, struct af *af, int fine, uint32_t from)
{
	af_stage(af, AF_CLIMB, fine);
	af_go(device, af, from);
}

/* where the focus pixels say the lens should go; false: they do not know */
static bool
af_phase(int device, struct af *af)
{
	float steps;

	if (!pd_steps(&pd_module, af->look, &steps)) {
		return false;
	}
	size_t n = strlen(af->curve);
	snprintf(af->curve + n, sizeof(af->curve) - n, " | phase %u%+.0f", af->at, steps);
	float to = (float)af->at + steps;
	af_stage(af, AF_PHASE, 0);
	af->aimed = af->twice = false;
	af->strays = 0;
	af_go(device, af, to < AF_NEAR ? AF_NEAR : to > AF_FAR ? AF_FAR : (uint32_t)(to + 0.5f));
	return true;
}

/* a search ended in focus: what it teaches about the focus pixels */
static void
af_learn(struct af *af)
{
	float fit, steps;

	if (pd_learn(&pd_module, &af->seen, af->at, &fit)) {
		FILE *fp = fopen(PHASE_FILE, "w");

		if (fp != NULL) {
			fprintf(fp, "%g %g %u\n", pd_module.slope, pd_module.zero, pd_module.searches);
			fclose(fp);
		}
		say("phase: %u places on a line (%.3f): %.4f pixels a step, %.2f in focus (search %u)", af->seen.n, fit, pd_module.slope,
		    pd_module.zero, pd_module.searches);
	} else if (af->seen.n > 0) {
		if (af->look.trust > 0.6f && pd_steps(&pd_module, af->look, &steps) && fabsf(steps) < 30) {
			pd_module.zero += (af->look.shift - pd_module.zero) / 8;        /* (it drifts with the module's warmth) */
		} else if (pd_module.searches == 0) {
			say("phase: nothing learned from %u places (%.3f)", af->seen.n, fit);
		}
	}
}

static void
af_begin(int device, struct af *af, const struct hakios_camera_frame *f, bool whole)
{
	if (ois_choice < 0 && af->turn > 0 && f->sensor == SENSOR_WIDE) {
		ois_set(device, af, true, false);       /* (a focus asked for in the middle of the comparison) */
		af->turn = 0;
	}
	af->steps = 0;
	af->curve[0] = 0;
	af->start = af->at;
	af->began = af->frame;
	af->swept = false;
	af->again = 0;
	af->seen.n = 0;
	af->tries = af->off = af->strays = af->chases = af->blank = 0;
	af->aimed = af->twice = false;
	/* finer in good light: closer to the sharpest place; in the dark that would be the noise's */
	af->block = f->gain <= 6 * f->gain_unity ? 2 : f->gain <= 24 * f->gain_unity ? 4 : 8;
	if (af_phase(device, af)) {
		return;
	}
	if (whole) {
		af_sweep(device, af);
	} else {
		af_climb(device, af, 1, af->at);
	}
}

static void
af_note(struct af *af, float sharpness)
{
	if (af->places == AF_PLACES) {
		return;
	}
	af->place[af->places].at = af->at;
	af->place[af->places].sharpness = sharpness;
	if (sharpness > af->place[af->best].sharpness) {
		af->best = af->places;
	}
	af->places++;
	size_t n = strlen(af->curve);
	snprintf(af->curve + n, sizeof(af->curve) - n, "%s%u:%.1f", af->places == 1 ? " | " : " ", af->at, sharpness * 1000);
}

/* how much the sharpest place is sharper than the least sharp */
static float
af_contrast(const struct af *af)
{
	float least = INFINITY;

	for (unsigned i = 0; i < af->places; i++) {
		least = af->place[i].sharpness < least ? af->place[i].sharpness : least;
	}
	return least > 0 ? af->place[af->best].sharpness / least : INFINITY;
}

/* the places measured next to the sharpest one, further and nearer; -1: none */
static void
af_beside(const struct af *af, int *below, int *above)
{
	uint32_t at = af->place[af->best].at;

	*below = *above = -1;
	for (unsigned i = 0; i < af->places; i++) {
		uint32_t p = af->place[i].at;

		if (p < at && (*below < 0 || p > af->place[*below].at)) {
			*below = (int)i;
		}
		if (p > at && (*above < 0 || p < af->place[*above].at)) {
			*above = (int)i;
		}
	}
}

/* the top of the curve through the sharpest place and the ones measured on either side of it (a parabola through the logarithms) */
static uint32_t
af_top(const struct af *af)
{
	uint32_t at = af->place[af->best].at;
	int below, above;

	af_beside(af, &below, &above);
	if (below < 0 || above < 0 || af->place[below].sharpness <= 0 || af->place[above].sharpness <= 0) {
		return at;
	}
	double x0 = (double)af->place[below].at - at, x2 = (double)af->place[above].at - at;
	double y1 = log(af->place[af->best].sharpness), y0 = log(af->place[below].sharpness) - y1, y2 = log(af->place[above].sharpness) - y1;
	/* y = a x^2 + b x through (x0, y0), (0, 0), (x2, y2) */
	double a = (y0 / x0 - y2 / x2) / (x0 - x2), b = y0 / x0 - a * x0;

	if (!(a < 0)) {
		return at;
	}
	double x = -b / (2 * a);
	x = x < x0 / 2 ? x0 / 2 : x > x2 / 2 ? x2 / 2 : x;
	return (uint32_t)(at + x + 0.5);
}

/* what was asked for since the last frame */
static void
af_asked(int device, struct af *af, struct stream *s, bool lens)
{
	pthread_mutex_lock(&s->af_lock);
	bool now = s->af_now, whole = s->af_whole;
	int position = s->af_position, command = s->af_command;

	memcpy(af->window, s->af_window, sizeof(af->window));
	af->locked = s->af_locked;
	s->af_now = false;
	s->af_position = -1;
	pthread_mutex_unlock(&s->af_lock);
	if (position >= 0 && lens) {
		af->state = AF_WATCH;
		af->now = false;
		af->sharpness = 0;      /* (a search of its own when it is let go again) */
		af->command = command;
		af_go(device, af, AF_NEAR + (uint32_t)position * (AF_FAR - AF_NEAR) / 255);
		say("focus: the lens to %u, as asked (%d of 255)", af->target, position);
	} else if (now || position >= 0) {
		af->command = command;
		if (lens && !whole && af->state >= AF_SWEEP) {
			/* the continuous kind asked for while a search is under way, as at the start: that one is it */
		} else if (lens && (whole || af->state != AF_WATCH || af->sharpness == 0 || af->frame - af->focused > 60)) {
			/* (a tap at once; the continuous kind once the picture keeps still, the exposure's settling included) */
			af->state = AF_STEADY;
			af->steady = af->restless = 0;
			af->now = whole;
			af->whole = whole;
			af->target = af->at;
		}
	}
}

/* a place's sharpness known: where to next */
static void
af_measured(int device, struct af *af, float sharpness)
{
	if (af->state == AF_SWEEP) {
		int next = (int)af->at + af->way * AF_SWEEP_STEP, end = af->way > 0 ? AF_FAR : AF_NEAR;

		af_note(af, sharpness);
		af->contrast = af_contrast(af);
		/*
		 * well past a plain top: the rest of the way is not needed. Not when the first place is the sharpest: it had some of the
		 * picture from before the lens went there in it, the sweep ended at the third, and the lens stayed there (relish69's log)
		 */
		af->worse = af->contrast > 1.5f && af->best > 0 && sharpness < af->place[af->best].sharpness * 0.6f ? af->worse + 1 : 0;
		if (af->worse < 2 && (int)af->at != end) {
			af_go(device, af, (uint32_t)(af->way > 0 ? (next > end ? end : next) : (next < end ? end : next)));
		} else if (af->contrast < 1.15f) {
			af->state = AF_SETTLE;          /* nothing there to focus on: back to where it was */
			af->places = 0;
			af_go(device, af, af->start);
		} else {
			af_climb(device, af, 1, af_top(af));
		}
		return;
	}

	uint32_t step = af_climb_step[af->fine], best;
	int below, above;

	af_note(af, sharpness);
	af_beside(af, &below, &above);
	best = af->place[af->best].at;
	if (af->places < AF_PLACES && above < 0 && best < AF_FAR) {
		af_go(device, af, best + step);
	} else if (af->places < AF_PLACES && below < 0 && best > AF_NEAR) {
		af_go(device, af, best > AF_NEAR + step ? best - step : AF_NEAR);
	} else if (af->fine > 0) {
		if (!af->swept && af_contrast(af) < 1.5f) {
			af_sweep(device, af);           /* no plain top around here */
		} else {
			af_climb(device, af, af->fine - 1, af_top(af));
		}
	} else {
		af->state = AF_SETTLE;
		af_go(device, af, af_top(af));
	}
}

static void
af_look(int device, struct af *af, const struct hakios_camera_frame *f, const uint8_t *raw)
{
	float level, sharp[3], sharpness;
	unsigned needed = af->state == AF_CLIMB || af->state == AF_SETTLE || f->gain >= 16 * f->gain_unity ? 2 : 1;

	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next steps of a longer way) */
		return;
	}
	if (!af->looked && !af_rested(af, f)) {
		return;
	}
	af->looked = true;
	if (af->state != AF_WATCH || (af->frame & 1) == 0) {
		af->look = af->pd != NULL ? pd_measure(af->pd, af->pd_stride, af->pd_lines, af->window) : (struct pd_look){ 0, 0 };
		if (af->state >= AF_SWEEP && af->state <= AF_PHASE) {
			pd_note(&af->seen, af->at, af->look);
		}
	}
	if (af->state == AF_PHASE) {
		struct pd_look look = af->look;
		float steps;

		if (af->twice && look.trust > 0) {
			look.shift = (look.shift + af->first.shift) / 2;
		}
		if (!pd_steps(&pd_module, look, &steps)) {
			if (af->whole) {
				af_sweep(device, af);
			} else {
				af_climb(device, af, 1, af->at);
			}
		} else if (fabsf(steps) > PHASE_STEP && af->tries < 4) {
			af->tries++;
			(void)af_phase(device, af);
		} else if (!af->twice) {
			af->twice = true;       /* (near: by two frames) */
			af->first = look;
			af->looked = true;
		} else {
			float to = (float)af->at + steps;

			af->aim = to < AF_NEAR ? AF_NEAR : to > AF_FAR ? AF_FAR : (uint32_t)(to + 0.5f);
			af->aimed = true;
			if (look.trust > 0.6f && pd_errors >= 4 && pd_error < 6 && pd_errors % 8 != 0) {
				pd_errors++;            /* they have been right to a hair: straight there (now and then checked all the same) */
				af_stage(af, AF_SETTLE, 0);
				af->aimed = false;
				af_go(device, af, af->aim);
			} else {
				af_climb(device, af, 0, af->aim);
			}
		}
		return;
	}
	if (af->state == AF_CLIMB && af->aimed) {
		float steps;

		/* something else in view meanwhile: after that, not on with the climb around the last one's place */
		af->strays = pd_steps(&pd_module, af->look, &steps) && fabsf((float)af->at + steps - (float)af->aim) > PHASE_OFF + PHASE_SAME ?
		    af->strays + 1 : 0;
		if (af->strays >= 2 && af->chases < 4) {
			af->chases++;
			af->tries = 0;
			(void)af_phase(device, af);
			return;
		}
	}
	if (af->state == AF_OIS) {
		if (ois_look(device, af, f, raw)) {
			af->state = AF_WATCH;
		}
		return;
	}
	if (af->state == AF_WATCH && (af->frame & 1 || af->locked)) {
		return;         /* (nothing to see: every other frame is enough to watch by) */
	}
	if (af->state == AF_STEADY && af->now) {
		af->now = false;
		af_begin(device, af, f, af->whole);
		return;
	}
	isp_sharpness(f, raw, af->window, af->block, sharp, &level);
	for (int i = 0; i < 3; i++) {
		/* the best of a place's frames: a shaking hand only ever takes sharpness away */
		af->top_sharpness[i] = sharp[i] > af->top_sharpness[i] ? sharp[i] : af->top_sharpness[i];
	}
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	/*
	 * (the sweep goes by the coarsest and the middle one together: by the coarsest alone a background's big shapes won over the text
	 * in front of it)
	 */
	sharpness = af->state == AF_SWEEP ? sqrtf(af->top_sharpness[1] * af->top_sharpness[2]) :
	    af->top_sharpness[af->state == AF_CLIMB ? af->fine : 0];
	level = af->sum_level / af->measured;
	float coarse = af->top_sharpness[2];
	af->top_sharpness[0] = af->top_sharpness[1] = af->top_sharpness[2] = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH: {
		float steps = 0;
		bool known = pd_steps(&pd_module, af->look, &steps) && af->sharpness > 0 && af->rest_known;

		steps -= af->rest;
		af->drift = known ? af->drift + (steps - af->drift) / 3 : 0;
		steps = af->drift;
		af->off = known && fabsf(steps) > PHASE_OFF ? af->off + 1 : 0;
		if (af->off >= 2) {
			af->whole = false;
			af_begin(device, af, f, false);
			break;
		}
		if (af->sharpness > 0 && sharpness > af->sharpness * 0.65f && sharpness < af->sharpness * 1.6f &&
		    coarse > af->coarse * 0.7f && coarse < af->coarse * 1.5f &&
		    level > af->level * 0.7f && level < af->level * 1.4f) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 5) {
			return;
		}
		if (known && fabsf(steps) < PHASE_SAME) {
			/* another picture, but in focus: that is the one to watch by from now on */
			af->sharpness = sharpness > 0 ? sharpness : 1e-6f;
			af->coarse = coarse;
			af->level = level;
			af->unlike = 0;
			return;
		}
		af->state = AF_STEADY;
		af->steady = af->restless = 0;
		break;
	}
	case AF_STEADY:
		if (af->look.trust <= 0 && coarse < AF_FLAT && ((af->pd != NULL && pd_module.searches > 0) || ++af->blank < 150)) {
			af->steady = af->restless = 0;  /* a wall, a hand over the lens: the lens stays, till something is there */
			break;
		}
		if (fabsf(coarse - af->last_coarse) < 0.15f * af->last_coarse && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		/* (nor for ever, in a hand that is never quite still; a session's first hardly waits: the lens is anywhere) */
		if (af->steady >= (pd_module.searches > 0 && af->look.trust > 0 ? 1 : 4) || ++af->restless >= 30 || (af->sharpness == 0 && af->frame > 30)) {
			af->whole = af->sharpness == 0;
			af_begin(device, af, f, af->whole);
		}
		break;
	case AF_SWEEP:
	case AF_CLIMB:
		if (af->state == AF_CLIMB && af->aimed && coarse < AF_FLAT) {
			af_stage(af, AF_SETTLE, 0);     /* nothing there any more */
			af->aimed = false;
			af_go(device, af, af->aim);
			return;
		}
		af_measured(device, af, sharpness);
		return;
	case AF_SETTLE: {
		float best = af->places > 0 ? af->place[af->best].sharpness : 0;

		if (sharpness < best * 0.6f && af->again < 2) {
			/* far from what it was: the hand or the subject has moved (a few millimetres do, close up). Not to be left like that */
			af->again++;
			af_climb(device, af, 1, af->at);
			return;
		}
		af->state = AF_WATCH;
		/* what it can be, to watch by: left soft after all, the watch sees that and searches again */
		af->sharpness = sharpness > best * 0.8f ? sharpness : best * 0.8f;
		af->sharpness = af->sharpness > 0 ? af->sharpness : 1e-6f;
		af->coarse = coarse;
		af->level = level;
		af->unlike = 0;
		af->focused = af->frame;
		af_learn(af);
		if (af->aimed && af->again == 0) {
			float error = fabsf((float)af->at - (float)af->aim);

			if (error < PHASE_STEP + 20) {
				pd_errors++;
				pd_error += (error - pd_error) / (float)(pd_errors < 5 ? pd_errors : 5);
			}
			size_t n = strlen(af->curve);
			snprintf(af->curve + n, sizeof(af->curve) - n, " | aimed at %u, usually %.0f off", af->aim, pd_error);
		}
		af->rest = af->drift = 0;
		af->rest_known = pd_steps(&pd_module, af->look, &af->rest);
		say("focus: the lens at %u in %llu frames (sharpness %.1f):%s", af->at, (unsigned long long)(af->frame - af->began),
		    sharpness * 1000, af->curve);
		if (ois_choice < 0 && f->sensor == SENSOR_WIDE) {      /* (the only one whose stabilizer runs) */
			af->state = AF_OIS;
			af->turn = af->turn_frames = af->ois_count[0] = af->ois_count[1] = 0;
			ois_set(device, af, true, true);
		}
		return;
	}
	}
	af->last_coarse = coarse;
	af->last_level = level;
}

static struct af_state
af_frame(int device, struct af *af, struct stream *s, const struct hakios_camera_frame *f, const uint8_t *raw, const uint8_t *pd)
{
	bool lens = f->focus != HAKIOS_CAMERA_NO_FOCUS;

	static bool told;

	af->frame++;
	if (af->block == 0) {
		af->block = 4;
	}
	af->pd = f->sensor == SENSOR_WIDE ? pd : NULL;
	af->pd_stride = f->pd_stride;
	af->pd_lines = f->pd_lines;
	if (af->pd != NULL && !told) {
		FILE *fp = fopen(PHASE_FILE, "r");
		struct pd_module m;

		told = true;
		if (fp != NULL) {
			if (fscanf(fp, "%f %f %u", &m.slope, &m.zero, &m.searches) == 3 && fabsf(m.slope) >= 0.005f && fabsf(m.slope) < 10 &&
			    fabsf(m.zero) < 100) {
				pd_module = m;
			}
			fclose(fp);
		}
		say("phase: the focus pixels come with the frames; %u searches learned from", pd_module.searches);
	}
	if (lens && af->at == 0) {
		af->at = af->target = f->focus < AF_NEAR ? AF_NEAR : f->focus;  /* (where the kernel put it) */
		if (ois_choice == 0 && f->sensor == SENSOR_WIDE) {
			ois_set(device, af, false, false);      /* (the kernel starts it on) */
		}
	}
	af_asked(device, af, s, lens);
	if (lens) {
		af_look(device, af, f, raw);
	}
	/* (waiting for the picture to keep still is not searching: the shutter waits for a search to end) */
	bool searching = lens && af->state != AF_OIS && ((af->state != AF_WATCH && (af->state != AF_STEADY || af->now)) || af->at != af->target ||
	    (af->moved != 0 && !af->looked));

	if (!searching) {
		af->done = af->command;
	}
	return (struct af_state){ searching, lens ? (int)((af->at - AF_NEAR) * 255 / (AF_FAR - AF_NEAR)) : 0, af->done };
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/camtuning.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	static const char *const names[] = { "ov02b10", "s5khm2sd", "ov16a1q", "s5k4h7", "s5k3m5" };
	char path[96];

	if (sensor >= sizeof(names) / sizeof(names[0])) {
		return;
	}
	snprintf(path, sizeof(path), "/var/local/fw/camera-%s.isp", names[sensor]);     /* Note SWEET */
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", names[sensor], path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

/*
 * Note SWEET: the rear main camera's lens is moved by its OIS controller, whose program is downloaded at every
 * power-up: the file tools/lc898124-fw.py makes (from OnePlus's GPL driver), handed to the kernel after the open.
 */
#define LENS_FIRMWARE "/var/local/fw/lc898124-so2820.fw"

static void
send_lens_firmware(int device)
{
	FILE *fp = fopen(LENS_FIRMWARE, "rb");
	if (fp == NULL) {
		say("no %s (%s): the lens stays where it is (no focus)", LENS_FIRMWARE, strerror(errno));
		return;
	}
	uint8_t *buf = malloc(sizeof(struct hakios_camera_command) + 16384);
	size_t n = buf ? fread(buf + sizeof(struct hakios_camera_command), 1, 16384, fp) : 0;
	fclose(fp);
	if (n == 0) {
		say("%s: nothing read", LENS_FIRMWARE);
		free(buf);
		return;
	}
	struct hakios_camera_command c = { .command = HAKIOS_CAMERA_LENS_FIRMWARE, .bytes = (uint32_t)n };
	memcpy(buf, &c, sizeof(c));
	uint64_t t0 = mach_absolute_time();
	ssize_t w = cam_write(device, buf, sizeof(c) + n);
	int err = w < 0 ? errno : 0;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	say("the lens's program (%zu bytes) to the kernel: %s (%llu ms)", n, w < 0 ? strerror(err) : "started",
	    (unsigned long long)((mach_absolute_time() - t0) * tb.numer / tb.denom / 1000000u));
	free(buf);
}

/* the zoom asked for, counted from the wide's whole picture */
static float
wide_zoom(const struct stream *s)
{
	return sweet_combined_camera ? s->zoom / COMBINED_WIDE : s->zoom;
}

/* how much of it is done from the lens's frames */
static float
lens_zoom(const struct stream *s, uint32_t lens)
{
	float zoom = s->zoom;

	if (s->camera->sensor == SENSOR_WIDE) {
		zoom = wide_zoom(s);
		if (lens == SENSOR_TELE) {
			zoom /= TELE_ZOOM;
		} else if (lens == SENSOR_ULTRA) {
			/* evenly from all of it to the wide's picture, and on from there */
			zoom = zoom < 1 ? 1 + (s->zoom - 1) * (ULTRA_ZOOM - 1) : zoom * ULTRA_ZOOM;
		}
	}
	return zoom < 1 ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
}

/* the light a lens needs for the same picture, the wide's 1 */
static double
lens_need(uint32_t lens)
{
	return lens == SENSOR_TELE ? 2.0 : lens == SENSOR_ULTRA ? 1.6 : 1.0;
}

static const char *
lens_name(uint32_t lens)
{
	return lens == SENSOR_TELE ? "telephoto" : lens == SENSOR_ULTRA ? "ultra-wide" : "wide";
}

/*
 * The sensor a stream's next frame is to come from: its own, but for the back camera zoomed in the telephoto (TELE_ON) and, as the
 * combined camera, zoomed out the ultra-wide. `still` counts the frames the zoom has asked for another one, `shown` all since the start.
 */
static uint32_t
lens_wanted(const struct stream *s, uint32_t now, float lux, unsigned shown, unsigned *still)
{
	float zoom = wide_zoom(s);
	uint32_t want = SENSOR_WIDE;

	if (s->camera->sensor != SENSOR_WIDE || (s->stills_wanted != 0 && !missing[now])) {
		return now;             /* (nor in the middle of a photograph) */
	}
	if (sweet_combined_camera && s->zoom < (now == SENSOR_ULTRA ? COMBINED_WIDE : COMBINED_BACK) && !missing[SENSOR_ULTRA] &&
	    shown >= ULTRA_FIRST) {
		want = SENSOR_ULTRA;
	} else if (zoom >= (now == SENSOR_TELE ? TELE_OFF : TELE_ON) && !missing[SENSOR_TELE] && (now == SENSOR_TELE || lux < TELE_LUX)) {
		want = SENSOR_TELE;
	}
	if (want == now) {
		*still = 0;
		return now;
	}
	return missing[now] || ++*still >= ZOOM_STILL ? want : now;
}

static void *
worker(void *context)
{
	CMBaseObjectRef o = context;
	struct stream *s = stream_of(o);
	struct hakios_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffers[SWEET_GPU_FRAMES] = { NULL }, *buffer = NULL;
	unsigned which = 0;             /* the frame memory in use */
	struct shots shots = { .s = s, .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };
	double w_read = 0, w_isp = 0, w_give = 0, w_since = 0;
	uint64_t last_end = 0;
	size_t bytes = 0;
	uint32_t tuned_for = ~0u;
	bool switched = false;
	uint32_t lens = s->camera->sensor;      /* whose frames they are (lens_wanted()) */
	unsigned zoomed = 0, settling = 0, shown = 0;
	float at_zoom = 0;
	uint64_t changing = 0;          /* when the last change of lens began, until its first picture */
	double light = 0;               /* seconds times gain, what the other lens's exposure was: the new one begins with that */
	float lux = -1, cct = -1;
	struct af af = { 0 };
	uint8_t *pd = malloc(PD_BYTES);
	int device = cam_open(), failures = 0;      /* Note SWEET: camera_source.c (the kernel's, else synth_camera.c) */

	pthread_setname_np("hakios-camera");
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);      /* (measuring took 5 to 27 ms, by the core it was on) */
	if (device < 0) {
		say("no %s (%s): no frames", HAKIOS_CAMERA_DEVICE, strerror(errno));
		free(pd);
		return NULL;
	}
	if (cam_open_errno == 0) {
		say("frames from the kernel's %s", HAKIOS_CAMERA_DEVICE);
		send_lens_firmware(device);
	} else {
		say("made-up frames (synth_camera.c): %s %s", HAKIOS_CAMERA_DEVICE,
		    cam_open_errno == EEXIST ? "not wanted (/var/tmp/sweetcam.synth)" : strerror(cam_open_errno));
	}
	isp_init(&isp);
	while (s->running && failures < 5) {
		ssize_t n;
		uint32_t want = lens;

		if (buffer != NULL) {
			zoomed = at_zoom == s->zoom ? zoomed : 0;
			at_zoom = s->zoom;
			want = lens_wanted(s, lens, lux, shown, &zoomed);
		}
		if (want != lens) {
			uint64_t change_began = mach_absolute_time();

			shots_wait(&shots, -1);
			if (!cam_sensor(device, want)) {
				if (want != SENSOR_WIDE) {
					say("no %s from the kernel (%s): the zoom does without it", lens_name(want), strerror(errno));
					missing[want] = true;
					continue;
				}
				say("the kernel does not go back to the wide (%s)", strerror(errno));
				break;
			}
			say("zoom %.1f: the %s's frames from here", s->zoom, lens_name(want));
			changing = change_began;
			for (unsigned i = 0; i < SWEET_GPU_FRAMES; i++) {
				sweet_gpu_frame_free(i);
				buffers[i] = NULL;
			}
			buffer = NULL;          /* (the new one's size is read next) */
			which = 0;
			light *= lens_need(want) / lens_need(lens);
			lens = want;
			zoomed = 0;
			settling = 3;
			/* the focus begins anew with the other motor; what was asked of it stays */
			af = (struct af){ .command = af.command, .done = af.done, .locked = af.locked };
			pthread_mutex_lock(&s->lock);
			s->best_sharp = 0;
			s->best_seen = 0;
			pthread_mutex_unlock(&s->lock);
			continue;
		}

		if (buffer == NULL) {
			n = cam_read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO) {
					say("the kernel's camera has had a fault: no frames");
					break;
				}
				continue;
			}
			if (head.sensor != lens) {
				/* another camera's frames (the kernel's last sensor): changed, and the next ones are this one's */
				if (!switched) {
					struct hakios_camera_command c = { .command = HAKIOS_CAMERA_SENSOR, .a = lens, .b = ~0u };

					switched = true;
					say("the kernel's frames are camera %u's: to %u, the %s", head.sensor, s->camera->sensor, s->camera->name);
					(void)cam_write(device, &c, sizeof(c));
				}
				continue;
			}
			bytes = sizeof(head) + (size_t)head.stride * head.height;
			for (which = 0; which < SWEET_GPU_FRAMES && (buffers[which] = sweet_gpu_frame_alloc(which, &head)) != NULL; which++) {
			}
			/*
			 * 2026-12-26: beginning at 0 after a change of lens, whichever the giver waited for, put the two out of step, and at the next
			 * wait for all of them (the next change of lens, say) they could wait for each other for ever: a frozen preview, and the
			 * service ended when its graph did not stop in 10 s.
			 */
			bool all = which == SWEET_GPU_FRAMES;
			pthread_mutex_lock(&shots.lock);
			which = shots.next;
			pthread_mutex_unlock(&shots.lock);
			buffer = all ? buffers[which] : NULL;
			shots.started = shots.started || (buffer != NULL && pthread_create(&shots.giver, NULL, giver, &shots) == 0);
			if (buffer == NULL) {
				say("no memory for a frame (%zu bytes)", bytes);
				break;
			}
			say("frames of %ux%u from the kernel (the %s%s)", head.width, head.height, s->camera->name,
			    lens == s->camera->sensor ? "" : lens == SENSOR_TELE ? ", zoomed: the telephoto" : ", zoomed out: the ultra-wide");
			continue;
		}
		uint64_t t_read = mach_absolute_time();
		shots_wait(&shots, (int)which);
		/* (the focus pixels too: a kernel or a sensor without them gives the frame alone) */
		n = cam_read_both(device, buffer, bytes, pd, lens == SENSOR_WIDE && pd != NULL ? PD_BYTES : 0);
		uint64_t t_got = mach_absolute_time();
		bool pd_here = n == (ssize_t)(bytes + PD_BYTES);
		if (n != (ssize_t)bytes && !pd_here) {
			if (n < 0 && errno == EIO) {
				if (lens != s->camera->sensor && !missing[lens]) {
					say("the %s does not start: the zoom does without it", lens_name(lens));
					missing[lens] = true;   /* (and back: lens_wanted()) */
					continue;
				}
				say("the kernel's camera has had a fault: no more frames");
				break;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;

		const struct hakios_camera_frame *f = (const void *)buffer;
		const uint8_t *raw = buffer + f->header_bytes;
		struct hakios_camera_command c;

		if (settling > 0) {
			/* another lens: the exposure the last one had, by the light the two take in, and not shown before it is there */
			if (settling-- == 3) {
				double time = (double)(f->frame_lines_min - f->margin) * f->line_ns / 1e9;
				double much = light, gain;

				time = much < time ? much : time;
				gain = time > 0 ? much / time : 1;
				gain = gain < 1 ? 1 : gain * f->gain_unity > f->gain_max ? (double)f->gain_max / f->gain_unity : gain;
				c = (struct hakios_camera_command){ .command = HAKIOS_CAMERA_EXPOSURE,
					.a = (uint32_t)(time * 1e9 / f->line_ns), .b = (uint32_t)(gain * f->gain_unity) };
				(void)cam_write(device, &c, sizeof(c));
			}
			continue;
		}
		light = (double)f->exposure_lines * f->line_ns / 1e9 * f->gain / f->gain_unity;
		isp_measure(&isp, f, raw, &st);
		isp_awb(&isp, &st);
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			load_tuning(&isp, f->sensor);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		shown++;
		if (changing != 0) {
			mach_timebase_info_data_t base;

			mach_timebase_info(&base);
			say("the zoom's change of lens took %llu ms", (mach_absolute_time() - changing) * base.numer / base.denom / 1000000);
			changing = 0;
		}
		isp.zoom_asked = s->zoom;
		isp.zoom = lens_zoom(s, lens);
		isp.turned = s->camera->turned;         /* (all the back ones are the same way up) */
		if (isp_ae(&isp, f, &st, &c)) {
			(void)cam_write(device, &c, sizeof(c));
		}
		struct af_state focus = af_frame(device, &af, s, f, raw, pd_here ? pd : NULL);
		s->frames++;

		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port, &focus);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		uint64_t t_isp = mach_absolute_time();
		pthread_mutex_lock(&s->lock);
		enum gpu_took took = s->graph_running ? gpu_begin(s, &shots, which, &isp, f, metadata) : GPU_NOT;
		if (s->graph_running && took == GPU_NOT) {
			/* the processors draw this one: after those the GPU still has */
			pthread_mutex_unlock(&s->lock);
			shots_wait(&shots, -1);
			pthread_mutex_lock(&s->lock);
		}
		for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
			struct output *out = &s->out[i];

			/*
			 * The scalers' outputs are the moving picture and are given every frame. The still image
			 * output is the whole sensor (4032x3024) and is the photograph: a frame goes to it only
			 * when the graph has asked for one, which is not something to make thirty times a second.
			 */
			bool still = strcmp(out->name, "StillImage") == 0;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			if (still ? s->stills_wanted == 0 : took != GPU_NOT) {
				continue;
			}
			/* the back cameras (the ones with a lens to hold still): the sharpest frame for the picture */
			bool keep = still && s->camera->sensor != SENSOR_FRONT && s->still_index <= (s->still_pre ? 1u : 0u);

			if (keep) {
				still_keep(s, f, raw);
				if (s->still_index == 0 && s->best_seen <= STILL_WAIT) {
					continue;
				}
			}
			if (keep && still_is_picture(s) && s->best_sharp > 0) {
				struct hakios_camera_frame *b = (void *)s->best;
				uint64_t of = b->sequence;

				b->time = f->time;
				deliver(s, out, &isp, b, s->best + b->header_bytes, metadata);
				say("StillImage: the sharpest of %u frames, %llu before the last (%.1f)", s->best_seen,
				    (unsigned long long)(f->sequence - of), s->best_sharp * 1000);
				s->best_sharp = 0;
				s->best_seen = 0;
			} else {
				deliver(s, out, &isp, f, raw, metadata);
			}
			if (still) {
				s->still_index++;
				s->stills_wanted--;
				say("the photograph's frame %u: %llu given in all", s->still_index, (unsigned long long)out->delivered);
				if (s->ask_count > 0 && s->still_index >= s->asks[0].frames) {
					s->ask_count--;
					memmove(&s->asks[0], &s->asks[1], s->ask_count * sizeof(s->asks[0]));
					s->still_index = 0;
					s->still_pre = s->ask_count > 0 && s->asks[0].pre;
				}
			}
		}
		pthread_mutex_unlock(&s->lock);
		{
			/* Note FE: where a frame's time goes (read wait, measuring/AE/AF, giving out), every 60 frames */
			static mach_timebase_info_data_t tb;
			uint64_t t_end = mach_absolute_time();
			if (tb.denom == 0) {
				mach_timebase_info(&tb);
			}
			double k = (double)tb.numer / tb.denom / 1e6;
			w_read += (t_got - t_read) * k;
			w_isp += (t_isp - t_got) * k;
			w_give += (t_end - t_isp) * k;
			w_since += last_end ? (t_end - last_end) * k : 0;
			last_end = t_end;
			if (s->frames % 60 == 0) {
				pthread_mutex_lock(&shots.lock);
				double gpu = shots.done ? shots.waited * k / shots.done : 0;
				unsigned gpu_frames = shots.done;
				shots.waited = shots.done = 0;
				pthread_mutex_unlock(&shots.lock);
				say("timing, a frame on average over 60: %.1f ms in all (%.1f fps): read %.1f, measure %.1f, give %.1f; the GPU's %.1f "
				    "from asked to drawn (%u frames)", w_since / 60, w_since > 0 ? 60000 / w_since : 0, w_read / 60, w_isp / 60,
				    w_give / 60, gpu, gpu_frames);
				w_read = w_isp = w_give = w_since = 0;
			}
		}
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (s->frames == 1 || s->frames % 60 == 0) {
			/* Note FE: mediaserverd's footprint, to see any leak growing */
			task_vm_info_data_t vi;
			mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
			if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS) {
				say("frame %llu: footprint %llu MB; given %llu/%llu/%llu, refused %llu/%llu/%llu",
				    s->frames, (unsigned long long)vi.phys_footprint >> 20,
				    (unsigned long long)s->out[0].delivered, (unsigned long long)s->out[1].delivered,
				    (unsigned long long)s->out[2].delivered, (unsigned long long)s->out[0].refused,
				    (unsigned long long)s->out[1].refused, (unsigned long long)s->out[2].refused);
			}
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, green %.0f above black; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.digital, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
		}
		if (took == GPU_TOOK) {
			which = (which + 1) % SWEET_GPU_FRAMES;
			buffer = buffers[which];
		}
	}
	pthread_mutex_lock(&shots.lock);
	shots.stop = true;
	pthread_cond_broadcast(&shots.changed);
	pthread_mutex_unlock(&shots.lock);
	if (shots.started) {
		pthread_join(shots.giver, NULL);        /* (after the last picture) */
	}
	for (unsigned i = 0; i < SWEET_GPU_FRAMES; i++) {
		sweet_gpu_frame_free(i);
	}
	preview_done(NULL);
	free(pd);
	free(s->best);
	s->best = NULL;
	s->best_room = 0;
	s->best_sharp = 0;
	s->best_seen = 0;
	cam_close(device);
	say("the frames stopped (%llu)", s->frames);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
static CMBaseObjectRef all_streams[CAMERAS];    /* the device's, as in cameras[] */
static OSStatus stream_stop(CMBaseObjectRef o);

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);

	if (graph) {
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		pthread_mutex_unlock(&s->lock);
		say("stream: the graph starts the stream (format %d)", s->format_index);
	}
	if (s->running) {
		return 0;
	}
	/* one camera at a time: the kernel gives one sensor's frames (the other stream's worker stopped first) */
	for (int i = 0; i < CAMERAS; i++) {
		if (all_streams[i] != NULL && all_streams[i] != o && stream_of(all_streams[i])->running) {
			say("stream: the %s's frames stop for the %s's", stream_of(all_streams[i])->camera->name, s->camera->name);
			(void)stream_stop(all_streams[i]);
		}
	}
	s->running = true;
	s->frames = 0;
	say("stream: frames begin (format %d)", s->format_index);
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		s->running = false;
		return ERR_UNSUPPORTED;
	}
	s->worker_started = true;
	return 0;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	if (s->stills_wanted != 0) {
		/* (left over, they went to the next session, which had not asked, and its photograph had no picture) */
		say("stream: stopped with %u of a photograph's frames not given", s->stills_wanted);
		s->stills_wanted = s->ask_count = s->still_index = 0;
		s->still_pre = false;
	}
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	s->running = false;
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop(o);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<HakiosCaptureStream: the wide camera>"));
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
/* Note SWEET: reactions (the hearts and balloons of FaceTime's gestures) are not made here */
static OSStatus
stream_enqueue_reaction_effect(CMBaseObjectRef o, CFTypeRef effect, CFTypeRef options)
{
	(void)o;
	(void)effect;
	(void)options;
	return ERR_UNSUPPORTED;
}

static const struct stream_class stream_derived = { 3, stream_start, stream_stop, stream_add_attachments, stream_enqueue_reaction_effect };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	pthread_mutex_init(&s->af_lock, NULL);
	s->af_position = -1;
	s->min_fps = 2;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	s->formats = plist_formats(camera);
	if (s->formats == NULL) {
		CFDictionaryRef f[2] = { format(camera->formats[0][0], camera->formats[0][1], camera->formats[0][2], false, camera->fov),
			format(camera->formats[1][0], camera->formats[1][1], camera->formats[1][2], false, camera->fov) };

		s->formats = CFArrayCreate(NULL, (const void **)f, 2, &kCFTypeArrayCallBacks);
		CFRelease(f[0]);
		CFRelease(f[1]);
	}
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<SweetCaptureDevice: the OnePlus 7 Pro's cameras (a test pattern)>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
/* Note SWEET: version 1, as 27.2's CMIOExtensionFigCaptureDeviceClass: request and relinquish only */
static const struct device_class device_derived = { 1, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
hakios_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[CAMERAS] = { NULL };
	int streams = 2;
	struct device *d;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	/* the ultra-wide and the telephoto where the kernel has them (that file: without) */
	if (access("/var/tmp/sweetcam.two", F_OK) != 0 && cam_has(SENSOR_ULTRA) && cam_has(SENSOR_TELE)) {
		streams = CAMERAS;
	} else {
		missing[SENSOR_ULTRA] = missing[SENSOR_TELE] = true;
	}
	const CFStringRef ports[CAMERAS] = { port_back, port_front, port_ultra, port_tele };
	for (int i = 0; i < streams; i++) {
		if ((stream[i] = stream_create(allocator, &cameras[i], ports[i])) == NULL) {
			while (i-- > 0) {
				CFRelease(stream[i]);
			}
			return ERR_UNSUPPORTED;
		}
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		for (int i = 0; i < streams; i++) {
			CFRelease(stream[i]);
		}
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, streams, &kCFTypeArrayCallBacks);
	for (int i = 0; i < CAMERAS; i++) {
		all_streams[i] = stream[i];     /* (kept by the device's array) */
	}
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (int i = 0; i < streams; i++) {
		CFRelease(stream[i]);
	}
	*out = device;
	say("the device made: %d streams, the back camera and the front one%s", streams, streams > 2 ? ", the ultra-wide and the telephoto" : "");
	return 0;
}

/*
 * Note SWEET: what CMCapture looks up in /System/Library/MediaCapture/ISP.mediacapture, the IOService "AppleCamera"'s
 * entry of its table (AppleH16CamIn -> H16ISP.mediacapture -> H16ISPCaptureDeviceCreate, ...). Called as
 * create(kCFAllocatorDefault, options, &device) by -[BWFigCaptureDeviceVendor _createDevice:reason:clientPID:figCaptureDevice:].
 */
__attribute__((visibility("default"))) OSStatus ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options,
    CMBaseObjectRef *out);

/* Note SWEET: that the bundle was loaded at all, and by whom */
__attribute__((constructor)) static void
loaded(void)
{
	say("ISP.mediacapture loaded into %s (pid %d)", getprogname(), getpid());
}

OSStatus
ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	OSStatus r;

	say("ISPCaptureDeviceCreate (pid %d)", getpid());
	r = hakios_camera_device_create(allocator, options, out);
	say("ISPCaptureDeviceCreate: %d", (int)r);
	return r;
}
