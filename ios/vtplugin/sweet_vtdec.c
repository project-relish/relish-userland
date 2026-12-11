/*
 * ExampleIPB.videodecoder (2026-11-27): software H.264 and HEVC decoding for VideoToolbox on FFmpeg's libavcodec (LGPL,
 * its own dylibs in /usr/lib/sweet-ffmpeg/), ahead of Apple's slow software decoders (VCPAVC / VCPHEVC: HEVC at
 * 0.25-0.36 s a frame here; Cut the Rope's intro and YouTube).
 *
 * VideoToolbox tries /System/Library/VideoDecoders/ExampleIPB.videodecoder unconditionally (an Apple-internal sample
 * codec missing from customer systems) and calls ExampleIPBDecoderRegister. That registers 'avc1' and 'hvc1' with
 * kVTVideoDecoderInfo_Rating 100: vtSortRegistryItemsByRating tries a higher Rating first, VCP's is 0, and VCP stays the
 * fallback for what this decoder refuses. The interface (CMBaseClass v1, VTVideoDecoderClass v3, the session callbacks)
 * is docs/vt-plugins.md's, read off iOS 27.2's AV1 software decoder.
 *
 * Frames: FFmpeg's yuv420p / yuvj420p (8 bit) into '420v' / '420f' and yuv420p10 into 'x420' CVPixelBuffers from the
 * session (VTDecoderSessionCreatePixelBuffer), copied with the chroma interleaved. Each packet carries its frame token
 * (AV_CODEC_FLAG_COPY_OPAQUE); a token whose packet gives no picture is emitted as dropped when the decoder is drained
 * (finishDelayedFrames) or goes. Log lines: /var/local/vt.log when that file exists.
 * ios-sweet, MIT (this file); FFmpeg is LGPL 2.1+ and is linked as separate shared libraries.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>

/* ---- VideoToolbox's private plugin interface (docs/vt-plugins.md) ------------------------------------------------- */

typedef const void *CMBaseClassID;
typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef CMBaseObjectRef VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
typedef uint32_t VTDecodeFrameFlags;
typedef uint32_t VTDecodeInfoFlags;

