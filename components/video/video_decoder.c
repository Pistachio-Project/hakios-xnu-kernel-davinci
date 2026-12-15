/*
 * HakiosVideo: VideoToolbox's decoder for the phone's own video hardware (Venus, drivers/board/sm7150_venus.c).
 *
 * How VideoToolbox finds it: _vtLoadVideoDecodersGuts dlopen()s a fixed list of decoders and calls each one's register
 * function. Apple's are in the dyld shared cache; one place on the list is a decoder no iOS build ships,
 * /System/Library/VideoDecoders/ExampleIPB.videodecoder with ExampleIPBDecoderRegister. On davinci the image links that
 * name to /hakios/lib/ExampleIPB.videodecoder (darwin/tools/mkimage26.py), so this file is loaded where iOS 27 decodes
 * video: videocodecd, for applications too.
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
 * HEVC (boot-arg hakios_vhevc=1 as well, off by default: without it HEIC images and HEVC video stay VideoToolbox's
 * software decoder's, as before): 'hvc1' and 'hev1' are registered as well (the format's parameter sets, VPS, SPS and PPS, go to the kernel as Annex B
 * as H.264's SPS and PPS do; the NAL length size is the hvcC's). Only 8-bit 4:2:0 Main (NV12, '420v') is taken: Main 10, 4:2:2
 * and the rest are declined at the session's start, VideoToolbox's software decoder takes them. The kernel service decides
 * whether the firmware has the codec (kIOReturnUnsupported: declined as well).
 *
 * Decoding: the kernel's service HakiosVideo (iokit/Kernel/BoardVideo.cpp; boot-arg venus=7) does it. One session at
 * a time: when there is no service, or another session has it, the decoder declines (at the creation or the start of
 * the session) and VideoToolbox takes the software one. Each sample (AVCC: units with a 1-, 2- or 4-byte length) goes
 * to the kernel as Annex B, the format description's parameter sets before the first; the frames come back, in the
 * order they were decoded (Venus's VDEC_OUTPUT_ORDER: as Apple's decoders give them) into buffers of the session's
 * pool (the IOSurface named to the kernel, which copies the frame into its planes), each emitted to the VideoToolbox
 * frame its tag says before that sample's decode returns. Finishing the delayed frames ends the stream (end of stream,
 * all frames taken), and the next sample starts the session again.
 * boot-arg hakios_vdec=1 (off by default; with venus=7): used. Without it nothing is registered: VideoToolbox never
 * sees this decoder and its own software one decodes, as on an image without the file. With it, says once per process
 * when it decodes, and why it declines when it does (no service: venus=7 not given or not up, or the kernel turned
 * the service off after clients died holding it, BoardVideo.cpp).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <fcntl.h>
#include <stdlib.h>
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
#define CODEC_HVC1                      0x68766331u     /* 'hvc1' */
#define CODEC_HEV1                      0x68657631u     /* 'hev1' */

#if __has_feature(ptrauth_qualifier)
#define FN(disc) __ptrauth(ptrauth_key_asia, 1, disc)
#define DP(disc) __ptrauth(ptrauth_key_asda, 1, disc)
#else
/* built as arm64 (no ld64 on the host: env.sh's DARWIN_LLD=1) the qualifier is not available; the A76 has no PAC and
 * the image's code is PAC-stripped, so VideoToolbox reads these pointers unsigned as stored */
#define FN(disc)
#define DP(disc)
#endif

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
	void *set_properties, *copy_serializable_properties, *can_accept_format;
	OSStatus (*FN(0xbfc3) finish_delayed_frames)(void *);       /* (VideoToolbox reads it at +0x38 with this) */
	void *rest[4];
};

struct vtable {
	void *reserved;
	const struct base_class *DP(0xb911) base;
	const struct decoder_class *DP(0x2356) decoder;
};

#define PENDING 64

