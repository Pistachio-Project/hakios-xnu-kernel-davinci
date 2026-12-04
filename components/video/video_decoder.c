/*
 * HakiosVideo: VideoToolbox's decoder for the phone's own video hardware (Venus, drivers/board/sm7150_venus.c).
 *
 * How VideoToolbox finds it: _vtLoadVideoDecodersGuts dlopen()s a fixed list of decoders and calls each one's register
 * function. Apple's are in the dyld shared cache; one place on the list is a decoder no iOS build ships,
 * /System/Library/VideoDecoders/ExampleIPB.videodecoder with ExampleIPBDecoderRegister. init binds
 * /hakios/videodecoders over that directory (system_image_video(); the two metallibs the image has there are copied
 * beside us), so this file is loaded where iOS 27 decodes video: videocodecd, for applications too.
 *
 * Which decoder a session gets: every registered decoder for the codec is sorted by its rating, and a hardware one
 * (kVTVideoDecoder_IsHardwareAccelerated true, as AppleAVD registers) comes before the software one (H264SW registers
 * 'avc1' with it false). AppleAVD registers nothing here (AppleAVDCheckPlatform finds no AppleAVD service). A session
 * that cannot be made with the first decoder is tried with the next, so a decoder that says no costs nothing.
 *
 * The decoder is a CoreMedia derived object of VideoToolbox's decoder class, laid out as iOS 27's own hardware decoder
 * (H264H8.videodecoder: kH264VideoDecoderVTable, its base class and decoder class, read from the shared cache): every
 * pointer in them is signed with address diversity and a discriminator of its field, which the structures below carry
 * (__ptrauth), so they are filled in at run time, where the compiler signs each store.
 *
 * Now: boot-arg hakios_vdec=grey makes it decode every frame as flat grey (the class, the session calls and the
 * pixel buffers proven without the hardware), and it says once per process how the pool's buffers are laid out
 * (whether Venus can write NV12 straight into them). Otherwise it declines, as before.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <fcntl.h>
#include <ptrauth.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
typedef OSStatus (*VTVideoDecoderCreateFn)(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out);

/* (codec, info, create): the dictionary second, as VideoToolbox 27 reads it (x1 to CFDictionaryGetValue) */
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codec, CFDictionaryRef info, VTVideoDecoderCreateFn create);
extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
extern const CFStringRef kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;
extern const void *VTVideoDecoderGetClassID(void);
extern const CFStringRef kVTPropertyTypeKey, kVTPropertyType_Boolean, kVTPropertyReadWriteStatusKey,
    kVTPropertyReadWriteStatus_ReadOnly;
extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession session, CFDictionaryRef attributes);
extern CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(VTVideoDecoderSession session);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession session, VTVideoDecoderFrame frame, OSStatus status,
    uint32_t infoFlags, CVImageBufferRef image);
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const void *vtable, const void *classID, void *out);
extern void *CMBaseObjectGetDerivedStorage(void *object);
extern const char *getprogname(void);

#define kVTCouldNotFindVideoDecoderErr  (-12906)
#define kVTPropertyNotSupportedErr      (-12900)
#define kVTAllocationFailedErr          (-12904)
#define CODEC_H264                      0x61766331u     /* 'avc1' */

#define FN(disc) __ptrauth(ptrauth_key_asia, 1, disc)
#define DP(disc) __ptrauth(ptrauth_key_asda, 1, disc)

/* CoreMedia's base class, version 1 (H264H8's: equal and the barrier empty) */
struct base_class {
	uintptr_t version;
	size_t storage;
	void *equal;
	OSStatus (*FN(0x3af8) invalidate)(void *);
	void (*FN(0x5680) finalize)(void *);
	CFStringRef (*FN(0xf18e) copy_debug_description)(void *);
	OSStatus (*FN(0x9725) copy_property)(void *, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*FN(0x2724) set_property)(void *, CFStringRef, CFTypeRef);
	void *rest[4];
};

/* VideoToolbox's decoder class, version 4: start the session, decode a frame, the properties it has; the tile ones,
 * the serializable ones and the frame with options left empty */
struct decoder_class {
	uintptr_t version;
	OSStatus (*FN(0x7be9) start_session)(void *, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
	OSStatus (*FN(0xaf83) decode_frame)(void *, VTVideoDecoderFrame, CMSampleBufferRef, uint32_t, uint32_t *);
	OSStatus (*FN(0x50eb) copy_supported_properties)(void *, CFDictionaryRef *);
	void *rest[8];
};

struct vtable {
	void *reserved;
	const struct base_class *DP(0xb911) base;
	const struct decoder_class *DP(0x2356) decoder;
};

struct decoder {
	VTVideoDecoderSession session;
	int32_t width, height;
	uint32_t frames;
};

static struct base_class base_class;
static struct decoder_class decoder_class;
static struct vtable vtable;
static int grey;

static void
say(const char *text)
{
	int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console >= 0) {
		(void)write(console, text, strlen(text));
		close(console);
	}
}

static OSStatus
invalidate(void *object)
{
	(void)object;
	return 0;
}

static void
finalize(void *object)
{
	(void)object;
}

static OSStatus
copy_property(void *object, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	(void)object, (void)allocator;
	if (CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
		*(CFTypeRef *)out = kCFBooleanTrue;
		return 0;
	}
	return kVTPropertyNotSupportedErr;
}

static OSStatus
set_property(void *object, CFStringRef key, CFTypeRef value)
{
	(void)object, (void)key, (void)value;
	return kVTPropertyNotSupportedErr;
}

static void
put_int(CFMutableDictionaryRef d, CFStringRef key, int32_t value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);

	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

