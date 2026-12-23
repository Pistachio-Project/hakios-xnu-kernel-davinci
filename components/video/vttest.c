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
 * CRCs eight to a line rather than a line a frame, and every clip the time its decode took. A known clip ends in a
 * "vttest: PASS" or "FAIL" line: every frame's CRC equal, from a hardware decoder. Frame i's presentation time is its
 * place in decode order, so the CRCs known are in decode order and a frame given to the wrong sample shows.
 *
 * Then, with HEVC clips (--boot; the biggest one, venus-test-1080p.hevc where the image's fw/ has it: 1920x1080 with B
 * frames): a flush and a seek back to the start in one session; two sessions at once (the second is the software
 * decoder's: the hardware has one); a new format in a running session.
 *
 * vttest=2 instead: the encoder (components/video/video_encoder.c). Moving pictures made here are encoded as an application
 * would, then decoded again and compared with what they were: for every size and profile a "vttest: PASS" or "FAIL encode"
 * line. PASS: the hardware did it, every picture came back in order, 30 dB or better in luma and chroma, key frames where
 * asked for and nowhere else. Also 1080p at 60 a second, and two sessions at once (the second must be the software's). The bitrates are only said. The pictures are of the encoder's own pool, at
 * 320x240 ones made here; the hardware read all of them in place (the kernel's "0 pictures copied"), so its copy path is not tested.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* in the SDK's header only for macOS; VideoToolbox exports it on iOS too */
extern const CFStringRef kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;

static double checking;        /* seconds in the callback reading the frames (lock, CRC, unlock): the test's own time */
static bool hevc;              /* the clip being loaded */

/* what a session gave back */
struct out {
	int frames, errors, out_of_order, quiet;
	int64_t last_pts;
	uint32_t crcs[8], all[64];     /* the last eight; by presentation time (decode order), the first 64 */
	bool seen[64];
};

/* a clip as a player has it: the format and one sample per access unit, in decode order */
struct clip {
	const char *path;
	CMVideoFormatDescriptionRef format;
	CMSampleBufferRef *au;
	int n;
};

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
	/* (testsrc2, x265 bframes=3: decode order, the display order's 0 4 2 1 3 8 6 5 7 9) */
	{ "venus-test-1080p.hevc", { 0x6a9e3556, 0x69b4c83b, 0x9bfa9c1e, 0x9a7d78ef, 0xb8455ef9, 0xa617b44b, 0x35b9ffdc,
	                             0x893d37f7, 0xe0eda2d4, 0xb4a9da95 } },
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
	struct out *o = ref;

	(void)frame_ref, (void)flags, (void)duration;
	if (status != 0 || image == NULL) {
		printf("vttest: frame %d: error %d\n", o->frames++, (int)status);
		o->errors++;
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
		if (pts.value >= 0 && pts.value < 64) {
			o->all[pts.value] = crc;
			o->seen[pts.value] = true;
		}
		if (!o->quiet) {
			printf("vttest: frame %d: %zux%zu '%c%c%c%c' stride %zu, pts %lld, luma crc32 %08x\n", o->frames, w, h,
			    (char)(format >> 24), (char)(format >> 16), (char)(format >> 8), (char)format, stride, pts.value, crc);
		} else {
			o->crcs[o->frames % 8] = crc;
			if (o->frames % 8 == 7) {
				printf("vttest: frames %d-%d: %08x %08x %08x %08x %08x %08x %08x %08x\n", o->frames - 7, o->frames,
				    o->crcs[0], o->crcs[1], o->crcs[2], o->crcs[3], o->crcs[4], o->crcs[5], o->crcs[6], o->crcs[7]);
			}
		}
		o->out_of_order += pts.value <= o->last_pts;
		o->last_pts = pts.value;
	}
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	checking += (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e9;
	o->frames++;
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

/* the clip read into samples; false (and said) when it cannot be */
static bool
load(const char *path, struct clip *c)
{
	struct stat st;
	uint8_t *data, *sample;
	const uint8_t *nal, *vps = NULL, *sps = NULL, *pps = NULL;
	size_t at = 0, len, vps_len = 0, sps_len = 0, pps_len = 0, fill = 0;
	int fd = open(path, O_RDONLY), room = 0;
	OSStatus status;

	memset(c, 0, sizeof(*c));
	c->path = path;
	if (fd < 0 || fstat(fd, &st) != 0 || (data = malloc((size_t)st.st_size)) == NULL ||
	    read(fd, data, (size_t)st.st_size) != st.st_size || (sample = malloc((size_t)st.st_size * 2 + 64)) == NULL) {
		printf("vttest: can't read %s\n", path);
		return false;
	}
	close(fd);
	hevc = strlen(path) > 5 && strcmp(path + strlen(path) - 5, ".hevc") == 0;
	while ((len = next_nal(data, (size_t)st.st_size, &at, &nal)) != 0 && (sps == NULL || pps == NULL || (hevc && vps == NULL))) {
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
		    &c->format) : -1;
	} else {
		const uint8_t *sets[2] = { sps, pps };
		const size_t sizes[2] = { sps_len, pps_len };

		status = sps && pps ? CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &c->format) : -1;
	}
	if (status != 0) {
		printf("vttest: no format from the clip's parameter sets (%d)\n", (int)status);
		return false;
	}
	/* access units: each slice with the non-slice units before it, as 4-byte length-prefixed units */
	at = 0;
	for (;;) {
		len = next_nal(data, (size_t)st.st_size, &at, &nal);
		if (len != 0 && !is_params(nal)) {
			sample[fill] = (uint8_t)(len >> 24), sample[fill + 1] = (uint8_t)(len >> 16);
			sample[fill + 2] = (uint8_t)(len >> 8), sample[fill + 3] = (uint8_t)len;
			memcpy(sample + fill + 4, nal, len);
			fill += 4 + len;
		}
		if (fill != 0 && (len == 0 || is_slice(nal))) {
			CMBlockBufferRef block = NULL;
			CMSampleBufferRef buffer = NULL;
			CMSampleTimingInfo timing = { CMTimeMake(1, 30), CMTimeMake(c->n, 30), kCMTimeInvalid };

			status = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, fill, NULL, NULL, 0, fill, 0, &block);
			if (status == 0) {
				status = CMBlockBufferReplaceDataBytes(sample, block, 0, fill);
			}
			if (status == 0) {
				status = CMSampleBufferCreateReady(NULL, block, c->format, 1, 1, &timing, 1, &fill, &buffer);
			}
			if (block != NULL) {
				CFRelease(block);
			}
			if (status == 0 && c->n == room) {
				void *more = realloc(c->au, sizeof(*c->au) * (size_t)(room += 64));

				status = more != NULL ? 0 : -1;
				c->au = more != NULL ? more : c->au;
			}
			if (status != 0) {
				printf("vttest: access unit %d: no sample (%d)\n", c->n, (int)status);
				return false;
			}
			c->au[c->n++] = buffer;
			fill = 0;
		}
		if (len == 0) {
			break;
		}
	}
	free(sample);
	free(data);
	return true;
}

static void
unload(struct clip *c)
{
	for (int i = 0; i < c->n; i++) {
		CFRelease(c->au[i]);
	}
	free(c->au);
	if (c->format != NULL) {
		CFRelease(c->format);
	}
}

/* a session as an application makes it (NV12), its frames into `o'; *hardware: whose decoder it got */
static VTDecompressionSessionRef
start(const struct clip *c, struct out *o, bool *hardware)
{
	int32_t nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &nv12);
	const void *keys[1] = { kCVPixelBufferPixelFormatTypeKey }, *values[1] = { number };
	CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	VTDecompressionOutputCallbackRecord callback = { decoded, o };
	VTDecompressionSessionRef session = NULL;
	CFBooleanRef is = NULL;
	OSStatus status;

	memset(o, 0, sizeof(*o));
	o->last_pts = -1;
	o->quiet = c->n > 12;
	status = VTDecompressionSessionCreate(NULL, c->format, NULL, attributes, &callback, &session);
	CFRelease(attributes);
	CFRelease(number);
	if (status != 0) {
		printf("vttest: no decompression session (%d)\n", (int)status);
		return NULL;
	}
	VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &is);
	*hardware = is == kCFBooleanTrue;
	return session;
}

