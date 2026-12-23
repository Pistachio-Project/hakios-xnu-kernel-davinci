/*
 * Pure HFI (4xx) packet builders for the opt-in encoder test. Layouts and ids are Qualcomm's msm_vidc for this SoC
 * (Xiaomi_Kernel_OpenSource davinci-p-oss, drivers/media/platform/msm/vidc: vidc_hfi.h, vidc_hfi_helper.h,
 * hfi_packetization.c), checked against it by workbench/venus_hfi_encode_test.c.
 */
#ifndef HAKIOS_VENUS_HFI_ENCODE_H
#define HAKIOS_VENUS_HFI_ENCODE_H
#include <stdint.h>

static inline void
venus_enc_session_init(uint32_t packet[5], uint32_t session, uint32_t domain, uint32_t codec)
{
	packet[0] = 20;
	packet[1] = 0x10007u;
	packet[2] = session;
	packet[3] = domain;
	packet[4] = codec;
}

/* HFI 1.x session_set_property: one property id followed by its packed payload. */
static inline unsigned
venus_enc_property_packet(uint32_t packet[8], uint32_t session, uint32_t property,
    const uint32_t *value, unsigned value_words)
{
	packet[0] = (4u * (4u + value_words + 1u));
	packet[1] = 0x11001u;
	packet[2] = session;
	packet[3] = 1;
	packet[4] = property;
	for (unsigned i = 0; i < value_words; i++) packet[5 + i] = value[i];
	return 5u + value_words;
}

/*
 * The encoder's configuration, in msm_vidc's order: the formats (msm_venc.c:2705-2830, mainline venc.c venc_init_session),
 * the rate settings (mainline venc.c:661-860), then work route, work mode and core (msm_vidc_clocks.c:1197-1270,
 * 1340-1420; one core, mask 1). CBR, not VBR: with VBR the firmware runs a motion pass on the CVP, which froze the phone; CBR
 * skips it (venus.b02 0x56a34). With CBR msm_vidc.c:920-952 also sets the HRD buffer and low latency, which makes it mode 1;
 * route 1 up to 720p30. Ids: vidc_hfi_helper.h.
 */
struct venus_enc_prop {
	const char *name;
	uint32_t id;
	unsigned n;
	uint32_t v[3];
};
#define VENUS_ENC_PROPS 15

static inline void
venus_enc_props(struct venus_enc_prop out[VENUS_ENC_PROPS], uint32_t w, uint32_t h, uint32_t fps, uint32_t bitrate, int hevc)
{
	const int small = ((w + 15) / 16) * ((h + 15) / 16) * fps <= 80 * 45 * 30;      /* CBR_MB_LIMIT */
	const struct venus_enc_prop list[VENUS_ENC_PROPS] = {
		{ "output frame size", 0x1001u, 3, { 2, w, h } },
		{ "input frame size", 0x1001u, 3, { 1, w, h } },
		{ "input format NV12", 0x1003u, 2, { 1, 2 } },
		{ "frame rate", 0x2001u, 2, { 2, fps << 16 } },
		{ "intra period", 0x2006003u, 2, { 29, 0 } },           /* {pframes, bframes} */
		{ "IDR period", 0x2006002u, 1, { 1 } },
		{ "rate control CBR CFR", 0x2005004u, 1, { 0x1000005u } },
		{ "bitrate", 0x2006001u, 2, { bitrate, 0xffu } },       /* layer: MSM_VIDC_ALL_LAYER_ID */
		/* {profile, level}: H.264 baseline 3.0; HEVC main, main tier 3.0 (HAL_HEVC_MAIN_TIER_LEVEL_3) */
		{ "profile/level", 0x1005u, 2, { 1, hevc ? 0x10000008u : 0x100u } },
		{ "SPS/PPS with each IDR", 0x2006008u, 1, { 1 } },
		{ "HRD buffer, ms", 0x200600du, 1, { small ? 500 : 1000 } },
		{ "low latency", 0x2005022u, 1, { 1 } },
		{ "work route", 0x1017u, 1, { small ? 1 : 2 } },
		{ "work mode", 0x1015u, 1, { 1 } },
		{ "video core", 0x2002u, 1, { 1 } },
	};

	for (unsigned i = 0; i < VENUS_ENC_PROPS; i++) out[i] = list[i];
}

/* hfi_cmd_session_empty_buffer_uncompressed_plane0_packet (vidc_hfi.h:427): unlike the decoder's ETB it has a view_id */
static inline void
venus_enc_etb(uint32_t p[16], uint32_t session, uint32_t ts, uint32_t flags, uint32_t size, uint32_t iova)
{
	const uint32_t v[16] = { 64, 0x211004u, session, 0, 0, ts, flags, 0, 0, size, size, 0, iova, iova, 0, 0 };

	for (unsigned i = 0; i < 16; i++) p[i] = v[i];
}

/* hfi_cmd_session_fill_buffer_packet (vidc_hfi.h:464) */
static inline void
venus_enc_ftb_packet(uint32_t p[11], uint32_t session, uint32_t size, uint32_t iova)
{
	const uint32_t v[11] = { 44, 0x211005u, session, 0, 0, size, 0, iova, iova, 0, 0 };

	for (unsigned i = 0; i < 11; i++) p[i] = v[i];
}

/* hfi_msg_session_fill_buffer_done_compressed_packet (vidc_hfi.h:617) */
struct venus_enc_fbd {
	uint32_t error, flags, offset, filled, picture, iova;
};

static inline int
venus_enc_fbd_parse(const uint32_t *w, unsigned n, struct venus_enc_fbd *f)
{
	if (n < 18 || w[1] != 0x221008u) return 0;
	*f = (struct venus_enc_fbd){ w[5], w[6], w[10], w[12], w[15], w[16] };
	return 1;
}

#endif