struct decoder {
	VTVideoDecoderSession session;
	CMVideoFormatDescriptionRef format;
	io_connect_t kernel;
	bool hevc;                      /* 'hvc1' or 'hev1' (else 'avc1') */
	int32_t width, height;
	uint32_t frames;
	bool open, restart, told_emit;
	uint8_t *params;                /* the parameter sets, Annex B */
	size_t params_len;
	int unit_length;                /* bytes of a NAL unit's length in a sample */
	uint8_t *annexb;
	size_t annexb_room;
	uint64_t next_tag;
	VTVideoDecoderFrame pending[PENDING];   /* by tag % PENDING */
	int npending;                   /* sent and not yet out */
	/* zero copy: buffers of the pool lent to the kernel for the core to decode into, by their surfaces' ids */
	bool zc;
	CVPixelBufferRef lent[64];
	uint32_t lent_sid[64];
	int nlent, full;                /* full: how many were lent when the kernel said it had enough (0: not said) */
};

static struct base_class base_class;
static struct decoder_class decoder_class;
static struct vtable vtable;
static int enabled, zero_copy, hevc_enabled;

/* whether `word' (NAME=VALUE) is one of the boot-args, as a word of its own */
static bool
boot_arg(const char *args, const char *word)
{
	size_t n = strlen(word);

	for (const char *at = strstr(args, word); at != NULL; at = strstr(at + 1, word)) {
		if ((at == args || at[-1] == ' ') && (at[n] == '\0' || at[n] == ' ')) {
			return true;
		}
	}
	return false;
}

/* the kernel's service, opened (MACH_PORT_NULL: none) */
static io_connect_t
open_service(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HakiosVideo"));
	io_connect_t c = MACH_PORT_NULL;

	if (service != MACH_PORT_NULL) {
		if (IOServiceOpen(service, mach_task_self(), 0, &c) != KERN_SUCCESS) {
			c = MACH_PORT_NULL;
		}
		IOObjectRelease(service);
	}
	return c;
}

static void
say(const char *text)
{
	int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console >= 0) {
		(void)write(console, text, strlen(text));
		close(console);
	}
}

/* the kernel's session started (zero copy when d->zc) */
static bool
kernel_open(struct decoder *d)
{
	const uint64_t in[4] = { (uint64_t)d->width, (uint64_t)d->height, d->zc ? 1 : 0, d->hevc ? 1 : 0 };

	return IOConnectCallScalarMethod(d->kernel, 0, in, 4, NULL, NULL) == KERN_SUCCESS;
}

/* ... and ended, the buffers lent to it let go (the kernel has unshown them from the core) */
static void
kernel_close(struct decoder *d)
{
	IOConnectCallScalarMethod(d->kernel, 3, NULL, 0, NULL, NULL);
	for (int i = 0; i < d->nlent; i++) {
		CVPixelBufferRelease(d->lent[i]);
	}
	d->nlent = 0;
	d->full = 0;
}

/* zero copy: buffers of the pool lent to the kernel until it has enough; false when it will not have them (they are
 * not laid out as the core writes) */
static bool
lend_more(struct decoder *d)
{
	CVPixelBufferPoolRef pool = d->zc ? VTDecoderSessionGetPixelBufferPool(d->session) : NULL;

	while (pool != NULL && d->nlent < 64 && !(d->full != 0 && d->nlent >= d->full)) {
		CVPixelBufferRef b = NULL;
		IOSurfaceRef surface;
		uint64_t in[1];
		kern_return_t kr;

		if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b) != 0 || b == NULL ||
		    (surface = CVPixelBufferGetIOSurface(b)) == NULL) {
			if (b != NULL) {
				CVPixelBufferRelease(b);
			}
			return true;
		}
		in[0] = IOSurfaceGetID(surface);
		kr = IOConnectCallScalarMethod(d->kernel, 4, in, 1, NULL, NULL);
		if (kr != KERN_SUCCESS) {
			CVPixelBufferRelease(b);
			if (kr == kIOReturnNoSpace) {
				d->full = d->nlent;
			}
			return kr != kIOReturnBadArgument;
		}
		d->lent[d->nlent] = b;
		d->lent_sid[d->nlent++] = (uint32_t)in[0];
	}
	return true;
}

