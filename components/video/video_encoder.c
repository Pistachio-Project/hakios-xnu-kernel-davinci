/*
 * HakiosVideoEncoder: VideoToolbox's encoder for the phone's own video hardware (Venus, drivers/board/sm7150_venus.c),
 * the other half of video_decoder.c.
 *
 * How VideoToolbox finds it: libhakios-heic.dylib (components/media/inject_heic.c), which videocodecd starts with, loads it from
 * /hakios/lib and calls hakios_video_encoder_register. (VideoToolbox's own list has a free place for a plug-in, as for the
 * decoder, but in /System/Library/VideoEncoders: empty in the system, so the phone's volume has no such directory to bind
 * over.) Encoders for a codec are sorted hardware first (vtSortRegistryItemsByVideoEncoderRating), and one whose creation or
 * StartSession fails is followed by the next (VTCompressionSessionCreateWithOptions): whatever is refused here is encoded by
 * VideoToolbox's software.
 *
 * The class is laid out as VideoToolbox's own TestIPB encoder (kTestIPBVideoEncoder_VideoEncoderClass; Apple's hardware one,
 * AVE_Plugin_AVC, has the same), version 4, each pointer signed with its field's discriminator.
 *
 * Encoding: the kernel's service HakiosVideo (drivers/iokit/BoardVideo.cpp), one session at a time, a decoder's
 * included: while another has it, StartSession declines. The session is started there, with the settings by default, so that a
 * refusal still finds the software encoder; the client sets its own after that, and the first frame (or
 * PrepareToEncodeFrames) starts it again when they are others. A frame is encoded before EncodeFrame returns (the
 * firmware's low latency mode, no B frames: one picture in, its stream out). The stream comes as Annex B with the parameter
 * sets before each IDR; they become the format description, the slices a sample with 4-byte lengths.
 *
 * boot-arg hakios_venc=0: not used (on by default; with venus=7): H.264 is registered. hakios_vhevcenc=1 as well: HEVC (Main, 8-bit) too;
 * without it HEIC images, which are HEVC encodes, stay VideoToolbox's software encoder's.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include "annexb.h"
#include "video_common.h"

typedef struct OpaqueVTVideoEncoder *VTVideoEncoderRef;
typedef struct OpaqueVTVideoEncoderSession *VTVideoEncoderSession;
typedef struct OpaqueVTVideoEncoderFrame *VTVideoEncoderFrame;
typedef OSStatus (*VTVideoEncoderCreateFn)(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out);

extern OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode codec, CFDictionaryRef info, VTVideoEncoderCreateFn create);
extern const CFStringRef kVTVideoEncoder_IsHardwareAccelerated;
extern const CFStringRef kVTPropertyReadWriteStatus_ReadWrite;
/* (in the SDK's header only for macOS; exported on iOS too) */
extern const CFStringRef kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder;
extern const void *VTVideoEncoderGetClassID(void);
extern OSStatus VTEncoderSessionSetPixelBufferAttributes(VTVideoEncoderSession session, CFDictionaryRef attributes);
extern OSStatus VTEncoderSessionCreateVideoFormatDescription(VTVideoEncoderSession session, CMVideoCodecType codec,
    int32_t width, int32_t height, CFDictionaryRef extensions, CMVideoFormatDescriptionRef *out);
extern OSStatus VTEncoderSessionEmitEncodedFrame(VTVideoEncoderSession session, VTVideoEncoderFrame frame, OSStatus status,
    VTEncodeInfoFlags flags, CMSampleBufferRef sample);

struct encoder_class {
	uintptr_t version;
	OSStatus (*FN(0x6411) start_session)(void *, VTVideoEncoderSession, CMVideoDimensions, const void *);
	OSStatus (*FN(0x89f7) encode_frame)(void *, VTVideoEncoderFrame, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef,
	    VTEncodeInfoFlags *);
	OSStatus (*FN(0x434e) complete_frames)(void *, CMTime);
	OSStatus (*FN(0x78fe) copy_supported_properties)(void *, CFDictionaryRef *);
	void *set_properties, *copy_serializable_properties;
	OSStatus (*FN(0x3929) prepare)(void *);
	void *rest[14];                 /* passes, tiles, frames of several images (+0xa8): none */
};
_Static_assert(sizeof(struct encoder_class) == 0xb0, "the class as VideoToolbox reads it");

struct vtable {
	void *reserved;
	const struct base_class *DP(0xb911) base;
	const struct encoder_class *DP(0x76b) encoder;
};

