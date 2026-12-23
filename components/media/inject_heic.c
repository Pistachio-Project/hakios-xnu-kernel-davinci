/*
 * HEIC written by processes that have no HEVC encoder (iOS 27; etc/inject.conf names chronod and videocodecd).
 *
 * chronod archives every app icon it asks iconservicesagent for as HEIC (ImageIO, public.heic, codec 'hvc1') and
 * every write failed: CMPhotoCompressionSessionAddImage -12782 on a VideoToolbox tile compression session, "session
 * write failed", then "Added icon" with nothing stored (138 times a boot, logs/135327-run.log:31847-31854). Nothing
 * on that path asks the device whether it can encode HEVC: CMPhoto's _CMPhotoSupportsHEVCEncode is "mov w0,#1; ret"
 * and ImageIO's writer lists 'hvc1' for HEIC without a query, so no MobileGestalt or VideoToolbox answer sends the
 * writer to JPEG. What a device without the hardware has is no HEVC encoder in VideoToolbox, and here VideoToolbox's
 * only HEVC encoders are the iPhone's hardware ones (com.apple.videotoolbox.videoencoder.hevc, behind its AVE).
 *
 * Apple's software codec VCPHEVC.videocodec, in the shared cache, has the encoder: HEVCVideoEncoder_CreateInstance.
 * Its own registration function (VCPHEVCRegisterEncoder) is an empty function (ret), so nobody registers it; this
 * library does, as the codec registers its decoder (VTRegisterVideoEncoderWithInfo, not hardware accelerated), the
 * same as components/camera/src/inject_capture.c for cameracaptured and userland/userland/src/inject_media.c for
 * 16.5's mediaserverd. Registration is per process: a tile compression session of a process that may not use the
 * codec itself (CoreMedia/SeparateCodecProcess) runs in videocodecd, so both processes are named in inject.conf.
 *
 * On by default (heic_sw=1; heic_sw=0 leaves chronod as iOS has it; heic_sw=2 also lists the HEVC encoders VideoToolbox then has, "hakios: heic: ...").
 * videocodecd also gets the phone's own video encoder here (components/video/video_encoder.c; on by default, boot-arg hakios_venc=0 turns it off: it reads that).
 * A process that is neither chronod nor videocodecd, or a boot without the argument, is left alone.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int fd, n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* heic_sw=N of kern.bootargs: N, or 1 when it is not there (default since 2026-12-15: runs 160316/161242, chronod's
 * 177 failed HEIC writes a boot gone; heic_sw=0 turns it off) */
static int
heic_sw(void)
{
	char arguments[1024];
	size_t size = sizeof(arguments) - 1;
	const char *p;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return 1;
	}
	arguments[size < sizeof(arguments) ? size : sizeof(arguments) - 1] = '\0';
	p = strstr(arguments, "heic_sw=");
	if (p != NULL && (p == arguments || p[-1] == ' ') && p[8] >= '0' && p[8] <= '9') {
		return p[8] - '0';
	}
	return 1;
}

static void
list_encoders(void *vt, const char *who)
{
	int (*copy_list)(CFDictionaryRef, CFArrayRef *) = dlsym(vt, "VTCopyVideoEncoderList");
	CFStringRef *id_key = dlsym(vt, "kVTVideoEncoderList_EncoderID");
	CFStringRef *hardware_key = dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated");
	CFStringRef *codec_key = dlsym(vt, "kVTVideoEncoderList_CodecType");
	CFArrayRef list = NULL;
	CFIndex count;

	if (copy_list == NULL || id_key == NULL || hardware_key == NULL || codec_key == NULL) {
		say("hakios: heic: %s: no VTCopyVideoEncoderList to ask\n", who);
		return;
	}
	if (copy_list(NULL, &list) != 0 || list == NULL) {
		say("hakios: heic: %s: VTCopyVideoEncoderList failed\n", who);
		return;
	}
	count = CFArrayGetCount(list);
	for (CFIndex i = 0; i < count; i++) {
		CFDictionaryRef entry = CFArrayGetValueAtIndex(list, i);
		CFNumberRef codec = CFDictionaryGetValue(entry, *codec_key);
		CFStringRef name = CFDictionaryGetValue(entry, *id_key);
		CFBooleanRef hardware = CFDictionaryGetValue(entry, *hardware_key);
		char text[160] = "?";
		int32_t type = 0;

		if (codec == NULL || !CFNumberGetValue(codec, kCFNumberSInt32Type, &type) || type != 'hvc1') {
			continue;
		}
		if (name != NULL) {
			CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
		}
		say("hakios: heic: %s: HEVC encoder %s%s\n", who, text,
		    hardware != NULL && CFBooleanGetValue(hardware) ? " (hardware)" : " (software)");
	}
	CFRelease(list);
}

static void
register_hevc_encoder(const char *who, int level)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("hakios: heic: %s: no software HEVC encoder to register (%s)\n", who, codec == NULL ? "no VCPHEVC.videocodec" :
		    create == NULL ? "no HEVCVideoEncoder_CreateInstance" : "VideoToolbox without VTRegisterVideoEncoderWithInfo");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, create);

	CFRelease(info);
	say("hakios: heic: %s: the software HEVC encoder of VCPHEVC.videocodec registered for 'hvc1' (%d)\n", who, status);
	if (level >= 2) {
		list_encoders(vt, who);
	}
}

__attribute__((constructor))
static void
hakios_heic_init(void)
{
	const char *name = getprogname();
	int level;

	if (name == NULL || (strcmp(name, "chronod") != 0 && strcmp(name, "videocodecd") != 0)) {
		return;
	}
	if (strcmp(name, "videocodecd") == 0) {
		void *hardware = dlopen("/hakios/lib/HakiosVideoEncoder", RTLD_NOW | RTLD_LOCAL);
		int (*add)(void) = hardware != NULL ? dlsym(hardware, "hakios_video_encoder_register") : NULL;

		if (add == NULL) {
			say("hakios: heic: %s: no HakiosVideoEncoder: %s\n", name, dlerror());
		} else if (add() != 0) {
			say("hakios: heic: %s: VideoToolbox did not take HakiosVideoEncoder\n", name);
		}
	}
	level = heic_sw();
	if (level == 0) {
		return;
	}
	register_hevc_encoder(name, level);
}