static void
feed(VTDecompressionSessionRef session, const struct clip *c, int i)
{
	OSStatus status = VTDecompressionSessionDecodeFrame(session, c->au[i], 0, NULL, NULL);

	if (status != 0) {
		printf("vttest: access unit %d: error %d\n", i, (int)status);
	}
}

static void
flush(VTDecompressionSessionRef session)
{
	VTDecompressionSessionFinishDelayedFrames(session);
	VTDecompressionSessionWaitForAsynchronousFrames(session);
}

static void
finish(VTDecompressionSessionRef session)
{
	flush(session);
	VTDecompressionSessionInvalidate(session);
	CFRelease(session);
}

/* how many of the first `n' access units' frames are ffmpeg's (n: 10 at most; -1: a clip not known) */
static int
equal(const struct clip *c, const struct out *o, int n)
{
	const char *base = strrchr(c->path, '/') != NULL ? strrchr(c->path, '/') + 1 : c->path;

	for (size_t k = 0; k < sizeof(known) / sizeof(known[0]); k++) {
		if (strcmp(base, known[k].name) == 0) {
			int same = 0;

			for (int i = 0; i < n && i < 10; i++) {
				same += o->seen[i] && o->all[i] == known[k].crc[i];
			}
			return same;
		}
	}
	return -1;
}

