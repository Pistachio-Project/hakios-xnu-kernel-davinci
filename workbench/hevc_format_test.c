/* components/video/hevc_format.h: what goes to the hardware HEVC decoder and what stays software */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../components/video/hevc_format.h"

int
main(void)
{
	uint8_t c[23] = { 1, 0x01, 0x60, 0, 0, 0 };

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
	c[1] = 0x03, c[2] = 0x70;                               /* Main Still Picture, Main-compatible */
	assert(hevc_hvcc_refused(c, sizeof(c)) == NULL);

	uint8_t sps[8] = { 0x42, 0x01, 0x01, 0x01, 0x60 };

	assert(hevc_sps_refused(sps, sizeof(sps)) == NULL);
	assert(hevc_sps_refused(sps, 7) != NULL);
	sps[3] = 0x02, sps[4] = 0x20;
	assert(hevc_sps_refused(sps, sizeof(sps)) != NULL);
	sps[0] = 0x40;                                          /* a VPS */
	assert(hevc_sps_refused(sps, sizeof(sps)) != NULL);
	printf("hevc_format: ok\n");
	return 0;
}