/* what the kernel's session is started with (BoardVideo.cpp, selector 6, in this order after the size and the codec) */
struct settings {
	uint64_t fps, bitrate, gop, profile;
};

struct encoder {
	VTVideoEncoderSession session;
	io_connect_t kernel;
	bool hevc, open, changed;
	CMVideoDimensions size;
	struct settings now;            /* the running session's */
	CFMutableDictionaryRef set;     /* the properties the client has set, as it gave them */
	uint8_t *stream;                /* one frame's, Annex B */
	uint64_t room;
	CMVideoFormatDescriptionRef format;
	uint8_t *params;                /* the parameter sets `format' is of */
	size_t params_len;
};

static struct base_class base_class;
static struct encoder_class encoder_class;
static struct vtable vtable;
static bool enabled;

#define KEYS 11
/* what the client may set: the rate, the key frames and the profile are followed; the rest is taken as it asks for nothing
 * this encoder does otherwise (there are never B frames; the rate control is CBR, inside any limit of the same rate) */
static CFStringRef
key_of(int i)
{
	const CFStringRef keys[KEYS] = {
		kVTCompressionPropertyKey_AverageBitRate, kVTCompressionPropertyKey_DataRateLimits,
		kVTCompressionPropertyKey_ExpectedFrameRate, kVTCompressionPropertyKey_MaxKeyFrameInterval,
		kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, kVTCompressionPropertyKey_AllowTemporalCompression,
		kVTCompressionPropertyKey_ProfileLevel, kVTCompressionPropertyKey_AllowFrameReordering,
		kVTCompressionPropertyKey_AllowOpenGOP, kVTCompressionPropertyKey_RealTime,
		kVTCompressionPropertyKey_MaximizePowerEfficiency,
	};

	return keys[i];
}

static double
number(const struct encoder *e, CFStringRef key, double otherwise)
{
	CFTypeRef n = e->set != NULL ? CFDictionaryGetValue(e->set, key) : NULL;
	double v = 0;

	return n != NULL && CFGetTypeID(n) == CFNumberGetTypeID() && CFNumberGetValue(n, kCFNumberDoubleType, &v) && v > 0 ? v :
	    otherwise;
}

static bool
has_prefix(CFTypeRef string, CFStringRef prefix)
{
	return CFStringHasPrefix((CFStringRef)string, prefix);
}

/* the firmware's profile (HFI_H264_PROFILE_, HFI_HEVC_PROFILE_MAIN) for VideoToolbox's name; 0: none of ours. The level in the name
 * is not taken: the kernel gives the lowest that holds the picture and the rate */
static uint64_t
profile_of(CFTypeRef name, bool hevc)
{
	if (name == NULL || CFGetTypeID(name) != CFStringGetTypeID()) {
		return 0;
	}
	if (hevc) {
		return has_prefix(name, CFSTR("HEVC_Main_")) ? 1 : 0;
	}
	return has_prefix(name, CFSTR("H264_Baseline_")) || has_prefix(name, CFSTR("H264_ConstrainedBaseline_")) ? 1 :
	    has_prefix(name, CFSTR("H264_Main_")) ? 2 :
	    has_prefix(name, CFSTR("H264_High_")) || has_prefix(name, CFSTR("H264_ConstrainedHigh_")) ? 4 : 0;
}