static void
verdict(bool pass, const char *what, const struct clip *c, int same, int n, bool hardware)
{
	printf("vttest: %s %s %s: %d of %d luma CRCs equal ffmpeg's, the %s decoder\n", pass ? "PASS" : "FAIL", what, c->path,
	    same, n, hardware ? "HARDWARE" : "software");
}

static int
run(const char *path)
{
	struct clip c;
	struct out o;
	VTDecompressionSessionRef session;
	bool hardware = false;

	if (!load(path, &c) || (session = start(&c, &o, &hardware)) == NULL) {
		printf("vttest: FAIL decode %s\n", path);
		unload(&c);
		return 1;
	}
	printf("vttest: %s: a session with %s decoder\n", path, hardware ? "a HARDWARE" : "the software");
	checking = 0;
	uint64_t began = mach_absolute_time();
	for (int i = 0; i < c.n; i++) {
		feed(session, &c, i);
	}
	flush(session);
	{
		mach_timebase_info_data_t tb;
		double s;
		int same;

		mach_timebase_info(&tb);
		s = (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e9;
		if (o.quiet && o.frames % 8 != 0) {
			printf("vttest: the last %d frames' CRCs:", o.frames % 8);
			for (int i = 0; i < o.frames % 8; i++) {
				printf(" %08x", o.crcs[i]);
			}
			printf("\n");
		}
		printf("vttest: %d access units in, %d frames out%s, %.2f s (%.1f frames/s)\n", c.n, o.frames,
		    o.out_of_order ? ", SOME OUT OF ORDER" : "", s, s > 0 ? o.frames / s : 0);
		printf("vttest: of that, %.2f s reading the frames for their CRCs (this test's own time)\n", checking);
		same = equal(&c, &o, 10);
		if (same >= 0) {
			verdict(same == 10 && o.frames == c.n && o.errors == 0 && hardware, "decode", &c, same, 10, hardware);
		}
	}
	finish(session);
	unload(&c);
	return 0;
}

/* half the clip, a flush, then from the start again in the same session (a seek to the first key frame) */
static void
run_flush(const char *path)
{
	struct clip c;
	struct out o;
	VTDecompressionSessionRef session;
	bool hardware = false;
	int half, first, second;

	if (!load(path, &c) || (session = start(&c, &o, &hardware)) == NULL) {
		printf("vttest: FAIL flush %s\n", path);
		unload(&c);
		return;
	}
	half = c.n / 2;
	for (int i = 0; i < half; i++) {
		feed(session, &c, i);
	}
	flush(session);
	first = equal(&c, &o, half);
	memset(o.seen, 0, sizeof(o.seen));
	o.last_pts = -1;
	for (int i = 0; i < c.n; i++) {
		feed(session, &c, i);
	}
	flush(session);
	second = equal(&c, &o, c.n);
	verdict(first == half && second == 10 && o.errors == 0 && o.frames == half + c.n && hardware, "flush+seek", &c,
	    first + second, half + 10, hardware);
	finish(session);
	unload(&c);
}

/* two sessions at once, a sample each in turn: the first the hardware's, the second the software decoder's */
static void
run_two(const char *path)
{
	struct clip c;
	struct out a, b;
	VTDecompressionSessionRef one = NULL, two = NULL;
	bool hw_one = false, hw_two = false;

	if (!load(path, &c) || (one = start(&c, &a, &hw_one)) == NULL || (two = start(&c, &b, &hw_two)) == NULL) {
		printf("vttest: FAIL two sessions %s\n", path);
	} else {
		for (int i = 0; i < c.n; i++) {
			feed(one, &c, i);
			feed(two, &c, i);
		}
		flush(one);
		flush(two);
		verdict(equal(&c, &a, 10) == 10 && a.errors == 0 && hw_one, "two sessions (first)", &c, equal(&c, &a, 10), 10,
		    hw_one);
		verdict(equal(&c, &b, 10) == 10 && b.errors == 0 && !hw_two, "two sessions (second)", &c, equal(&c, &b, 10), 10,
		    hw_two);
	}
	if (one != NULL) {
		finish(one);
	}
	if (two != NULL) {
		finish(two);
	}
	unload(&c);
}

/* a sample of another format into a running session (a resolution change); either right frames or a clean refusal */
static void
run_change(const char *from, const char *to)
{
	struct clip a = { 0 }, b = { 0 };
	struct out o;
	VTDecompressionSessionRef session = NULL;
	bool hardware = false;

	if (!load(from, &a) || !load(to, &b) || (session = start(&a, &o, &hardware)) == NULL) {
		printf("vttest: FAIL change %s\n", to);
	} else {
		OSStatus refused = 0;
		int same;

		for (int i = 0; i < a.n; i++) {
			feed(session, &a, i);
		}
		flush(session);
		memset(o.seen, 0, sizeof(o.seen));
		o.frames = o.errors = 0;
		for (int i = 0; i < b.n && refused == 0; i++) {
			refused = VTDecompressionSessionDecodeFrame(session, b.au[i], 0, NULL, NULL);
		}
		flush(session);
		same = equal(&b, &o, 10);
		printf("vttest: %s change %s to %s: status %d, %d frames, %d equal ffmpeg's, %d errors\n",
		    refused != 0 || (same == 10 && o.errors == 0) ? "PASS" : "FAIL", from, to, (int)refused, o.frames, same,
		    o.errors);
	}
	if (session != NULL) {
		finish(session);
	}
	unload(&a);
	unload(&b);
}

/* ---- vttest=2: the encoder ---- */

extern const CFStringRef kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder;

#define ENC_N           60
#define ENC_FORCED      20      /* a key frame is asked for here */
#define ENC_RATE        40      /* from here on half the bitrate */

struct encoded {
	CMSampleBufferRef sample[ENC_N];
	int n, errors, dropped;
	int32_t w, h;
	int compared;
	double worst_y, worst_c;
};

/* picture i: a ramp, a bright square moving over it, a chroma ramp moving the other way; the same bytes each time */
static void
paint(uint8_t *y, size_t ys, uint8_t *c, size_t cs, int32_t w, int32_t h, int i)
{
	const int side = h / 4, sx = (i * 8) % (w - side), sy = h / 3;

	for (int r = 0; r < h; r++) {
		for (int x = 0; x < w; x++) {
			y[(size_t)r * ys + (size_t)x] = x >= sx && x < sx + side && r >= sy && r < sy + side ? 220 :
			    (uint8_t)(40 + (x * 100 / w) + (r * 60 / h));
		}
	}
	for (int r = 0; r < h / 2; r++) {
		for (int x = 0; x < w / 2; x++) {
			c[(size_t)r * cs + 2 * (size_t)x] = (uint8_t)(90 + (x * 2 + w - i * 4) % w * 70 / w);
			c[(size_t)r * cs + 2 * (size_t)x + 1] = (uint8_t)(100 + r * 100 / h);
		}
	}
}

static double
psnr(const uint8_t *a, size_t as, const uint8_t *b, size_t bs, int32_t w, int32_t h)
{
	uint64_t sum = 0;

	for (int r = 0; r < h; r++) {
		for (int x = 0; x < w; x++) {
			int d = (int)a[(size_t)r * as + (size_t)x] - b[(size_t)r * bs + (size_t)x];

			sum += (uint64_t)(d * d);
		}
	}
	return sum == 0 ? 99 : 10 * __builtin_log10(255.0 * 255 * w * h / (double)sum);
}

static void
encoded(void *ref, void *frame_ref, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
	struct encoded *e = ref;

	(void)frame_ref;
	if (status != 0) {
		printf("vttest: encode: frame error %d\n", (int)status);
		e->errors++;
	} else if (sample == NULL || (flags & kVTEncodeInfo_FrameDropped) != 0) {
		e->dropped++;
	} else if (e->n < ENC_N) {
		e->sample[e->n++] = (CMSampleBufferRef)CFRetain(sample);
	}
}

static void
compared(void *ref, void *frame_ref, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration)
{
	struct encoded *e = ref;
	size_t ys = (size_t)e->w, cs = (size_t)e->w;
	uint8_t *want = malloc(ys * (size_t)e->h * 3 / 2);
	double y, c;

	(void)frame_ref, (void)flags, (void)duration;
	if (status != 0 || image == NULL || want == NULL || CVPixelBufferGetWidth(image) != (size_t)e->w ||
	    CVPixelBufferGetHeight(image) != (size_t)e->h) {
		e->errors++;
		free(want);
		return;
	}
	paint(want, ys, want + ys * (size_t)e->h, cs, e->w, e->h, (int)pts.value);
	CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	y = psnr(want, ys, CVPixelBufferGetBaseAddressOfPlane(image, 0), CVPixelBufferGetBytesPerRowOfPlane(image, 0), e->w, e->h);
	c = psnr(want + ys * (size_t)e->h, cs, CVPixelBufferGetBaseAddressOfPlane(image, 1), CVPixelBufferGetBytesPerRowOfPlane(image, 1),
	    e->w, e->h / 2);
	CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
	free(want);
	e->worst_y = y < e->worst_y ? y : e->worst_y;
	e->worst_c = c < e->worst_c ? c : e->worst_c;
	e->compared++;
}

static void
set_number(VTCompressionSessionRef s, CFStringRef key, int32_t value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);
	OSStatus status = VTSessionSetProperty(s, key, n);

	if (status != 0) {
		printf("vttest: encode: a property was not taken: %d\n", (int)status);
	}
	CFRelease(n);
}