/* the pool's buffers not as the core writes: the session again, copied into them by the kernel */
static void
zc_check(struct decoder *d)
{
	if (!d->zc || lend_more(d)) {
		return;
	}
	say("hakios-video: the pool's buffers are not laid out as Venus writes: copying\n");
	kernel_close(d);
	d->zc = false;
	d->open = kernel_open(d);
	d->next_tag = 0;
}

static void
shut(struct decoder *d)
{
	if (d->kernel != MACH_PORT_NULL) {
		if (d->open) {
			kernel_close(d);
		}
		IOServiceClose(d->kernel);
		d->kernel = MACH_PORT_NULL;
	}
	d->open = false;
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
	struct decoder *d = CMBaseObjectGetDerivedStorage(object);

	shut(d);
	free(d->params);
	free(d->annexb);
	if (d->format != NULL) {
		CFRelease(d->format);
	}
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

/*
 * Whether the HEVC format is what Venus decodes here: Main profile, 8-bit luma and chroma, 4:2:0 (-> NV12). From the hvcC
 * the container gave (profile_idc, chroma_format_idc, bit depths: ISO/IEC 14496-15 8.3.3.1.2); where the format has none,
 * from the SPS's profile_tier_level (the profile only: a Main stream has 8 bits). `why' says what was not.
 */
static bool
hevc_is_main8(CMVideoFormatDescriptionRef format, const char **why)
{
	CFDictionaryRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
	CFDataRef hvcc = atoms != NULL && CFGetTypeID(atoms) == CFDictionaryGetTypeID() ?
	    (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("hvcC")) : NULL;
	const uint8_t *sps = NULL;
	size_t sps_len = 0;

	*why = NULL;
	if (hvcc != NULL && CFGetTypeID(hvcc) == CFDataGetTypeID() && CFDataGetLength(hvcc) >= 22) {
		const uint8_t *c = CFDataGetBytePtr(hvcc);

		if ((c[1] & 0x1f) != 1 && !(c[2] & 0x40)) {     /* general_profile_idc 1, or compatibility flag 1 set */
			*why = "not the Main profile";
		} else if ((c[16] & 3) != 1) {
			*why = "not 4:2:0";
		} else if ((c[17] & 7) != 0 || (c[18] & 7) != 0) {
			*why = "more than 8 bits (Main 10)";
		}
		return *why == NULL;
	}
	/* (the SPS: two bytes of NAL header, then vps_id and sub-layer count, then profile_space/tier/profile_idc, then the
	 * 32 compatibility flags: profile 1 (Main) or flag 1) */
	if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 1, &sps, &sps_len, NULL, NULL) != 0 || sps == NULL ||
	    sps_len < 8 || ((sps[0] >> 1) & 0x3f) != 33) {
		*why = "no hvcC and no SPS to read the profile from";
	} else if ((sps[3] & 0x1f) != 1 && !(sps[4] & 0x40)) {
		*why = "not the Main profile";
	}
	return *why == NULL;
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

	size_t count = 0;
	int unit = 4;

	d->session = session;
	d->width = size.width;
	d->height = size.height;
	d->format = (CMVideoFormatDescriptionRef)CFRetain(format);
	const char *why = NULL;
	OSStatus have = d->hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, &count, &unit) :
	    CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, &count, &unit);

	if (have == 0 && d->hevc && !hevc_is_main8(format, &why)) {
		char line[160];

		snprintf(line, sizeof(line), "hakios-video: %s: an HEVC stream that is %s: declined (software)\n", getprogname(),
		    why);
		say(line);
		CFRelease(surface);
		CFRelease(a);
		return kVTCouldNotFindVideoDecoderErr;
	}
	if (have != 0 || count == 0) {
		say(d->hevc ? "hakios-video: no HEVC parameter sets in the format: declined\n" :
		    "hakios-video: no H.264 parameter sets in the format: declined\n");
		CFRelease(surface);
		CFRelease(a);
		return kVTCouldNotFindVideoDecoderErr;
	}
	if (unit != 1 && unit != 2 && unit != 4) {     /* (a length of 0 bytes never moves on in decode_frame: none taken) */
		say("hakios-video: a NAL length size that is not 1, 2 or 4: declined\n");
		CFRelease(surface);
		CFRelease(a);
		return kVTCouldNotFindVideoDecoderErr;
	}
	d->unit_length = unit;
	for (size_t i = 0; i < count; i++) {
		const uint8_t *set = NULL;
		size_t len = 0;

		if ((d->hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &set, &len, NULL, NULL) :
		    CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &set, &len, NULL, NULL)) == 0 && set != NULL) {
			uint8_t *more = realloc(d->params, d->params_len + 4 + len);

			if (more == NULL) {
				CFRelease(surface);
				CFRelease(a);
				return kVTAllocationFailedErr;
			}
			d->params = more;
			memcpy(d->params + d->params_len, "\0\0\0\1", 4);
			memcpy(d->params + d->params_len + 4, set, len);
			d->params_len += 4 + len;
		}
	}
	if (d->kernel == MACH_PORT_NULL) {
		d->kernel = open_service();
	}
	if (d->kernel != MACH_PORT_NULL) {
		d->zc = zero_copy;
		d->open = kernel_open(d);
		if (!d->open) {
			char line[120];

			snprintf(line, sizeof(line), "hakios-video: %s: the hardware would not decode %dx%d: declined\n",
			    getprogname(), size.width, size.height);
			say(line);
		}
	}
	if (!d->open) {
		shut(d);
		CFRelease(surface);
		CFRelease(a);
		return kVTCouldNotFindVideoDecoderErr;
	}
	put_int(a, kCVPixelBufferPixelFormatTypeKey, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
	put_int(a, kCVPixelBufferWidthKey, size.width);
	put_int(a, kCVPixelBufferHeightKey, size.height);
	put_int(a, kCVPixelBufferBytesPerRowAlignmentKey, 128);
	put_int(a, kCVPixelBufferPlaneAlignmentKey, 4096);     /* (planes on pages: what the core is given, zero copy) */
	put_int(a, kCVPixelBufferExtendedPixelsBottomKey, ((size.height + 31) & ~31) - size.height);
	CFDictionarySetValue(a, kCVPixelBufferIOSurfacePropertiesKey, surface);
	status = VTDecoderSessionSetPixelBufferAttributes(session, a);
	CFRelease(surface);
	CFRelease(a);
	if (status == 0) {
		zc_check(d);
	}
	return status;
}

