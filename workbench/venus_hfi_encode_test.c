#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../drivers/board/venus_hfi_encode.h"

#define CHECK(v) do { if (!(v)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); return 1; } } while (0)

int main(void)
{
	uint32_t p[8] = { 0 };
	const uint32_t frame_rate[2] = { 1, 30u << 16 };
	const uint32_t bitrate[2] = { 512000, 0 };
	/* Complete 0x221009 buffer-requirements reply from run 1 (0xd4 bytes, six 8-word records). */
	const uint32_t requirements[] = {
		0xd4, 0x221009, 0x76656e75, 1,
		0x202001, 1, 0x24000, 0, 3, 0, 3, 1, 0x100, 2, 0xa8c00, 0,
		2, 0, 2, 1, 0x100, 6, 0x3b7d00, 0, 1, 0, 1, 1, 1, 7,
		0xbb960, 0, 1, 0, 1, 1, 1, 8, 0x2c3000, 0, 1, 0, 1, 1, 1,
		9, 0x161000, 0, 2, 2, 2, 1, 1
	};
	CHECK(venus_enc_buffer_requirement_count(requirements, sizeof(requirements) / sizeof(requirements[0])) == 6);
	CHECK(requirements[0] == 0xd4 && requirements[1] == 0x221009 && requirements[4] == 0x202001);
	/* input: 0x24000 bytes, minimum 3; output: 0xa8c00 bytes, minimum 2. */
	CHECK(requirements[5] == 1 && requirements[6] == 0x24000 && requirements[8] == 3);
	CHECK(requirements[13] == 2 && requirements[14] == 0xa8c00 && requirements[16] == 2);
	venus_enc_session_init(p, 0x76656e75u, 1, 2);
	CHECK(p[0] == 20 && p[1] == 0x10007 && p[2] == 0x76656e75 && p[3] == 1 && p[4] == 2);
	CHECK(venus_enc_property_packet(p, 0x76656e75u, 0x2001, frame_rate, 2) == 7);
	CHECK(p[0] == 28 && p[1] == 0x11001 && p[2] == 0x76656e75 && p[3] == 1);
	CHECK(p[4] == 0x2001 && p[5] == 1 && p[6] == (30u << 16));
	CHECK(venus_enc_property_packet(p, 0x76656e75u, 0x2006001, bitrate, 2) == 7);
	CHECK(p[0] == 28 && p[4] == 0x2006001);
	puts("venus HFI encoder packet builders: ok");
	return 0;
}
