/*
 * What our VideoToolbox decoder and encoder (video_decoder.c, video_encoder.c) share: CoreMedia's derived objects as
 * iOS 27's plug-ins lay them out, the kernel's service, the boot-args and the console.
 */
#ifndef HAKIOS_VIDEO_COMMON_H
#define HAKIOS_VIDEO_COMMON_H
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <ptrauth.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const void *vtable, const void *classID, void *out);
extern void *CMBaseObjectGetDerivedStorage(void *object);
extern const char *getprogname(void);
extern const CFStringRef kVTPropertyTypeKey, kVTPropertyType_Boolean, kVTPropertyReadWriteStatusKey,
    kVTPropertyReadWriteStatus_ReadOnly;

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

/* whether `word' (NAME=VALUE) is one of the boot-args, as a word of its own */
static inline bool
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
static inline io_connect_t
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

static inline void
say(const char *text)
{
	int console = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (console >= 0) {
		(void)write(console, text, strlen(text));
		close(console);
	}
}

static inline void
put_int(CFMutableDictionaryRef d, CFStringRef key, int32_t value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);

	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}
#endif