static void
say_layout(CVPixelBufferRef b, const struct decoder *d)
{
	static int32_t told_w, told_h;
	char line[240];
	const uint8_t *y, *c;
	size_t stride, want_stride = ((size_t)d->width + 127) & ~(size_t)127, want_c = want_stride * (((size_t)d->height + 31) & ~(size_t)31);

	if (told_w == d->width && told_h == d->height) {
		return;
	}
	told_w = d->width;
	told_h = d->height;
	CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
	y = CVPixelBufferGetBaseAddressOfPlane(b, 0);
	c = CVPixelBufferGetBaseAddressOfPlane(b, 1);
	stride = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
	snprintf(line, sizeof(line), "hakios-video: %s: %dx%d buffers: luma rows %zu, chroma rows %zu, chroma at +%td, "
	    "IOSurface %s; Venus writes rows %zu, chroma at +%zu: %s\n", getprogname(), d->width, d->height, stride,
	    CVPixelBufferGetBytesPerRowOfPlane(b, 1), c - y, CVPixelBufferGetIOSurface(b) != NULL ? "yes" : "NO",
	    want_stride, want_c, stride == want_stride && (size_t)(c - y) == want_c ? "the same" : "DIFFERENT");
	CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
	say(line);
}

/* the frame of tag `tag' (if still waited for) emitted with `b' */
static void
emit(struct decoder *d, uint64_t tag, CVPixelBufferRef b)
{
	VTVideoDecoderFrame frame = d->pending[tag % PENDING];

	if (frame != NULL) {
		d->pending[tag % PENDING] = NULL;
		d->npending--;
		d->frames++;
		OSStatus emitted = VTDecoderSessionEmitDecodedFrame(d->session, frame, 0, 0, b);

		if (emitted != 0 && !d->told_emit) {
			char line[120];

			d->told_emit = true;
			snprintf(line, sizeof(line), "hakios-video: %s: VideoToolbox took a %dx%d frame with %d\n",
			    getprogname(), d->width, d->height, (int)emitted);
			say(line);
		}
	}
}

