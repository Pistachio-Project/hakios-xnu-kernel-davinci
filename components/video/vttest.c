/*
 * hakios-vttest [CLIP]: decode an H.264 Annex B clip (one slice a frame) through VideoToolbox, as an application
 * would, and say which decoder did it (hardware or not) and every frame's luma CRC32 -- the same numbers
 * drivers/board/sm7150_venus.c's step 6 says for the clip decoded by the kernel, and ffmpeg for it on the computer.
 * CLIP: /hakios/share/venus-test.h264 when not given, else /hakios/fw/venus-test.h264 (the image's fw/, where the
 * kernel's step 6 reads it).
 *
 * hakios-vttest --boot: the same for every venus-test*.h264 in /hakios/share and /hakios/fw once the phone has started
 * (120 s: the first minutes are slow with the services settling, which timed every decoder far too slow), when
 * boot-arg vttest=1 asks for it; nothing otherwise (every image's job list starts it: root26-darwin.sh). A clip of more than 12 frames gets its
 * CRCs eight to a line rather than a line a frame, and every clip the time its decode took.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* in the SDK's header only for macOS; VideoToolbox exports it on iOS too */
extern const CFStringRef kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;

static int frames, quiet;
static uint32_t crcs[8];
static double checking;        /* seconds in the callback reading the frames (lock, CRC, unlock): the test's own time */
static int64_t last_pts = -1;
static int out_of_order;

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
	const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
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
		if (!quiet) {
			printf("vttest: frame %d: %zux%zu '%c%c%c%c' stride %zu, pts %lld, luma crc32 %08x\n", frames, w, h,
			    (char)(format >> 24), (char)(format >> 16), (char)(format >> 8), (char)format, stride, pts.value, crc);
		} else {
			crcs[frames % 8] = crc;
			if (frames % 8 == 7) {
				printf("vttest: frames %d-%d: %08x %08x %08x %08x %08x %08x %08x %08x\n", frames - 7, frames, crcs[0],
				    crcs[1], crcs[2], crcs[3], crcs[4], crcs[5], crcs[6], crcs[7]);
			}
		}
		out_of_order += pts.value <= last_pts;
		last_pts = pts.value;
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	checking += (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e9;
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
	{
		int nal_count = 0, slices = 0;
		size_t probe = 0;

		while ((len = next_nal(clip, (size_t)st.st_size, &probe, &nal)) != 0) {
			nal_count++;
			slices += (nal[0] & 0x1f) == 1 || (nal[0] & 0x1f) == 5;
		}
		quiet = slices > 12;
		(void)nal_count;
	}
	frames = 0;
	last_pts = -1;
	out_of_order = 0;
	uint64_t began = mach_absolute_time();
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
	VTDecompressionSessionFinishDelayedFrames(session);
	VTDecompressionSessionWaitForAsynchronousFrames(session);
	{
		mach_timebase_info_data_t tb;
		double s;

		mach_timebase_info(&tb);
		s = (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e9;
		if (quiet && frames % 8 != 0) {
			printf("vttest: the last %d frames' CRCs:", frames % 8);
			for (int i = 0; i < frames % 8; i++) {
				printf(" %08x", crcs[i]);
			}
			printf("\n");
		}
		printf("vttest: %d access units in, %d frames out%s, %.2f s (%.1f frames/s)\n", sent, frames,
		    out_of_order ? ", SOME OUT OF ORDER" : "", s, s > 0 ? frames / s : 0);
		printf("vttest: of that, %.2f s reading the frames for their CRCs (this test's own time)\n", checking);
	}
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
		sleep(120);
		setvbuf(stdout, NULL, _IOLBF, 0);
		for (int k = 0; k < 2; k++) {
			const char *where = k == 0 ? "/hakios/share" : "/hakios/fw";
			DIR *dir = opendir(where);
			struct dirent *e;
			char path[300];

			while (dir != NULL && (e = readdir(dir)) != NULL) {
				if (strncmp(e->d_name, "venus-test", 10) == 0 && strstr(e->d_name, ".h264") != NULL) {
					snprintf(path, sizeof(path), "%s/%s", where, e->d_name);
					run(path);
				}
			}
			if (dir != NULL) {
				closedir(dir);
			}
		}
		return 0;
	}
	if (argc > 1) {
		return run(argv[1]);
	}
	return run(access("/hakios/share/venus-test.h264", R_OK) == 0 ? "/hakios/share/venus-test.h264" :
	           "/hakios/fw/venus-test.h264");
}