typedef struct {
	uintptr_t version;                                      /* 1 */
	size_t derivedStorageSize;
	Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus (*invalidate)(CMBaseObjectRef);
	void (*finalize)(CMBaseObjectRef);
	CFStringRef (*copyDebugDescription)(CMBaseObjectRef);
	OSStatus (*copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	void *notificationBarrier;
	void *getProtocolVTable;
} SweetBaseClass;

typedef struct {
	uintptr_t version;                                      /* 3 */
	OSStatus (*startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
	OSStatus (*decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
	OSStatus (*copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
	OSStatus (*setProperties)(VTVideoDecoderRef, CFDictionaryRef);
	OSStatus (*copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
	Boolean (*canAcceptFormatDescription)(VTVideoDecoderRef, CMFormatDescriptionRef);
	OSStatus (*finishDelayedFrames)(VTVideoDecoderRef);
	void *startTileSession, *decodeTile, *finishDelayedTiles;
} SweetDecoderClass;

typedef struct {
	const void *reserved;
	const SweetBaseClass *baseClass;
	const SweetDecoderClass *decoderClass;
} SweetDecoderVTable;

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef, const void *vtable, CMBaseClassID, CMBaseObjectRef *);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode, CFDictionaryRef,
    OSStatus (*)(FourCharCode, CFAllocatorRef, VTVideoDecoderRef *));
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession, CFDictionaryRef);
/*
 * 2026-11-27: three arguments, not two: VTDecoderSessionCreatePixelBuffer(session, x1, &out) is a tail call of
 * VTDecoderSessionCreatePixelBufferWithOptions(session, x1, NULL options, &out); x1 is NULL here (an allocator, as far as
 * the code shows). With two, CoreVideo took &out for x1 and videocodecd crashed copying the IOSurface properties.
 */
extern OSStatus VTDecoderSessionCreatePixelBuffer(VTVideoDecoderSession, CFAllocatorRef, CVPixelBufferRef *);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession, VTVideoDecoderFrame, OSStatus, VTDecodeInfoFlags,
    CVImageBufferRef);
extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
extern const CFStringRef kVTVideoDecoderInfo_Rating;

#define kVTInvalidSessionErr            (-12903)
#define kVTAllocationFailedErr          (-12904)
#define kVTVideoDecoderBadDataErr       (-12909)
#define kVTVideoDecoderMalfunctionErr   (-12911)
#define kVTCouldNotFindVideoDecoderErr  (-12906)
#define kVTPropertyNotSupportedErr      (-12900)
#define kVTDecodeInfo_FrameDropped      (1u << 1)

/* ---- log ---------------------------------------------------------------------------------------------------------- */

static void
say(const char *format, ...)
{
	int fd = open("/var/local/vt.log", O_WRONLY | O_APPEND);
	if (fd < 0) {
		return;
	}
	char line[512];
	int n = snprintf(line, sizeof(line), "VT[%d %s]: ", getpid(), getprogname());
	va_list ap;
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(fd, line, (size_t)n);
	close(fd);
}

/* ---- the decoder -------------------------------------------------------------------------------------------------- */

#define MAX_PENDING 64

typedef struct {
	pthread_mutex_t lock;
	FourCharCode codec;
	VTVideoDecoderSession session;
	CMVideoFormatDescriptionRef format;
	AVCodecContext *av;
	AVPacket *packet;
	AVFrame *frame;
	OSType pixel_format;            /* of the session's buffers, set when the first picture's format is known */
	int buffer_width, buffer_height;
	VTVideoDecoderFrame pending[MAX_PENDING];       /* tokens handed to FFmpeg whose picture has not come out yet */
	unsigned pending_count;
	uint64_t frames_in, frames_out, us_in_decode;
	int said_format;
} SweetDecoder;

static SweetDecoder *
storage(VTVideoDecoderRef d)
{
	SweetDecoder **slot = CMBaseObjectGetDerivedStorage(d);
	return slot ? *slot : NULL;
}

static uint64_t
now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void
pending_add(SweetDecoder *s, VTVideoDecoderFrame token)
{
	if (s->pending_count == MAX_PENDING) {
		/* the oldest has waited too long for a picture: give it up */
		VTDecoderSessionEmitDecodedFrame(s->session, s->pending[0], noErr, kVTDecodeInfo_FrameDropped, NULL);
		memmove(&s->pending[0], &s->pending[1], sizeof(s->pending[0]) * (MAX_PENDING - 1));
		s->pending_count--;
	}
	s->pending[s->pending_count++] = token;
}

static int
pending_take(SweetDecoder *s, VTVideoDecoderFrame token)
{
	for (unsigned i = 0; i < s->pending_count; i++) {
		if (s->pending[i] == token) {
			memmove(&s->pending[i], &s->pending[i + 1], sizeof(s->pending[0]) * (s->pending_count - i - 1));
			s->pending_count--;
			return 1;
		}
	}
	return 0;
}

static void
pending_drop_all(SweetDecoder *s)
{
	for (unsigned i = 0; i < s->pending_count; i++) {
		VTDecoderSessionEmitDecodedFrame(s->session, s->pending[i], noErr, kVTDecodeInfo_FrameDropped, NULL);
	}
	s->pending_count = 0;
}

static void
set_number(CFMutableDictionaryRef d, CFStringRef key, int32_t value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

/* the session's buffers: pixel format and size of the pictures, IOSurface-backed */
static int
buffers_for(SweetDecoder *s, OSType format, int width, int height)
{
	if (format == s->pixel_format && width == s->buffer_width && height == s->buffer_height) {
		return 1;
	}
	CFMutableDictionaryRef a = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	set_number(a, kCVPixelBufferPixelFormatTypeKey, (int32_t)format);
	set_number(a, kCVPixelBufferWidthKey, width);
	set_number(a, kCVPixelBufferHeightKey, height);
	CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, surface);
	OSStatus status = VTDecoderSessionSetPixelBufferAttributes(s->session, a);
	CFRelease(surface);
	CFRelease(a);
	if (status != noErr) {
		say("pixel buffer attributes %.4s %dx%d refused: %d", (const char *)&(OSType){ CFSwapInt32HostToBig(format) }, width,
		    height, (int)status);
		return 0;
	}
	s->pixel_format = format;
	s->buffer_width = width;
	s->buffer_height = height;
	return 1;
}

/* FFmpeg's planar 4:2:0 picture into a bi-planar CVPixelBuffer (luma, then chroma pairs) */
static OSStatus
picture_to_buffer(SweetDecoder *s, const AVFrame *f, CVPixelBufferRef *out)
{
	const enum AVPixelFormat pf = f->format;
	const int ten = pf == AV_PIX_FMT_YUV420P10LE;
	if (pf != AV_PIX_FMT_YUV420P && pf != AV_PIX_FMT_YUVJ420P && !ten) {
		if (!s->said_format) {
			s->said_format = 1;
			say("picture format %s not handled (4:2:0 8 / 10 bit only)", av_get_pix_fmt_name(pf));
		}
		return kVTVideoDecoderBadDataErr;
	}
	const int full = pf == AV_PIX_FMT_YUVJ420P || f->color_range == AVCOL_RANGE_JPEG;
	const OSType format = ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange :
	    full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	if (!buffers_for(s, format, f->width, f->height)) {
		return kVTAllocationFailedErr;
	}
	CVPixelBufferRef buffer = NULL;
	OSStatus status = VTDecoderSessionCreatePixelBuffer(s->session, NULL, &buffer);
	if (status != noErr || buffer == NULL) {
		say("no pixel buffer from the session: %d", (int)status);
		return status ? status : kVTAllocationFailedErr;
	}
	CVPixelBufferLockBaseAddress(buffer, 0);
	uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(buffer, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(buffer, 1);
	const size_t y_row = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0), uv_row = CVPixelBufferGetBytesPerRowOfPlane(buffer, 1);
	const int w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
	if (!ten) {
		for (int r = 0; r < h; r++) {
			memcpy(y + (size_t)r * y_row, f->data[0] + (size_t)r * f->linesize[0], (size_t)w);
		}
		for (int r = 0; r < ch; r++) {
			const uint8_t *u = f->data[1] + (size_t)r * f->linesize[1], *v = f->data[2] + (size_t)r * f->linesize[2];
			uint8_t *to = uv + (size_t)r * uv_row;
			for (int x = 0; x < cw; x++) {
				to[2 * x] = u[x];
				to[2 * x + 1] = v[x];
			}
		}
	} else {
		/* 'x420': 10 bits in the top of each 16-bit sample */
		for (int r = 0; r < h; r++) {
			const uint16_t *from = (const uint16_t *)(f->data[0] + (size_t)r * f->linesize[0]);
			uint16_t *to = (uint16_t *)(y + (size_t)r * y_row);
			for (int x = 0; x < w; x++) {
				to[x] = (uint16_t)(from[x] << 6);
			}
		}
		for (int r = 0; r < ch; r++) {
			const uint16_t *u = (const uint16_t *)(f->data[1] + (size_t)r * f->linesize[1]);
			const uint16_t *v = (const uint16_t *)(f->data[2] + (size_t)r * f->linesize[2]);
			uint16_t *to = (uint16_t *)(uv + (size_t)r * uv_row);
			for (int x = 0; x < cw; x++) {
				to[2 * x] = (uint16_t)(u[x] << 6);
				to[2 * x + 1] = (uint16_t)(v[x] << 6);
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(buffer, 0);
	*out = buffer;
	return noErr;
}

/* every picture FFmpeg has ready, each to the frame token its packet came with */
static void
emit_ready(SweetDecoder *s)
{
	for (;;) {
		int r = avcodec_receive_frame(s->av, s->frame);
		if (r != 0) {
			return;         /* EAGAIN: wants more input; EOF: drained */
		}
		VTVideoDecoderFrame token = (VTVideoDecoderFrame)s->frame->opaque;
		if (token != NULL && pending_take(s, token)) {
			CVPixelBufferRef buffer = NULL;
			OSStatus status = picture_to_buffer(s, s->frame, &buffer);
			VTDecoderSessionEmitDecodedFrame(s->session, token, status, status ? kVTDecodeInfo_FrameDropped : 0, buffer);
			if (buffer != NULL) {
				CVPixelBufferRelease(buffer);
			}
			s->frames_out++;
		}
		av_frame_unref(s->frame);
	}
}

static void
codec_close(SweetDecoder *s)
{
	if (s->av != NULL) {
		avcodec_free_context(&s->av);
	}
	av_packet_free(&s->packet);
	av_frame_free(&s->frame);
}

/* the format description's codec configuration (avcC / hvcC) as FFmpeg's extradata */
static int
codec_open(SweetDecoder *s, CMVideoFormatDescriptionRef format)
{
	const enum AVCodecID id = s->codec == kCMVideoCodecType_HEVC ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
	const AVCodec *codec = avcodec_find_decoder(id);
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef config = atoms ? CFDictionaryGetValue(atoms, id == AV_CODEC_ID_HEVC ? CFSTR("hvcC") : CFSTR("avcC")) : NULL;
	if (codec == NULL || config == NULL || CFGetTypeID(config) != CFDataGetTypeID() || CFDataGetLength(config) < 7) {
		say("%.4s: no %s configuration in the format description", (const char *)&(OSType){ CFSwapInt32HostToBig(s->codec) },
		    id == AV_CODEC_ID_HEVC ? "hvcC" : "avcC");
		return 0;
	}
	s->av = avcodec_alloc_context3(codec);
	s->packet = av_packet_alloc();
	s->frame = av_frame_alloc();
	if (s->av == NULL || s->packet == NULL || s->frame == NULL) {
		codec_close(s);
		return 0;
	}
	const CFIndex length = CFDataGetLength(config);
	s->av->extradata = av_mallocz((size_t)length + AV_INPUT_BUFFER_PADDING_SIZE);
	memcpy(s->av->extradata, CFDataGetBytePtr(config), (size_t)length);
	s->av->extradata_size = (int)length;
	const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
	s->av->width = size.width;
	s->av->height = size.height;
	s->av->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
	/*
	 * 2026-11-27: no output delay. VideoToolbox's clients (YouTube's player, Unity's asset reader) send a frame and wait
	 * for its picture before the next; frame threads (a picture comes out N - 1 packets later) and FFmpeg's display-order
	 * reordering held every picture back until the 10 s drain: one frame every 10 s. Apple's decoders hand each picture
	 * back in decode order (the client orders them by time), as LOW_DELAY does; it also turns frame threads off. Slice
	 * threads still help streams with several slices.
	 */
	s->av->flags |= AV_CODEC_FLAG_LOW_DELAY;
	s->av->thread_count = 4;
	s->av->thread_type = FF_THREAD_SLICE;
	/*
	 * 2026-11-27: LOW_DELAY is not enough. FFmpeg's h264 and hevc decoders still hold pictures back for display order when
	 * the SPS asks for reordering, so a picture comes out one or more packets after its own; a synchronous
	 * VTDecompressionSession marks a frame failed (-12911, frame dropped) when its picture is not emitted before
	 * decodeFrame returns, and drops the late one (userland/jb/vtleak, Bridge outro: 239 emitted, 110 accepted; Safari
	 * stopped after 1 frame in, 0 out). The decode_order option (our FFmpeg patch, outputs/codex-ffmpeg-decode-order.md)
	 * hands every picture out right after its own packet, in decode order, as Apple's decoders do. Without the patch the
	 * option is left over and this says so.
	 */
	AVDictionary *options = NULL;
	av_dict_set(&options, "decode_order", "1", 0);         /* h264 and hevc */
	int r = avcodec_open2(s->av, codec, &options);
	const int decode_order = av_dict_get(options, "decode_order", NULL, 0) == NULL;
	av_dict_free(&options);
	if (r < 0) {
		say("avcodec_open2 %s: %d", codec->name, r);
		codec_close(s);
		return 0;
	}
	say("%s %dx%d: FFmpeg %s, %d slice threads, low delay%s", codec->name, size.width, size.height, av_version_info(),
	    s->av->thread_count, decode_order ? ", decode order" : " (no decode_order option in this FFmpeg: reordered pictures come out late)");
	return 1;
}

/* ---- the class slots ---------------------------------------------------------------------------------------------- */

static OSStatus
dec_start_session(VTVideoDecoderRef d, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format)
{
	SweetDecoder *s = storage(d);
	if (s == NULL) {
		return kVTInvalidSessionErr;
	}
	pthread_mutex_lock(&s->lock);
	s->session = session;
	if (s->format != NULL) {
		CFRelease(s->format);
	}
	s->format = (CMVideoFormatDescriptionRef)CFRetain(format);
	codec_close(s);
	const int ok = codec_open(s, format);
	pthread_mutex_unlock(&s->lock);
	/* refused: VideoToolbox goes on to the next decoder (VCP) */
	return ok ? noErr : kVTCouldNotFindVideoDecoderErr;
}

static OSStatus
dec_decode_frame(VTVideoDecoderRef d, VTVideoDecoderFrame token, CMSampleBufferRef sample, VTDecodeFrameFlags flags,
    VTDecodeInfoFlags *info)
{
	SweetDecoder *s = storage(d);
	(void)flags;
	if (info != NULL) {
		*info = 0;
	}
	if (s == NULL || s->av == NULL) {
		return kVTInvalidSessionErr;
	}
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	size_t length = block ? CMBlockBufferGetDataLength(block) : 0;
	if (length == 0) {
		VTDecoderSessionEmitDecodedFrame(s->session, token, noErr, kVTDecodeInfo_FrameDropped, NULL);
		return noErr;
	}
	pthread_mutex_lock(&s->lock);
	const uint64_t began = now_us();
	OSStatus status = noErr;
	if (av_new_packet(s->packet, (int)length) < 0 ||
	    CMBlockBufferCopyDataBytes(block, 0, length, s->packet->data) != kCMBlockBufferNoErr) {
		av_packet_unref(s->packet);
		status = kVTAllocationFailedErr;
	} else {
		s->packet->opaque = token;
		pending_add(s, token);
		s->frames_in++;
		int r = avcodec_send_packet(s->av, s->packet);
		if (r == AVERROR(EAGAIN)) {
			emit_ready(s);          /* full: take pictures out, then the packet goes in */
			r = avcodec_send_packet(s->av, s->packet);
		}
		av_packet_unref(s->packet);
		if (r < 0) {
			if (pending_take(s, token)) {
				VTDecoderSessionEmitDecodedFrame(s->session, token, kVTVideoDecoderBadDataErr, kVTDecodeInfo_FrameDropped, NULL);
			}
		}
		emit_ready(s);
	}
	s->us_in_decode += now_us() - began;
	if (s->frames_in == 1 || s->frames_in % 300 == 0) {
		say("%llu frames in, %llu out, %llu us a frame", (unsigned long long)s->frames_in, (unsigned long long)s->frames_out,
		    (unsigned long long)(s->us_in_decode / s->frames_in));
	}
	pthread_mutex_unlock(&s->lock);
	return status;
}

static OSStatus
dec_finish_delayed_frames(VTVideoDecoderRef d)
{
	SweetDecoder *s = storage(d);
	if (s == NULL || s->av == NULL) {
		return kVTInvalidSessionErr;
	}
	pthread_mutex_lock(&s->lock);
	avcodec_send_packet(s->av, NULL);       /* drain */
	emit_ready(s);
	pending_drop_all(s);
	avcodec_flush_buffers(s->av);           /* and take packets again */
	pthread_mutex_unlock(&s->lock);
	return noErr;
}

static Boolean
dec_can_accept_format(VTVideoDecoderRef d, CMFormatDescriptionRef format)
{
	SweetDecoder *s = storage(d);
	return s != NULL && s->format != NULL && CMFormatDescriptionEqual(s->format, format);
}

static OSStatus
dec_copy_supported_properties(VTVideoDecoderRef d, CFDictionaryRef *out)
{
	(void)d;
	*out = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	return noErr;
}

static OSStatus
base_invalidate(CMBaseObjectRef d)
{
	SweetDecoder *s = storage(d);
	if (s == NULL) {
		return noErr;
	}
	pthread_mutex_lock(&s->lock);
	if (s->session != NULL) {
		pending_drop_all(s);
	}
	const int was_open = s->av != NULL;
	codec_close(s);
	if (was_open && s->frames_in != 0) {
		say("decoder goes: %llu frames in, %llu out, %llu us a frame", (unsigned long long)s->frames_in,
		    (unsigned long long)s->frames_out, (unsigned long long)(s->us_in_decode / s->frames_in));
	}
	pthread_mutex_unlock(&s->lock);
	return noErr;
}

static void
base_finalize(CMBaseObjectRef d)
{
	SweetDecoder **slot = CMBaseObjectGetDerivedStorage(d);
	SweetDecoder *s = slot ? *slot : NULL;
	if (s == NULL) {
		return;
	}
	base_invalidate(d);
	if (s->format != NULL) {
		CFRelease(s->format);
	}
	pthread_mutex_destroy(&s->lock);
	free(s);
	*slot = NULL;
}

static CFStringRef
base_copy_debug_description(CMBaseObjectRef d)
{
	SweetDecoder *s = storage(d);
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<sweet FFmpeg video decoder %p: %.4s>"), (void *)d,
	    s ? (const char *)&(OSType){ CFSwapInt32HostToBig(s->codec) } : "????");
}

static OSStatus
base_copy_property(CMBaseObjectRef d, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	(void)d;
	(void)key;
	(void)allocator;
	(void)out;
	return kVTPropertyNotSupportedErr;
}

static OSStatus
base_set_property(CMBaseObjectRef d, CFStringRef key, CFTypeRef value)
{
	(void)d;
	(void)key;
	(void)value;
	return kVTPropertyNotSupportedErr;
}

static const SweetBaseClass sweet_base_class = {
	1, sizeof(SweetDecoder *), NULL, base_invalidate, base_finalize, base_copy_debug_description, base_copy_property,
	base_set_property, NULL, NULL
};
static const SweetDecoderClass sweet_decoder_class = {
	3, dec_start_session, dec_decode_frame, dec_copy_supported_properties, NULL, NULL, dec_can_accept_format,
	dec_finish_delayed_frames, NULL, NULL, NULL
};
static const SweetDecoderVTable sweet_vtable = { NULL, &sweet_base_class, &sweet_decoder_class };

static OSStatus
sweet_create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
	CMBaseObjectRef d = NULL;
	OSStatus status = CMDerivedObjectCreate(allocator, &sweet_vtable, VTVideoDecoderGetClassID(), &d);
	if (status != noErr || d == NULL) {
		say("CMDerivedObjectCreate: %d", (int)status);
		return status ? status : kVTAllocationFailedErr;
	}
	SweetDecoder *s = calloc(1, sizeof(*s));
	if (s == NULL) {
		CFRelease(d);
		return kVTAllocationFailedErr;
	}
	pthread_mutex_init(&s->lock, NULL);
	s->codec = codec;
	*(SweetDecoder **)CMBaseObjectGetDerivedStorage(d) = s;
	*out = d;
	return noErr;
}

/* ---- registration ------------------------------------------------------------------------------------------------- */

static void
register_codec(FourCharCode codec, CFStringRef id)
{
	CFMutableDictionaryRef info = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(info, kVTVideoDecoder_IsHardwareAccelerated, kCFBooleanFalse);
	set_number(info, kVTVideoDecoderInfo_Rating, 100);
	CFDictionarySetValue(info, CFSTR("CMClassImplementationID"), id);
	OSStatus status = VTRegisterVideoDecoderWithInfo(codec, info, sweet_create_instance);
	CFRelease(info);
	say("registered %.4s (Rating 100): %d", (const char *)&(OSType){ CFSwapInt32HostToBig(codec) }, (int)status);
}

/* the name VideoToolbox's loader looks for in /System/Library/VideoDecoders/ExampleIPB.videodecoder */
__attribute__((visibility("default"))) void
ExampleIPBDecoderRegister(void)
{
	register_codec(kCMVideoCodecType_H264, CFSTR("com.sweet.videodecoder.ffmpeg.h264"));
	register_codec(kCMVideoCodecType_HEVC, CFSTR("com.sweet.videodecoder.ffmpeg.hevc"));
}