/* zero copy: the frames the core wrote into lent buffers, each emitted (as take_frames) */
static int
take_lent(struct decoder *d, uint32_t ms)
{
	int taken = 0;

	for (;;) {
		uint64_t in[1] = { taken == 0 ? ms : 0 }, out[5] = { 0, 0, 0, 0, 0 };
		uint32_t n_out = 5;
		CVPixelBufferRef b = NULL;
		kern_return_t kr;

		(void)lend_more(d);
		kr = IOConnectCallScalarMethod(d->kernel, 5, in, 1, out, &n_out);
		if (kr != KERN_SUCCESS) {
			return kr == kIOReturnUnderrun ? -1 : taken;
		}
		for (int i = 0; i < d->nlent; i++) {
			if (d->lent_sid[i] == (uint32_t)out[3]) {
				b = d->lent[i];
				d->nlent--;
				d->lent[i] = d->lent[d->nlent];
				d->lent_sid[i] = d->lent_sid[d->nlent];
				break;
			}
		}
		d->full = 0;
		if (b == NULL) {
			continue;
		}
		if (out[4] != 0) {
			emit(d, out[0], b);
			taken++;
		}
		CVPixelBufferRelease(b);
	}
}

/* frames out of the kernel into buffers of the pool, each emitted to its VideoToolbox frame; `ms': how long to wait for
 * the first. Returns how many; -1 at the end of the stream */
static int
take_frames(struct decoder *d, uint32_t ms)
{
	CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
	int taken = 0;

	if (d->zc) {
		return take_lent(d, ms);
	}
	for (;;) {
		CVPixelBufferRef b = NULL;
		IOSurfaceRef surface;
		uint64_t in[2], out[3] = { 0, 0, 0 };
		uint32_t n_out = 3;
		kern_return_t kr;

		if (pool == NULL || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b) != 0 || b == NULL ||
		    (surface = CVPixelBufferGetIOSurface(b)) == NULL) {
			if (b != NULL) {
				CVPixelBufferRelease(b);
			}
			return taken;
		}
		in[0] = IOSurfaceGetID(surface);
		in[1] = taken == 0 ? ms : 0;
		kr = IOConnectCallScalarMethod(d->kernel, 2, in, 2, out, &n_out);
		if (kr != KERN_SUCCESS) {
			CVPixelBufferRelease(b);
			return kr == kIOReturnUnderrun ? -1 : taken;
		}
		say_layout(b, d);
		emit(d, out[0], b);
		CVPixelBufferRelease(b);
		taken++;
	}
}

/* every frame still waited for: emitted as dropped */
static void
drop_pending(struct decoder *d)
{
	for (int i = 0; i < PENDING; i++) {
		if (d->pending[i] != NULL) {
			VTDecoderSessionEmitDecodedFrame(d->session, d->pending[i], 0, 0x2 /* kVTDecodeInfo_FrameDropped */, NULL);
			d->pending[i] = NULL;
		}
	}
	d->npending = 0;
}