/* the client's properties as the kernel takes them (venus_hfi_encode.h's limits) */
static struct settings
wanted(const struct encoder *e)
{
	struct settings s;
	double fps = number(e, kVTCompressionPropertyKey_ExpectedFrameRate, 30), rate, gop, seconds;
	CFTypeRef limits = e->set != NULL ? CFDictionaryGetValue(e->set, kVTCompressionPropertyKey_DataRateLimits) : NULL;
	CFTypeRef name = e->set != NULL ? CFDictionaryGetValue(e->set, kVTCompressionPropertyKey_ProfileLevel) : NULL;

	fps = fps < 1 ? 1 : fps > 120 ? 120 : fps;
	s.fps = (uint64_t)(fps + 0.5);
	/* (nothing asked for: a tenth of a bit a pixel, 6 Mbit/s for 1080p30) */
	rate = number(e, kVTCompressionPropertyKey_AverageBitRate, (double)e->size.width * e->size.height * fps / 10);
	if (limits != NULL && CFGetTypeID(limits) == CFArrayGetTypeID() && CFArrayGetCount(limits) >= 2) {
		CFTypeRef b = CFArrayGetValueAtIndex(limits, 0), t = CFArrayGetValueAtIndex(limits, 1);
		double bytes = 0, over = 0;

		if (CFGetTypeID(b) == CFNumberGetTypeID() && CFGetTypeID(t) == CFNumberGetTypeID() &&
		    CFNumberGetValue(b, kCFNumberDoubleType, &bytes) && CFNumberGetValue(t, kCFNumberDoubleType, &over) &&
		    bytes > 0 && over > 0 && bytes * 8 / over < rate) {
			rate = bytes * 8 / over;
		}
	}
	s.bitrate = (uint64_t)(rate < 64000 ? 64000 : rate > 60000000 ? 60000000 : rate);
	/* (0 frames or seconds: no limit asked for; two seconds without either) */
	gop = number(e, kVTCompressionPropertyKey_MaxKeyFrameInterval, 0);
	seconds = number(e, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 0);
	if (gop == 0 && seconds == 0) {
		seconds = 2;
	}
	if (seconds != 0 && (gop == 0 || seconds * fps < gop)) {
		gop = seconds * fps;
	}
	if (e->set != NULL && CFDictionaryGetValue(e->set, kVTCompressionPropertyKey_AllowTemporalCompression) == kCFBooleanFalse) {
		gop = 1;
	}
	s.gop = (uint64_t)(gop < 1 ? 1 : gop > 0x10000 ? 0x10000 : gop);
	s.profile = name != NULL ? profile_of(name, e->hevc) : e->hevc ? 1 : 4;
	return s;
}

static void
kernel_close(struct encoder *e)
{
	if (e->open) {
		IOConnectCallScalarMethod(e->kernel, 3, NULL, 0, NULL, NULL);
		e->open = false;
	}
}

static bool
kernel_open(struct encoder *e, struct settings s)
{
	const uint64_t in[7] = { (uint64_t)e->size.width, (uint64_t)e->size.height, e->hevc ? 1 : 0, s.fps, s.bitrate, s.gop, s.profile };
	uint64_t room = 0;
	uint32_t n = 1;
	uint8_t *more;

	/* (one running is ended by the same call, so that no other client gets the hardware in between) */
	e->open = false;
	if (e->kernel == MACH_PORT_NULL || IOConnectCallScalarMethod(e->kernel, 6, in, 7, &room, &n) != KERN_SUCCESS) {
		return false;
	}
	e->open = true;
	e->now = s;
	more = room != 0 && room <= UINT32_MAX ? realloc(e->stream, (size_t)room) : NULL;
	if (more == NULL) {
		kernel_close(e);
		return false;
	}
	e->stream = more;
	e->room = room;
	return true;
}

/* the kernel's session as the client has set it by now: the rate changed in it, or for anything else a new one */
static OSStatus
follow(struct encoder *e)
{
	struct settings s;

	if (!e->changed && e->open) {
		return 0;
	}
	s = wanted(e);
	if (e->open && s.gop == e->now.gop && s.profile == e->now.profile) {
		const uint64_t in[2] = { s.bitrate, s.fps };

		/* (refused when they need a higher level: a new session then) */
		if ((s.fps != e->now.fps || s.bitrate != e->now.bitrate) &&
		    IOConnectCallScalarMethod(e->kernel, 8, in, 2, NULL, NULL) != KERN_SUCCESS && !kernel_open(e, s)) {
			return kVTVideoEncoderMalfunctionErr;
		}
		e->now = s;
	} else if (!kernel_open(e, s)) {
		return kVTVideoEncoderMalfunctionErr;
	}
	e->changed = false;
	return 0;
}

static void
shut(struct encoder *e)
{
	kernel_close(e);
	if (e->kernel != MACH_PORT_NULL) {
		IOServiceClose(e->kernel);
		e->kernel = MACH_PORT_NULL;
	}
}

static OSStatus
invalidate(void *object)
{
	shut(CMBaseObjectGetDerivedStorage(object));
	return 0;
}

static void
finalize(void *object)
{
	struct encoder *e = CMBaseObjectGetDerivedStorage(object);

	shut(e);
	free(e->stream);
	free(e->params);
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	if (e->set != NULL) {
		CFRelease(e->set);
	}
}

