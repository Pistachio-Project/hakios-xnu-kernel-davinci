#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../drivers/board/venus_hfi_encode.h"

#define CHECK(v) do { if (!(v)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #v); return 1; } } while (0)

/*
 * The vendor's wire layouts (Xiaomi_Kernel_OpenSource davinci-p-oss, drivers/media/platform/msm/vidc), field by field:
 * vidc_hfi.h:427-444 (ETB, raw input), :464-476 (FTB), :617-637 (FBD of a compressed buffer), and the set-property
 * header of hfi_packetization.c {size, type, session, num_properties, id, payload}.
 */
typedef uint32_t u32;
struct etb { u32 size, type, session, view_id, ts_hi, ts_lo, flags, mark_target, mark_data, alloc_len, filled_len, offset,
	     input_tag, packet_buffer, extradata, rg[1]; };
struct ftb { u32 size, type, session, stream_id, offset, alloc_len, filled_len, output_tag, packet_buffer, extradata, rg[1]; };
struct fbd { u32 size, type, session, ts_hi, ts_lo, error, flags, mark_target, mark_data, stats, offset, alloc_len,
	     filled_len, input_tag, output_tag, picture_type, packet_buffer, extradata; };

static int check_vendor_layouts(void)
{
	uint32_t p[16], reply[19] = { 0 };
	struct etb e = { sizeof(e), 0x211004, 7, 0, 0, 33333, 0x11, 0, 0, 147456, 147456, 0, 0x40400000, 0x40400000, 0, { 0 } };
	struct ftb f = { sizeof(f), 0x211005, 7, 0, 0, 691200, 0, 0x40500000, 0x40500000, 0, { 0 } };
	struct fbd d = { .size = 76, .type = 0x221008, .error = 0, .flags = 0x30, .offset = 16, .filled_len = 1234,
			 .picture_type = 1, .packet_buffer = 0x40500000 };
	struct venus_enc_fbd got;
	struct venus_enc_prop prop[VENUS_ENC_PROPS];
	/* {id, payload words}: ids from vidc_hfi_helper.h, payload structs' sizes from the same file */
	static const struct { u32 id, words; } want[VENUS_ENC_PROPS] = {
		{ 0x1001, 3 }, { 0x1001, 3 }, { 0x1003, 2 }, { 0x2001, 2 }, { 0x2006003, 2 }, { 0x2006002, 1 }, { 0x2005004, 1 },
		{ 0x2006001, 2 }, { 0x1005, 2 }, { 0x2006008, 1 }, { 0x1017, 1 }, { 0x1015, 1 }, { 0x2002, 1 } };

	venus_enc_etb(p, 7, 33333, 0x11, 147456, 0x40400000);
	CHECK(sizeof(e) == 64 && memcmp(p, &e, sizeof(e)) == 0);
	venus_enc_ftb_packet(p, 7, 691200, 0x40500000);
	CHECK(sizeof(f) == 44 && memcmp(p, &f, sizeof(f)) == 0);
	CHECK(sizeof(d) == 72);
	memcpy(reply, &d, sizeof(d));
	CHECK(venus_enc_fbd_parse(reply, 19, &got) && got.error == 0 && got.flags == 0x30 && got.offset == 16 &&
	    got.filled == 1234 && got.picture == 1 && got.iova == 0x40500000);
	CHECK(!venus_enc_fbd_parse(reply, 17, &got));

	for (int hevc = 0; hevc < 2; hevc++) {
		venus_enc_props(prop, 320, 240, 30, 512000, hevc);
		for (unsigned i = 0; i < VENUS_ENC_PROPS; i++) {
			u32 wire[8];

			CHECK(prop[i].id == want[i].id && prop[i].n == want[i].words);
			CHECK(venus_enc_property_packet(wire, 7, prop[i].id, prop[i].v, prop[i].n) == 5 + want[i].words);
			CHECK(wire[0] == 4 * (5 + want[i].words) && wire[1] == 0x11001 && wire[2] == 7 && wire[3] == 1 &&
			    wire[4] == want[i].id && memcmp(&wire[5], prop[i].v, 4 * want[i].words) == 0);
		}
		/* {buffer_type, width, height} */
		CHECK(prop[0].v[0] == 2 && prop[1].v[0] == 1 && prop[0].v[1] == 320 && prop[0].v[2] == 240);
		/* frame rate is the output's, in Q16; {bitrate, all layers}; {profile, level} */
		CHECK(prop[3].v[0] == 2 && prop[3].v[1] == 30u << 16);
		CHECK(prop[7].v[0] == 512000 && prop[7].v[1] == 0xff);
		CHECK(prop[8].v[0] == 1 && prop[8].v[1] == (hevc ? 0x10000008u : 0x100u));
	}
	return 0;
}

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
	if (check_vendor_layouts() != 0) return 1;
	puts("venus HFI encoder packet builders: ok");
	return 0;
}