/* the end of the stream: every frame out; the session is started again for the next sample */
static OSStatus
finish_delayed_frames(void *object)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage(object);
	const uint64_t in[4] = { 0, 0, d->next_tag, 1 };

	if (d->open && d->npending > 0) {
		IOConnectCallScalarMethod(d->kernel, 1, in, 4, NULL, NULL);
		for (int i = 0; i < 100 && d->npending > 0 && take_frames(d, 20) >= 0; i++) {
		}
		d->restart = true;
	}
	drop_pending(d);
	return 0;
}

static OSStatus
decode_frame(void *object, VTVideoDecoderFrame frame, CMSampleBufferRef sample, uint32_t flags, uint32_t *info)
{
	struct decoder *d = CMBaseObjectGetDerivedStorage(object);
	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
	size_t len = block != NULL ? CMBlockBufferGetDataLength(block) : 0, at = 0, fill = 0;
	uint8_t *sample_bytes;
	uint64_t tag, in[4];
	kern_return_t kr;

	(void)flags;
	if (info != NULL) {
		*info = 0;
	}
	if (!d->open) {
		return VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTCouldNotFindVideoDecoderErr, 0, NULL);
	}
	if (d->restart) {       /* (after the end of the stream: a new one, parameter sets again) */
		kernel_close(d);
		d->open = kernel_open(d);
		d->restart = false;
		d->next_tag = 0;
		if (!d->open) {
			return VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTCouldNotFindVideoDecoderErr, 0, NULL);
		}
	}
	zc_check(d);    /* (the pool is made late: the first buffers are lent here) */
	if (!d->open) {
		return VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTCouldNotFindVideoDecoderErr, 0, NULL);
	}
	/* Annex B: the parameter sets before the first sample, a start code in place of every unit's length. A unit takes
	 * at least one byte of the sample (its length) and becomes at most four more than it is: four times the sample is
	 * room for any sample, a malformed one of empty units with 1-byte lengths too */
	if (d->annexb_room < len * 4 + d->params_len + 64) {
		uint8_t *more = realloc(d->annexb, len * 4 + d->params_len + 64);

		if (more == NULL) {
			return VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTAllocationFailedErr, 0, NULL);
		}
		d->annexb = more;
		d->annexb_room = len * 4 + d->params_len + 64;
	}
	sample_bytes = malloc(len + 1);
	if (d->annexb == NULL || sample_bytes == NULL || CMBlockBufferCopyDataBytes(block, 0, len, sample_bytes) != 0) {
		free(sample_bytes);
		return VTDecoderSessionEmitDecodedFrame(d->session, frame, kVTAllocationFailedErr, 0, NULL);
	}
	if (d->next_tag == 0) {
		memcpy(d->annexb, d->params, d->params_len);
		fill = d->params_len;
	}
	while (at + (size_t)d->unit_length <= len) {
		size_t unit = 0;

		for (int k = 0; k < d->unit_length; k++) {
			unit = unit << 8 | sample_bytes[at + k];
		}
		at += (size_t)d->unit_length;
		if (unit > len - at) {
			break;
		}
		memcpy(d->annexb + fill, "\0\0\0\1", 4);
		memcpy(d->annexb + fill + 4, sample_bytes + at, unit);
		fill += 4 + unit;
		at += unit;
	}
	free(sample_bytes);
	tag = d->next_tag++;
	if (d->pending[tag % PENDING] != NULL) {        /* (64 held back: the oldest is given up) */
		VTDecoderSessionEmitDecodedFrame(d->session, d->pending[tag % PENDING], 0, 0x2, NULL);
		d->npending--;
	}
	d->pending[tag % PENDING] = frame;
	d->npending++;
	in[0] = (uint64_t)(uintptr_t)d->annexb;
	in[1] = fill;
	in[2] = tag;
	in[3] = 0;
	kr = IOConnectCallScalarMethod(d->kernel, 1, in, 4, NULL, NULL);
	if (kr != KERN_SUCCESS) {
		d->pending[tag % PENDING] = NULL;
		d->npending--;
		return VTDecoderSessionEmitDecodedFrame(d->session, frame, -12909 /* kVTVideoDecoderBadDataErr */, 0, NULL);
	}
	/* the kernel gives frames back in decode order (VDEC_OUTPUT_ORDER): this sample's is the next; waited for, so
	 * that it is emitted before this returns, as VideoToolbox expects of a decoder without temporal processing */
	for (int i = 0; i < 20 && d->pending[tag % PENDING] == frame; i++) {
		if (take_frames(d, 10) < 0) {
			break;
		}
	}
	if (d->pending[tag % PENDING] == frame) {       /* (none came: given up as dropped) */
		d->pending[tag % PENDING] = NULL;
		d->npending--;
		VTDecoderSessionEmitDecodedFrame(d->session, frame, 0, 0x2, NULL);
	}
	return 0;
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
	/* (opened before anything of VideoToolbox's is called through our structures: a process that dies from here on
	 * with it open is counted by the kernel, which stops opening after a few -- a crash loop ends in software) */
	io_connect_t kernel = enabled ? open_service() : MACH_PORT_NULL;
	char line[160];
	OSStatus status;

	*out = NULL;
	if (!told) {
		told = 1;
		snprintf(line, sizeof(line), "hakios-video: %s (%d) asked for a '%c%c%c%c' decoder; %s\n", getprogname(), getpid(),
		    codec >> 24, (codec >> 16) & 0xff, (codec >> 8) & 0xff, codec & 0xff,
		    kernel != MACH_PORT_NULL ? "the hardware's" : "no HakiosVideo service (venus=7), or it is off: declined");
		say(line);
	}
	if (kernel == MACH_PORT_NULL) {
		return kVTCouldNotFindVideoDecoderErr;
	}
	status = CMDerivedObjectCreate(allocator, &vtable, VTVideoDecoderGetClassID(), out);
	if (status != 0 || *out == NULL) {
		IOServiceClose(kernel);
		return status != 0 ? status : kVTAllocationFailedErr;
	}
	((struct decoder *)CMBaseObjectGetDerivedStorage(*out))->kernel = kernel;
	((struct decoder *)CMBaseObjectGetDerivedStorage(*out))->hevc = codec != CODEC_H264;
	return 0;
}