static OSStatus
copy_property(void *object, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct encoder *e = CMBaseObjectGetDerivedStorage(object);

	(void)allocator;
	if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
		*(CFTypeRef *)out = kCFBooleanTrue;
		return 0;
	}
	for (int i = 0; i < KEYS; i++) {
		if (CFEqual(key, key_of(i))) {
			CFTypeRef v = e->set != NULL ? CFDictionaryGetValue(e->set, key) : NULL;

			*(CFTypeRef *)out = v != NULL ? CFRetain(v) : NULL;
			return 0;
		}
	}
	return kVTPropertyNotSupportedErr;
}

static OSStatus
set_property(void *object, CFStringRef key, CFTypeRef value)
{
	struct encoder *e = CMBaseObjectGetDerivedStorage(object);

	for (int i = 0; i < KEYS; i++) {
		if (!CFEqual(key, key_of(i))) {
			continue;
		}
		if (e->set == NULL) {
			return kVTAllocationFailedErr;
		}
		if (value == NULL) {
			CFDictionaryRemoveValue(e->set, key);
		} else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel) && profile_of(value, e->hevc) == 0) {
			return kVTPropertyNotSupportedErr;      /* (Main 10, High 4:2:2...: not made out to be what they are not) */
		} else {
			CFDictionarySetValue(e->set, key, value);
		}
		e->changed = true;
		return 0;
	}
	return kVTPropertyNotSupportedErr;
}

