/*
 * hakios-vttest [CLIP]: decode an H.264 Annex B clip (one slice a frame) through VideoToolbox, as an application
 * would, and say which decoder did it (hardware or not) and every frame's luma CRC32 -- the same numbers
 * drivers/board/sm7150_venus.c's step 6 says for the clip decoded by the kernel, and ffmpeg for it on the computer.
 * CLIP: /hakios/share/venus-test.h264 when not given.
 *
 * hakios-vttest --boot: the same once the phone has started (60 s), when boot-arg vttest=1 asks for it; nothing
 * otherwise (rc.jobs.ssh starts it).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* in the SDK's header only for macOS; VideoToolbox exports it on iOS too */
extern const CFStringRef kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;

static int frames;

static uint32_t
crc32_of(const uint8_t *p, size_t len, uint32_t crc)
{
	crc = ~crc;
	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

static void
decoded(void *ref, void *frame_ref, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts,
    CMTime duration)
{
	(void)ref, (void)frame_ref, (void)flags, (void)duration;
	if (status != 0 || image == NULL) {
		printf("vttest: frame %d: error %d\n", frames++, (int)status);
		return;
	}
	CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	{
		const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
		size_t w = CVPixelBufferGetWidthOfPlane(image, 0), h = CVPixelBufferGetHeightOfPlane(image, 0);
		size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
		OSType format = CVPixelBufferGetPixelFormatType(image);
		uint32_t crc = 0;

		for (size_t row = 0; y != NULL && row < h; row++) {
			crc = crc32_of(y + row * stride, w, crc);
		}
		printf("vttest: frame %d: %zux%zu '%c%c%c%c' stride %zu, pts %lld, luma crc32 %08x\n", frames, w, h,
		    (char)(format >> 24), (char)(format >> 16), (char)(format >> 8), (char)format, stride, pts.value, crc);
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	frames++;
}

/* the next NAL unit at or after *at: its start (after the start code) and length; 0 at the end */
static size_t
next_nal(const uint8_t *d, size_t size, size_t *at, const uint8_t **nal)
{
	size_t i = *at, start, end;

	while (i + 2 < size && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) {
		i++;
	}
	if (i + 2 >= size) {
		return 0;
	}
	start = i + 3;
	for (end = start; end + 2 < size && !(d[end] == 0 && d[end + 1] == 0 && (d[end + 2] == 1 ||
	    (end + 3 < size && d[end + 2] == 0 && d[end + 3] == 1))); end++) {
	}
	if (end + 2 >= size) {
		end = size;
	}
	*at = end;
	*nal = d + start;
	return end - start;
}

static int
run(const char *path)
{
	struct stat st;
	uint8_t *clip, *sample;
	const uint8_t *nal, *sps = NULL, *pps = NULL;
	size_t at = 0, len, sps_len = 0, pps_len = 0, fill = 0;
	int fd = open(path, O_RDONLY), sent = 0;
	CMVideoFormatDescriptionRef format = NULL;
	VTDecompressionSessionRef session = NULL;
	CFBooleanRef hardware = NULL;
	OSStatus status;

	if (fd < 0 || fstat(fd, &st) != 0 || (clip = malloc((size_t)st.st_size)) == NULL ||
	    read(fd, clip, (size_t)st.st_size) != st.st_size || (sample = malloc((size_t)st.st_size + 64)) == NULL) {
		printf("vttest: can't read %s\n", path);
		return 1;
	}
	close(fd);
	while ((len = next_nal(clip, (size_t)st.st_size, &at, &nal)) != 0 && (sps == NULL || pps == NULL)) {
		if ((nal[0] & 0x1f) == 7) {
			sps = nal, sps_len = len;
		} else if ((nal[0] & 0x1f) == 8) {
			pps = nal, pps_len = len;
		}
	}
	{
		const uint8_t *sets[2] = { sps, pps };
		const size_t sizes[2] = { sps_len, pps_len };

		status = sps && pps ? CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &format) : -1;
	}
	if (status != 0) {
		printf("vttest: no format from the clip's parameter sets (%d)\n", (int)status);
		return 1;
	}
	{
		int32_t nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &nv12);
		const void *keys[1] = { kCVPixelBufferPixelFormatTypeKey }, *values[1] = { number };
		CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		VTDecompressionOutputCallbackRecord callback = { decoded, NULL };

		status = VTDecompressionSessionCreate(NULL, format, NULL, attributes, &callback, &session);
		CFRelease(attributes);
		CFRelease(number);
	}
	if (status != 0) {
		printf("vttest: no decompression session (%d)\n", (int)status);
		return 1;
	}
	VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hardware);
	printf("vttest: %s: a session with %s decoder\n", path, hardware == kCFBooleanTrue ? "a HARDWARE" : "the software");
	/* access units: each slice with the non-slice units before it, as 4-byte length-prefixed units */
	at = 0;
	for (;;) {
		len = next_nal(clip, (size_t)st.st_size, &at, &nal);
		if (len != 0 && (nal[0] & 0x1f) != 7 && (nal[0] & 0x1f) != 8) {
			sample[fill] = (uint8_t)(len >> 24), sample[fill + 1] = (uint8_t)(len >> 16);
			sample[fill + 2] = (uint8_t)(len >> 8), sample[fill + 3] = (uint8_t)len;
			memcpy(sample + fill + 4, nal, len);
			fill += 4 + len;
		}
		if ((len == 0 || (nal[0] & 0x1f) == 1 || (nal[0] & 0x1f) == 5) && fill != 0) {
			CMBlockBufferRef block = NULL;
			CMSampleBufferRef buffer = NULL;
			CMSampleTimingInfo timing = { CMTimeMake(1, 30), CMTimeMake(sent, 30), kCMTimeInvalid };

			status = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, fill, NULL, NULL, 0, fill, 0, &block);
			if (status == 0) {
				status = CMBlockBufferReplaceDataBytes(sample, block, 0, fill);
			}
			if (status == 0) {
				status = CMSampleBufferCreateReady(NULL, block, format, 1, 1, &timing, 1, &fill, &buffer);
			}
			if (status == 0) {
				status = VTDecompressionSessionDecodeFrame(session, buffer, 0, NULL, NULL);
			}
			if (status != 0) {
				printf("vttest: access unit %d: error %d\n", sent, (int)status);
			}
			if (buffer != NULL) {
				CFRelease(buffer);
			}
			if (block != NULL) {
				CFRelease(block);
			}
			fill = 0;
			sent++;
		}
		if (len == 0) {
			break;
		}
	}
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	printf("vttest: %d access units in, %d frames out\n", sent, frames);
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
	CFRelease(format);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--boot") == 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "vttest=1") == NULL) {
			return 0;
		}
		sleep(60);
		setvbuf(stdout, NULL, _IOLBF, 0);
		return run("/hakios/share/venus-test.h264");
	}
	return run(argc > 1 ? argv[1] : "/hakios/share/venus-test.h264");
}