__attribute__((visibility("default"))) OSStatus
ExampleIPBDecoderRegister(void)
{
	const void *keys[1] = { kVTVideoDecoder_IsHardwareAccelerated }, *values[1] = { kCFBooleanTrue };
	CFDictionaryRef info;
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	OSStatus status;

	enabled = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && boot_arg(args, "hakios_vdec=1");   /* off by default */
	if (!enabled) {
		return 0;       /* (nothing registered: VideoToolbox's own decoders alone, as without this file) */
	}
	zero_copy = !boot_arg(args, "hakios_vzc=0");     /* hakios_vzc=0: the kernel copies each frame instead (to compare) */
	/* hakios_vhevc=1 (with hakios_vdec=1; off by default): HEVC ('hvc1', 'hev1': Main, 8-bit) to the hardware as well; without it HEIC images and HEVC video stay software */
	hevc_enabled = boot_arg(args, "hakios_vhevc=1");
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
	decoder_class.finish_delayed_frames = finish_delayed_frames;
	vtable.base = &base_class;
	vtable.decoder = &decoder_class;
	info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	status = VTRegisterVideoDecoderWithInfo(CODEC_H264, info, create_instance);
	if (status == 0 && hevc_enabled) {
		status = VTRegisterVideoDecoderWithInfo(CODEC_HVC1, info, create_instance);
	}
	if (status == 0 && hevc_enabled) {
		status = VTRegisterVideoDecoderWithInfo(CODEC_HEV1, info, create_instance);
	}
	CFRelease(info);
	return status;
}