static OSStatus
copy_supported_properties(void *object, CFDictionaryRef *out)
{
	const void *k[2] = { kVTPropertyReadWriteStatusKey, kVTPropertyTypeKey };
	const void *rw[1] = { kVTPropertyReadWriteStatus_ReadWrite };
	const void *ro[2] = { kVTPropertyReadWriteStatus_ReadOnly, kVTPropertyType_Boolean };
	CFDictionaryRef settable = CFDictionaryCreate(NULL, k, rw, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef hardware = CFDictionaryCreate(NULL, k, ro, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	(void)object;
	for (int i = 0; i < KEYS; i++) {
		CFDictionarySetValue(all, key_of(i), settable);
	}
	CFDictionarySetValue(all, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, hardware);
	CFRelease(settable);
	CFRelease(hardware);
	*out = all;
	return 0;
}

/* NV12 as Venus reads it in place: rows of a multiple of 128 bytes, the chroma plane after a multiple of 32 rows, on a page */
static OSStatus
start_session(void *object, VTVideoEncoderSession session, CMVideoDimensions size, const void *unused)
{
	struct encoder *e = CMBaseObjectGetDerivedStorage(object);
	CFDictionaryRef surface;
	CFMutableDictionaryRef a;
	OSStatus status;
	char line[160];

	(void)unused;
	e->session = session;
	e->size = size;
	e->changed = false;
	if (!kernel_open(e, wanted(e))) {
		snprintf(line, sizeof(line), "hakios-venc: %s: the hardware would not encode %dx%d: declined\n", getprogname(), size.width,
		    size.height);
		say(line);
		shut(e);
		return kVTCouldNotFindVideoEncoderErr;
	}
	a = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	/* (full range is converted by VideoToolbox first: the stream does not say its range, and players take it for video range) */
	put_int(a, kCVPixelBufferPixelFormatTypeKey, (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
	put_int(a, kCVPixelBufferWidthKey, size.width);
	put_int(a, kCVPixelBufferHeightKey, size.height);
	put_int(a, kCVPixelBufferBytesPerRowAlignmentKey, 128);
	put_int(a, kCVPixelBufferPlaneAlignmentKey, 4096);
	put_int(a, kCVPixelBufferExtendedPixelsBottomKey, ((size.height + 31) & ~31) - size.height);
	CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, surface);
	status = VTEncoderSessionSetPixelBufferAttributes(session, a);
	CFRelease(surface);
	CFRelease(a);
	return status;
}

static OSStatus
prepare(void *object)
{
	return follow(CMBaseObjectGetDerivedStorage(object));
}

/* the format description of the stream's parameter sets (Annex B, `len' bytes in all), made again only when they are others */
static OSStatus
make_format(struct encoder *e, const uint8_t *stream, size_t len)
{
	const uint8_t *set[8], *nal;
	size_t size[8], n = 0, at = 0, unit = 0, total = 0;
	CMVideoFormatDescriptionRef plain = NULL;
	CFDictionaryRef extensions;
	uint8_t *all;
	OSStatus status;

	while (n < 8 && (nal = annexb_next(stream, len, &at, &unit)) != NULL) {
		if (nal_kind(nal, e->hevc) == NAL_PARAMS) {
			set[n] = nal;
			size[n++] = unit;
			total += 1 + unit;
		}
	}
	if (n == 0) {
		return e->format != NULL ? 0 : kVTVideoEncoderMalfunctionErr;
	}
	if ((all = malloc(total)) == NULL) {
		return kVTAllocationFailedErr;
	}
	at = 0;
	for (size_t i = 0; i < n; i++) {
		all[at++] = 0xff;       /* (between them: no set starts with it) */
		memcpy(all + at, set[i], size[i]);
		at += size[i];
	}
	if (e->format != NULL && e->params_len == total && memcmp(e->params, all, total) == 0) {
		free(all);
		return 0;
	}
	status = e->hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, set, size, 4, NULL, &plain) :
	    CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, set, size, 4, &plain);
	if (status == 0) {
		CMVideoFormatDescriptionRef format = NULL;

		/* (through the session: it adds the client's colours, aperture and the like) */
		extensions = CMFormatDescriptionGetExtensions(plain);
		status = VTEncoderSessionCreateVideoFormatDescription(e->session, e->hevc ? CODEC_HVC1 : CODEC_H264, e->size.width,
		    e->size.height, extensions, &format);
		CFRelease(plain);
		if (status == 0) {
			if (e->format != NULL) {
				CFRelease(e->format);
			}
			free(e->params);
			e->format = format;
			e->params = all;
			e->params_len = total;
			return 0;
		}
	}
	free(all);
	return status;
}

/* the stream's slices as one sample, each after its length */
static OSStatus
make_sample(struct encoder *e, size_t len, CMTime pts, CMTime duration, CMSampleBufferRef *out)
{
	const CMSampleTimingInfo timing = { duration, pts, kCMTimeInvalid };
	const uint8_t *nal;
	size_t at = 0, unit = 0, total = 0, fill = 0;
	bool key = false;
	CMBlockBufferRef block = NULL;
	CFArrayRef attachments;
	OSStatus status;

	while ((nal = annexb_next(e->stream, len, &at, &unit)) != NULL) {
		enum nal_kind kind = nal_kind(nal, e->hevc);

		key |= kind == NAL_KEY;
		total += kind == NAL_PARAMS || kind == NAL_DROP ? 0 : 4 + unit;
	}
	if (total == 0) {
		return kVTVideoEncoderMalfunctionErr;
	}
	if ((key || e->format == NULL) && (status = make_format(e, e->stream, len)) != 0) {
		return status;
	}
	status = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, total, NULL, NULL, 0, total, kCMBlockBufferAssureMemoryNowFlag, &block);
	for (at = 0; status == 0 && (nal = annexb_next(e->stream, len, &at, &unit)) != NULL;) {
		const uint8_t length[4] = { (uint8_t)(unit >> 24), (uint8_t)(unit >> 16), (uint8_t)(unit >> 8), (uint8_t)unit };
		enum nal_kind kind = nal_kind(nal, e->hevc);

		if (kind == NAL_PARAMS || kind == NAL_DROP) {
			continue;
		}
		if ((status = CMBlockBufferReplaceDataBytes(length, block, fill, 4)) == 0) {
			status = CMBlockBufferReplaceDataBytes(nal, block, fill + 4, unit);
		}
		fill += 4 + unit;
	}
	if (status == 0) {
		status = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &total, out);
	}
	if (block != NULL) {
		CFRelease(block);
	}
	if (status == 0 && (attachments = CMSampleBufferGetSampleAttachmentsArray(*out, true)) != NULL && CFArrayGetCount(attachments) > 0) {
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);

		CFDictionarySetValue(d, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
		if (!key) {
			CFDictionarySetValue(d, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
	}
	return status;
}

static OSStatus
encode_frame(void *object, VTVideoEncoderFrame frame, CVPixelBufferRef picture, CMTime pts, CMTime duration,
    CFDictionaryRef options, VTEncodeInfoFlags *info)
{
	struct encoder *e = CMBaseObjectGetDerivedStorage(object);
	IOSurfaceRef surface = CVPixelBufferGetIOSurface(picture);
	CMSampleBufferRef sample = NULL;
	uint64_t in[4], len = 0;
	uint32_t n = 1;
	OSStatus status;
	kern_return_t kr;

	if (info != NULL) {
		*info = 0;
	}
	if (surface == NULL) {
		return kVTPixelTransferNotSupportedErr;
	}
	if ((status = follow(e)) != 0) {
		return status;
	}
	in[0] = IOSurfaceGetID(surface);
	in[1] = options != NULL && CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame) == kCFBooleanTrue;
	in[2] = (uint64_t)(uintptr_t)e->stream;
	in[3] = e->room;
	/* (locked: what the GPU was asked to draw into it is there) */
	CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	kr = IOConnectCallScalarMethod(e->kernel, 7, in, 4, &len, &n);
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	if (kr != KERN_SUCCESS || len > e->room) {
		if (kr != kIOReturnBadArgument && kr != kIOReturnNotFound) {
			kernel_close(e);        /* (that session takes no more pictures: the next frame starts another) */
		}
		return kVTVideoEncoderMalfunctionErr;
	}
	if (len == 0) {
		return VTEncoderSessionEmitEncodedFrame(e->session, frame, 0, kVTEncodeInfo_FrameDropped, NULL);
	}
	if ((status = make_sample(e, (size_t)len, pts, duration, &sample)) == 0) {
		status = VTEncoderSessionEmitEncodedFrame(e->session, frame, 0, 0, sample);
	}
	if (sample != NULL) {
		CFRelease(sample);
	}
	return status;
}