static bool
is_key(CMSampleBufferRef sample)
{
	CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(sample, false);

	return a == NULL || CFArrayGetCount(a) == 0 ||
	    CFDictionaryGetValue(CFArrayGetValueAtIndex(a, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
}

/* ENC_N pictures of w x h at `fps' a second encoded with `profile' at `bitrate', decoded and compared; by the hardware, or not */
static void
run_encode(CMVideoCodecType codec, CFStringRef profile, int32_t w, int32_t h, int32_t fps, int32_t bitrate, bool by_hardware)
{
	const void *keys[2] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferIOSurfacePropertiesKey };
	const int32_t nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	CFNumberRef format = CFNumberCreate(NULL, kCFNumberSInt32Type, &nv12);
	CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const void *values[2] = { format, none };
	CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	const void *force_key[1] = { kVTEncodeFrameOptionKey_ForceKeyFrame }, *yes[1] = { kCFBooleanTrue };
	CFDictionaryRef force = CFDictionaryCreate(NULL, force_key, yes, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	struct encoded e = { .w = w, .h = h, .worst_y = 99, .worst_c = 99 };
	VTCompressionSessionRef session = NULL;
	VTDecompressionSessionRef decoder = NULL;
	CFTypeRef read_by = NULL;       /* kCFBooleanTrue: the hardware decoder reads them back */
	VTDecompressionOutputCallbackRecord callback = { compared, &e };
	CFTypeRef hardware = NULL;
	char name[64] = "", key_list[80] = "";
	size_t bytes[2] = { 0, 0 };
	bool keys_right = true, in_order = true;
	double seconds = 0;
	mach_timebase_info_data_t base;
	OSStatus status;

	mach_timebase_info(&base);
	CFStringGetCString(profile, name, sizeof(name), kCFStringEncodingUTF8);
	status = VTCompressionSessionCreate(NULL, w, h, codec, NULL, attributes, NULL, encoded, &e, &session);
	if (status == 0) {
		status = VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, profile);
		set_number(session, kVTCompressionPropertyKey_AverageBitRate, bitrate);
		set_number(session, kVTCompressionPropertyKey_ExpectedFrameRate, fps);
		set_number(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, 1000);
		(void)VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
		(void)VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hardware);
	}
	for (int i = 0; i < ENC_N && status == 0 && e.errors < 8; i++) {
		CVPixelBufferRef b = NULL;
		uint64_t t;

		CVPixelBufferPoolRef pool = w != 320 ? VTCompressionSessionGetPixelBufferPool(session) : NULL;

		status = pool != NULL ? CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b) :
		    CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, nv12, attributes, &b);
		if (status != 0) {
			break;
		}
		CVPixelBufferLockBaseAddress(b, 0);
		paint(CVPixelBufferGetBaseAddressOfPlane(b, 0), CVPixelBufferGetBytesPerRowOfPlane(b, 0), CVPixelBufferGetBaseAddressOfPlane(b, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(b, 1), w, h, i);
		CVPixelBufferUnlockBaseAddress(b, 0);
		if (i == ENC_RATE) {
			set_number(session, kVTCompressionPropertyKey_AverageBitRate, bitrate / 2);
		}
		t = mach_absolute_time();
		status = VTCompressionSessionEncodeFrame(session, b, CMTimeMake(i, fps), CMTimeMake(1, fps), i == ENC_FORCED ? force : NULL, NULL,
		    NULL);
		if (status == 0) {
			status = VTCompressionSessionCompleteFrames(session, CMTimeMake(i, fps));
		}
		seconds += (double)(mach_absolute_time() - t) * base.numer / base.denom / 1e9;
		CVPixelBufferRelease(b);
	}
	if (session != NULL) {
		VTCompressionSessionInvalidate(session);        /* (the hardware is free for the decoder) */
		CFRelease(session);
	}
	for (int i = 0; i < e.n; i++) {
		int64_t at = CMSampleBufferGetPresentationTimeStamp(e.sample[i]).value;

		bytes[at >= ENC_RATE] += CMSampleBufferGetTotalSampleSize(e.sample[i]);
		in_order = in_order && at == i;
		if (is_key(e.sample[i])) {
			snprintf(key_list + strlen(key_list), sizeof(key_list) - strlen(key_list), " %lld", at);
		}
		keys_right = keys_right && is_key(e.sample[i]) == (at == 0 || at == ENC_FORCED);
	}
	if (status == 0 && e.n > 0) {
		status = VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(e.sample[0]), NULL, attributes, &callback,
		    &decoder);
		for (int i = 0; i < e.n && status == 0; i++) {
			status = VTDecompressionSessionDecodeFrame(decoder, e.sample[i], 0, NULL, NULL);
		}
		if (decoder != NULL) {
			(void)VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &read_by);
			VTDecompressionSessionWaitForAsynchronousFrames(decoder);
			VTDecompressionSessionInvalidate(decoder);
			CFRelease(decoder);
		}
	}
	printf("vttest: %s encode %s %dx%d at %d/s: status %d, the %s encoder, %d of %d frames (%d dropped, %d errors), %d compared, worst %.1f dB "
	    "luma %.1f dB chroma, keys%s, %.0f then %.0f kbit/s of %d and %d, %.1f ms a frame, read back by the %s decoder\n",
	    status == 0 && (hardware == kCFBooleanTrue) == by_hardware && e.n == ENC_N && e.compared == ENC_N && e.errors == 0 && in_order && keys_right &&
	    e.worst_y >= 30 && e.worst_c >= 30 ? "PASS" : "FAIL", name, w, h, fps, (int)status,
	    hardware == kCFBooleanTrue ? "HARDWARE" : "software", e.n, ENC_N, e.dropped, e.errors, e.compared, e.worst_y, e.worst_c, key_list,
	    bytes[0] * 8.0 * fps / ENC_RATE / 1000, bytes[1] * 8.0 * fps / (ENC_N - ENC_RATE) / 1000, bitrate / 1000, bitrate / 2000,
	    seconds * 1000 / ENC_N, read_by == kCFBooleanTrue ? "HARDWARE" : "software");
	for (int i = 0; i < e.n; i++) {
		CFRelease(e.sample[i]);
	}
	if (read_by != NULL) {
		CFRelease(read_by);
	}
	if (hardware != NULL) {
		CFRelease(hardware);
	}
	CFRelease(force);
	CFRelease(attributes);
	CFRelease(none);
	CFRelease(format);
}

