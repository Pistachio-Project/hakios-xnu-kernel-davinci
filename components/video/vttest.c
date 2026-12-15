/*
 * hakios-vttest [CLIP]: decode an H.264 or HEVC (a name ending .hevc) Annex B clip (one slice a frame) through VideoToolbox, as an application
 * would, and say which decoder did it (hardware or not) and every frame's luma CRC32 -- the same numbers
 * drivers/board/sm7150_venus.c's step 6 says for the clip decoded by the kernel, and ffmpeg for it on the computer.
 * CLIP: /hakios/share/venus-test.h264 when not given, else /hakios/fw/venus-test.h264 (the image's fw/, where the
 * kernel's step 6 reads it).
 *
 * hakios-vttest --boot: the same for every venus-test*.h264 in /hakios/share and /hakios/fw once the phone has started
 * (120 s: the first minutes are slow with the services settling, which timed every decoder far too slow), when
 * boot-arg vttest=1 asks for it; nothing otherwise (every image's job list starts it: root26-darwin.sh). Then every
 * venus-test*.hevc the same way (HEVC Main, 8-bit, x265, 16x16 coding blocks unless said: venus-test.hevc 320x240;
 * venus-test-ctu64.hevc 320x240 with 64x64 blocks, the last row of them partly outside the picture, no cropping;
 * venus-test-crop.hevc 320x180, coded 320x184 and cropped by the SPS's conformance window). The clips this file knows
 * the luma CRC32s of (ffmpeg's decode of them: known[]) are said to match or not, frame by frame. A clip of more than 12 frames gets its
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
static uint32_t all_crcs[64];  /* the first 64 frames' */
static bool hevc;               /* the clip being decoded */

/* ffmpeg's decode of the test clips (the luma plane's crc32, in display order; the clips are without B frames) */
static const struct { const char *name; uint32_t crc[10]; } known[] = {
	{ "venus-test.h264", { 0xf70b87df, 0xd916d8a0, 0xb518d2d8, 0xf930b0f3, 0xd1de399f, 0x7f2530b5, 0xe6eb1310, 0xdd0ee663,
	                       0x4b555012, 0xe184d897 } },
	{ "venus-test.hevc", { 0xad3691e1, 0x8fc3b231, 0x310bb8b4, 0xb56ddc31, 0x20889c59, 0x5dd03dc6, 0x88e39d4e, 0x915824b8,
	                       0x648e6064, 0xe713fde4 } },
	{ "venus-test-ctu64.hevc", { 0xa376b9ca, 0xb4004688, 0x09f10212, 0x4593778e, 0x5f31a9fa, 0xc53ad563, 0x5c5c200e,
	                             0x731247c6, 0x767f0197, 0xc3c30052 } },
	{ "venus-test-crop.hevc", { 0x421cf4b7, 0xc90daec4, 0x5b31fd98, 0x2ce428e0, 0x8fb645c4, 0x1b8f6476, 0x578f5719,
	                            0x16031af8, 0x3dc094bd, 0x4f6a9495 } },
};

/* the NAL unit's type: H.264 in the low 5 bits of its first byte, HEVC in bits 1-6 */
static int
nal_type(const uint8_t *nal)
{
	return hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
}

static bool
is_slice(const uint8_t *nal)
{
	int t = nal_type(nal);

	return hevc ? t < 32 : (t == 1 || t == 5);     /* (HEVC: VCL types 0-31; the clips have the slices of types 0-9, 16-21) */
}

static bool
is_params(const uint8_t *nal)
{
	int t = nal_type(nal);

	return hevc ? (t >= 32 && t <= 34) : (t == 7 || t == 8);       /* VPS SPS PPS; SPS PPS */
}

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
		if (frames < 64) {
			all_crcs[frames] = crc;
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
	const uint8_t *nal, *vps = NULL, *sps = NULL, *pps = NULL;
	size_t at = 0, len, vps_len = 0, sps_len = 0, pps_len = 0, fill = 0;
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
	hevc = strlen(path) > 5 && strcmp(path + strlen(path) - 5, ".hevc") == 0;
	while ((len = next_nal(clip, (size_t)st.st_size, &at, &nal)) != 0 && (sps == NULL || pps == NULL || (hevc && vps == NULL))) {
		int t = nal_type(nal);

		if (t == (hevc ? 32 : -1)) {
			vps = nal, vps_len = len;
		} else if (t == (hevc ? 33 : 7)) {
			sps = nal, sps_len = len;
		} else if (t == (hevc ? 34 : 8)) {
			pps = nal, pps_len = len;
		}
	}
	if (hevc) {
		const uint8_t *sets[3] = { vps, sps, pps };
		const size_t sizes[3] = { vps_len, sps_len, pps_len };

		status = vps && sps && pps ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, sets, sizes, 4, NULL,
		    &format) : -1;
	} else {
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
			slices += is_slice(nal);
		}
		quiet = slices > 12;
		(void)nal_count;
	}
	frames = 0;
	memset(all_crcs, 0, sizeof(all_crcs));
	last_pts = -1;
	out_of_order = 0;
	uint64_t began = mach_absolute_time();
	for (;;) {
		len = next_nal(clip, (size_t)st.st_size, &at, &nal);
		if (len != 0 && !is_params(nal)) {
			sample[fill] = (uint8_t)(len >> 24), sample[fill + 1] = (uint8_t)(len >> 16);
			sample[fill + 2] = (uint8_t)(len >> 8), sample[fill + 3] = (uint8_t)len;
			memcpy(sample + fill + 4, nal, len);
			fill += 4 + len;
		}
		if ((len == 0 || is_slice(nal)) && fill != 0) {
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
		for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); k++) {
			const char *base = strrchr(path, '/') != NULL ? strrchr(path, '/') + 1 : path;
			int same = 0;

			if (strcmp(base, known[k].name) != 0) {
				continue;
			}
			for (int i = 0; i < 10 && i < frames; i++) {
				same += all_crcs[i] == known[k].crc[i];
			}
			printf("vttest: %s: %d of %d luma CRCs equal ffmpeg's%s\n", base, same, 10, same == 10 && frames == 10 ? " (BIT EXACT)" :
			    " (DIFFERENT)");
		}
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
		/* (the H.264 clips of both places, then the HEVC ones: the two codecs after one another, the core with a first
		 * session's end and a second's open between them when venus_auto=1 has it down in between) */
		for (int k = 0; k < 4; k++) {
			const char *where = (k & 1) == 0 ? "/hakios/share" : "/hakios/fw", *extension = k < 2 ? ".h264" : ".hevc";
			DIR *dir = opendir(where);
			struct dirent *e;
			char path[300];

			while (dir != NULL && (e = readdir(dir)) != NULL) {
				if (strncmp(e->d_name, "venus-test", 10) == 0 && strstr(e->d_name, extension) != NULL) {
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