/* NV12 as Venus writes it: rows of a multiple of 128 bytes, the chroma plane after a multiple of 32 rows */
static OSStatus
start_session(void *object, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage(object);
	CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
	CFMutableDictionaryRef a = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	OSStatus status;

	d->session = session;
	d->width = size.width;
	d->height = size.height;
	put_int(a, kCVPixelBufferPixelFormatTypeKey, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
	put_int(a, kCVPixelBufferWidthKey, size.width);
	put_int(a, kCVPixelBufferHeightKey, size.height);
	put_int(a, kCVPixelBufferBytesPerRowAlignmentKey, 128);
	put_int(a, kCVPixelBufferExtendedPixelsBottomKey, ((size.height + 31) & ~31) - size.height);
	CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, surface);
	status = VTDecoderSessionSetPixelBufferAttributes(session, a);
	CFRelease(surface);
	CFRelease(a);
	return status;
}

static void
say_layout(CVPixelBufferRef b, const struct decoder *d)
{
	static int told;
	char line[240];
	const uint8_t *y, *c;
	size_t stride, want_stride = ((size_t)d->width + 127) & ~(size_t)127, want_c = want_stride * (((size_t)d->height + 31) & ~(size_t)31);

	if (told) {
		return;
	}
	told = 1;
	y = CVPixelBufferGetBaseAddressOfPlane(b, 0);
	c = CVPixelBufferGetBaseAddressOfPlane(b, 1);
	stride = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
	snprintf(line, sizeof(line), "hakios-video: %s: %dx%d buffers: luma rows %zu, chroma rows %zu, chroma at +%td, "
	    "IOSurface %s; Venus writes rows %zu, chroma at +%zu: %s\n", getprogname(), d->width, d->height, stride,
	    CVPixelBufferGetBytesPerRowOfPlane(b, 1), c - y, CVPixelBufferGetIOSurface(b) != NULL ? "yes" : "NO",
	    want_stride, want_c, stride == want_stride && (size_t)(c - y) == want_c ? "the same" : "DIFFERENT");
	say(line);
}

static OSStatus
decode_frame(void *object, VTVideoDecoderFrame frame, CMSampleBufferRef sample, uint32_t flags, uint32_t *info)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage(object);
	CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
	CVPixelBufferRef b = NULL;
	OSStatus status;

	(void)sample, (void)flags;
	if (info != NULL) {
		*info = 0;
	}
	status = pool != NULL ? CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b) : kVTAllocationFailedErr;
	if (status != 0 || b == NULL) {
		return VTDecoderSessionEmitDecodedFrame(d->session, frame, status != 0 ? status : kVTAllocationFailedErr, 0, NULL);
	}
	CVPixelBufferLockBaseAddress(b, 0);
	say_layout(b, d);
	for (size_t p = 0; p < 2; p++) {
		uint8_t *row = CVPixelBufferGetBaseAddressOfPlane(b, p);
		size_t stride = CVPixelBufferGetBytesPerRowOfPlane(b, p), h = CVPixelBufferGetHeightOfPlane(b, p);

		for (size_t r = 0; row != NULL && r < h; r++) {
			memset(row + r * stride, 0x80, CVPixelBufferGetWidthOfPlane(b, p) * (p + 1));
		}
	}
	CVPixelBufferUnlockBaseAddress(b, 0);
	d->frames++;
	status = VTDecoderSessionEmitDecodedFrame(d->session, frame, 0, 0, b);
	CVPixelBufferRelease(b);
	return status;
}

static OSStatus
copy_supported_properties(void *object, CFDictionaryRef *out)
{
	/* (VideoToolbox asks the decoder only for what this lists: without it a client's question whether the decoder is
	 * hardware went unanswered and it was told no) */
	const void *kinds[2] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
	const void *values[2] = { kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly };
	CFDictionaryRef hardware = CFDictionaryCreate(NULL, kinds, values, 2, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	const void *keys[1] = { kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder }, *entries[1] = { hardware };

	(void)object;
	*out = CFDictionaryCreate(NULL, keys, entries, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFRelease(hardware);
	return 0;
}

static OSStatus
create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
	static int told;
	char line[160];

	*out = NULL;
	if (!told) {
		told = 1;
		snprintf(line, sizeof(line), "hakios-video: %s (%d) asked for a '%c%c%c%c' decoder; %s\n", getprogname(), getpid(),
		    codec >> 24, (codec >> 16) & 0xff, (codec >> 8) & 0xff, codec & 0xff,
		    grey ? "grey frames (hakios_vdec=grey)" : "not yet, declined");
		say(line);
	}
	if (!grey) {
		return kVTCouldNotFindVideoDecoderErr;
	}
	return CMDerivedObjectCreate(allocator, &vtable, VTVideoDecoderGetClassID(), out);
}

__attribute__((visibility("default"))) OSStatus
ExampleIPBDecoderRegister(void)
{
	const void *keys[1] = { kVTVideoDecoder_IsHardwareAccelerated }, *values[1] = { kCFBooleanTrue };
	CFDictionaryRef info;
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	OSStatus status;

	grey = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "hakios_vdec=grey") != NULL;
	base_class.version = 1;
	base_class.storage = sizeof(struct decoder);
	base_class.invalidate = invalidate;
	base_class.finalize = finalize;
	base_class.copy_property = copy_property;
	base_class.set_property = set_property;
	decoder_class.version = 4;
	decoder_class.start_session = start_session;
	decoder_class.decode_frame = decode_frame;
	decoder_class.copy_supported_properties = copy_supported_properties;
	vtable.base = &base_class;
	vtable.decoder = &decoder_class;
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	status = VTRegisterVideoDecoderWithInfo(CODEC_H264, info, create_instance);
	CFRelease(info);
	return status;
}
