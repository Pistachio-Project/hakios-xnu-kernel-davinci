/* components/video/hevc_format.h: what goes to the hardware HEVC decoder and what stays software */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../components/video/hevc_format.h"

/* the first 22 bytes of real hvcC records: x265 4.4 through ffmpeg's libx265 (Main, Main 10, 4:2:2 at 10 bits, its
 * "mainstillpicture", which it writes as profile 4), and Apple's HEIC assets in iOS 27 (Main Still Picture, profile 3;
 * a Main one, profile 1) */
static const uint8_t main8[22] = { 0x01, 0x01, 0x60, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 0x1e, 0xf0, 0, 0xfc, 0xfd, 0xf8, 0xf8,
    0, 0, 0x0f };
static const uint8_t main10[22] = { 0x01, 0x02, 0x20, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 0x1e, 0xf0, 0, 0xfc, 0xfd, 0xfa, 0xfa,
    0, 0, 0x0f };
static const uint8_t yuv422[22] = { 0x01, 0x04, 0x08, 0, 0, 0, 0x9d, 0x08, 0, 0, 0, 0, 0x1e, 0xf0, 0, 0xfc, 0xfe, 0xfa, 0xfa,
    0, 0, 0x0f };
static const uint8_t x265_still[22] = { 0x01, 0x04, 0x08, 0, 0, 0, 0x9f, 0xa8, 0, 0, 0, 0, 0x1e, 0xf0, 0, 0xfc, 0xfd, 0xf8,
    0xf8, 0, 0, 0x0f };
static const uint8_t heic_still[22] = { 0x01, 0x03, 0x70, 0, 0, 0, 0xb0, 0, 0, 0, 0, 0, 0x5a, 0xf0, 0, 0xfc, 0xfd, 0xf8,
    0xf8, 0, 0, 0x0b };
static const uint8_t heic_main[22] = { 0x01, 0x01, 0x60, 0, 0, 0, 0xb0, 0, 0, 0, 0, 0, 0x5a, 0xf0, 0, 0xfc, 0xfd, 0xf8,
    0xf8, 0, 0, 0x0f };

int
main(void)
{
	uint8_t c[23] = { 1, 0x01, 0x60, 0, 0, 0 };

	assert(hevc_hvcc_refused(main8, sizeof(main8)) == NULL);
	assert(hevc_hvcc_refused(main10, sizeof(main10)) != NULL);
	assert(hevc_hvcc_refused(yuv422, sizeof(yuv422)) != NULL);
	assert(strstr(hevc_hvcc_refused(x265_still, sizeof(x265_still)), "Main profile") != NULL);
	assert(strstr(hevc_hvcc_refused(heic_still, sizeof(heic_still)), "still picture") != NULL);
	assert(hevc_hvcc_refused(heic_main, sizeof(heic_main)) == NULL);     /* a Main HEIC: the header cannot tell it from video */

	/* synthetic: the bit depth and chroma checks, with a Main profile */
	c[16] = 0xfd, c[17] = 0xf8, c[18] = 0xf8;               /* 4:2:0, 8 bits, reserved bits set */
	assert(hevc_hvcc_refused(c, sizeof(c)) == NULL);
	assert(hevc_hvcc_refused(c, 21) != NULL);
	c[17] = 0xfa;
	assert(strstr(hevc_hvcc_refused(c, sizeof(c)), "8 bits") != NULL);
	c[17] = 0xf8, c[18] = 0xfa;
	assert(hevc_hvcc_refused(c, sizeof(c)) != NULL);
	c[18] = 0xf8, c[16] = 0xfe;                             /* 4:2:2 */
	assert(hevc_hvcc_refused(c, sizeof(c)) != NULL);
	c[16] = 0xfc;                                           /* monochrome (HEIC gain maps) */
	assert(hevc_hvcc_refused(c, sizeof(c)) != NULL);
	c[16] = 0xfd, c[1] = 0x02, c[2] = 0x20;                 /* Main 10 */
	assert(hevc_hvcc_refused(c, sizeof(c)) != NULL);
	c[1] = 0x41, c[2] = 0x60;                               /* Main, but a profile space of 1 */
	assert(strstr(hevc_hvcc_refused(c, sizeof(c)), "profile space") != NULL);
	c[1] = 0x03, c[2] = 0x70;                               /* Main Still Picture, Main-compatible: software */
	assert(strstr(hevc_hvcc_refused(c, sizeof(c)), "still picture") != NULL);

	/* every length of a real record: the short ones refused, each read inside a block of exactly that length (run with
	 * -fsanitize=address to see a read past the end) */
	for (size_t n = 0; n < sizeof(main8); n++) {
		uint8_t *exact = malloc(n > 0 ? n : 1);

		assert(exact != NULL);
		memcpy(exact, main8, n);
		assert(hevc_hvcc_refused(exact, n) != NULL);
		free(exact);
	}

	uint8_t sps[8] = { 0x42, 0x01, 0x01, 0x01, 0x60 };

	assert(hevc_sps_refused(sps, sizeof(sps)) == NULL);
	assert(hevc_sps_refused(sps, 7) != NULL);
	for (size_t n = 0; n < 8; n++) {
		uint8_t *exact = malloc(n > 0 ? n : 1);

		assert(exact != NULL);
		memcpy(exact, sps, n);
		assert(hevc_sps_refused(exact, n) != NULL);
		free(exact);
	}
	sps[3] = 0x02, sps[4] = 0x20;
	assert(hevc_sps_refused(sps, sizeof(sps)) != NULL);
	sps[3] = 0x03, sps[4] = 0x70;                           /* Main Still Picture */
	assert(hevc_sps_refused(sps, sizeof(sps)) != NULL);
	sps[0] = 0x40;                                          /* a VPS */
	assert(hevc_sps_refused(sps, sizeof(sps)) != NULL);
	printf("hevc_format: ok\n");
	return 0;
}