/* every frame is out when its encode_frame returns */
static OSStatus
complete_frames(void *object, CMTime until)
{
	(void)object, (void)until;
	return 0;
}

static OSStatus
create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out)
{
	static bool told;
	/* (opened first, as the decoder does: the kernel counts clients that die with it open and stops opening after a few) */
	io_connect_t kernel = enabled ? open_service() : MACH_PORT_NULL;
	struct encoder *e;
	OSStatus status;

	*out = NULL;
	if (!told) {
		char line[160];

		told = true;
		snprintf(line, sizeof(line), "hakios-venc: %s (%d) asked for a '%c%c%c%c' encoder; %s\n", getprogname(), getpid(), codec >> 24,
		    (codec >> 16) & 0xff, (codec >> 8) & 0xff, codec & 0xff,
		    kernel != MACH_PORT_NULL ? "the hardware's" : "no HakiosVideo service (venus=7), or it is off: declined");
		say(line);
	}
	if (kernel == MACH_PORT_NULL) {
		return kVTCouldNotFindVideoEncoderErr;
	}
	status = CMDerivedObjectCreate(allocator, &vtable, VTVideoEncoderGetClassID(), out);
	if (status != 0 || *out == NULL) {
		IOServiceClose(kernel);
		return status != 0 ? status : kVTAllocationFailedErr;
	}
	e = CMBaseObjectGetDerivedStorage(*out);
	e->kernel = kernel;
	e->hevc = codec != CODEC_H264;
	e->set = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	return 0;
}

__attribute__((visibility("default"))) OSStatus
hakios_video_encoder_register(void)
{
	const void *keys[1] = { kVTVideoEncoder_IsHardwareAccelerated }, *values[1] = { kCFBooleanTrue };
	CFDictionaryRef info;
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	OSStatus status;

	/* hakios_venc=0 turns it off (on by default; with venus=7): H.264 is encoded by the hardware */
	enabled = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && !boot_arg(args, "hakios_venc=0");
	if (!enabled) {
		return 0;
	}
	base_class.version = 1;
	base_class.storage = sizeof(struct encoder);
	base_class.invalidate = invalidate;
	base_class.finalize = finalize;
	base_class.copy_property = copy_property;
	base_class.set_property = set_property;
	encoder_class.version = 4;
	encoder_class.start_session = start_session;
	encoder_class.encode_frame = encode_frame;
	encoder_class.complete_frames = complete_frames;
	encoder_class.copy_supported_properties = copy_supported_properties;
	encoder_class.prepare = prepare;
	vtable.base = &base_class;
	vtable.encoder = &encoder_class;
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	status = VTRegisterVideoEncoderWithInfo(CODEC_H264, info, create_instance);
	/* hakios_vhevcenc=1 (not with hakios_venc=0; off by default): HEVC (Main, 8-bit) too; HEIC images are HEVC encodes and stay software without it */
	if (status == 0 && boot_arg(args, "hakios_vhevcenc=1")) {
		status = VTRegisterVideoEncoderWithInfo(CODEC_HVC1, info, create_instance);
	}
	CFRelease(info);
	say(status == 0 ? "hakios-venc: the hardware's encoder is registered\n" : "hakios-venc: VTRegisterVideoEncoderWithInfo failed\n");
	return status;
}
