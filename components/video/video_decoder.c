/*
 * HakiosVideo: VideoToolbox's decoder for the phone's own video hardware (Venus, drivers/board/sm7150_venus.c).
 *
 * How VideoToolbox finds it: _vtLoadVideoDecodersGuts dlopen()s a fixed list of decoders and calls each one's register
 * function. Apple's are in the dyld shared cache; one place on the list is a decoder no iOS build ships,
 * /System/Library/VideoDecoders/ExampleIPB.videodecoder with ExampleIPBDecoderRegister. init binds
 * /hakios/videodecoders over that directory (system_image_video(); the two metallibs the image has there are copied
 * beside us), so this file is loaded in every process that decodes video, sandboxed ones included (WebKit's GPU process,
 * videocodecd, mediaplaybackd): this kernel confines no one.
 *
 * Which decoder a session gets: every registered decoder for the codec is sorted by its rating, and a hardware one
 * (kVTVideoDecoder_IsHardwareAccelerated true, as AppleAVD registers) comes before the software one (H264SW registers
 * 'avc1' with it false). AppleAVD registers nothing here (AppleAVDCheckPlatform finds no AppleAVD service). A session
 * that cannot be made with the first decoder is tried with the next, so a decoder that says no costs nothing.
 *
 * Now: registration only. CreateInstance says which process asked (once per process) and declines; the decoder itself
 * comes with the kernel's interface to Venus.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef uint32_t FourCharCode;
typedef int32_t OSStatus;
typedef struct OpaqueVTVideoDecoder *VTVideoDecoderRef;
typedef OSStatus (*VTVideoDecoderCreateFn)(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out);

/* (codec, info, create): the dictionary second, as VideoToolbox 27 reads it (x1 to CFDictionaryGetValue) */
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codec, CFDictionaryRef info, VTVideoDecoderCreateFn create);
extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
extern const char *getprogname(void);

#define kVTCouldNotFindVideoDecoderErr  (-12906)
#define CODEC_H264                      0x61766331u     /* 'avc1' */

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
create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
	static int told;
	char line[160];

	(void)allocator;
	*out = NULL;
	if (!told) {
		told = 1;
		snprintf(line, sizeof(line), "hakios-video: %s (%d) asked for a '%c%c%c%c' decoder; not yet, declined\n",
		    getprogname(), getpid(), codec >> 24, (codec >> 16) & 0xff, (codec >> 8) & 0xff, codec & 0xff);
		say(line);
	}
	return kVTCouldNotFindVideoDecoderErr;
}

__attribute__((visibility("default"))) OSStatus
ExampleIPBDecoderRegister(void)
{
	const void *keys[1] = { kVTVideoDecoder_IsHardwareAccelerated }, *values[1] = { kCFBooleanTrue };
	CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	OSStatus status = VTRegisterVideoDecoderWithInfo(CODEC_H264, info, create_instance);

	CFRelease(info);
	return status;
}