/* a second session while the first one has the hardware: both come out right, the second by VideoToolbox's software */
static void *
first_encoder(void *unused)
{
	(void)unused;
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_High_AutoLevel, 1920, 1080, 30, 10000000, true);
	return NULL;
}

static void
run_two_encoders(void)
{
	pthread_t first;

	if (pthread_create(&first, NULL, first_encoder, NULL) != 0) {
		printf("vttest: FAIL two encoders: no thread\n");
		return;
	}
	usleep(300000);         /* (the first has its session by now, and takes seconds for its pictures) */
	printf("vttest: two encoders at once: the second begins\n");
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_Main_AutoLevel, 640, 360, 30, 2000000, false);
	pthread_join(first, NULL);
	printf("vttest: two encoders at once: both over\n");
}

static void
run_encoder(bool with_hevc)
{
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_Baseline_AutoLevel, 320, 240, 30, 1000000, true);
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_Main_AutoLevel, 640, 360, 30, 2000000, true);
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_High_AutoLevel, 1280, 720, 30, 5000000, true);
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_High_AutoLevel, 1920, 1080, 30, 10000000, true);
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_High_AutoLevel, 1080, 2340, 30, 12000000, true);
	run_encode(kCMVideoCodecType_H264, kVTProfileLevel_H264_High_AutoLevel, 1920, 1080, 60, 16000000, true);
	run_two_encoders();
	if (with_hevc) {
		run_encode(kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main_AutoLevel, 320, 240, 30, 1000000, true);
		run_encode(kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main_AutoLevel, 1920, 1080, 30, 8000000, true);
		run_encode(kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main_AutoLevel, 1080, 2340, 30, 10000000, true);
	}
	printf("vttest: encoder tests done\n");
}

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--boot") == 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
			return 0;
		}
		if (strstr(args, "vttest=2") != NULL) {         /* (the encoder, see run_encode) */
			sleep(90);
			setvbuf(stdout, NULL, _IOLBF, 0);
			run_encoder(strstr(args, "hakios_vhevcenc=1") != NULL);
			return 0;
		}
		if (strstr(args, "vttest=1") == NULL) {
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
		{
			const char *big = access("/hakios/fw/venus-test-1080p.hevc", R_OK) == 0 ? "/hakios/fw/venus-test-1080p.hevc" :
			    "/hakios/fw/venus-test.hevc";

			if (access(big, R_OK) == 0) {
				run_flush(big);
				run_two(big);
				run(big);       /* (the hardware free again after two) */
				if (access("/hakios/fw/venus-test-crop.hevc", R_OK) == 0) {
					run_change(big, "/hakios/fw/venus-test-crop.hevc");
				}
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
