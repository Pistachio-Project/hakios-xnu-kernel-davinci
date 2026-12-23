/*
 * Pure HFI (4xx) packet builders for the encoder. Layouts and ids are Qualcomm's msm_vidc for this SoC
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

/* what a session is started with. profile: HFI_H264_PROFILE_ BASELINE 1, MAIN 2, HIGH 4; HEVC only MAIN, 1. gop: frames from one IDR to the next */
struct venus_enc_cfg {
	uint32_t w, h, fps, bitrate, gop, profile;
	int hevc;
};
/* 1080x2340, the panel, is the most: nothing larger was tried on the phone (4096x2176 is what the core is said to do) */
#define VENUS_ENC_MBS_MAX 10000u
#define VENUS_ENC_FPS_MAX 120u
#define VENUS_ENC_BITRATE_MIN 64000u
#define VENUS_ENC_BITRATE_MAX 60000000u

static inline uint32_t
venus_enc_mbs(uint32_t w, uint32_t h)
{
	return ((w + 15) / 16) * ((h + 15) / 16);
}

/* a config the core is started with: anything else is refused (the client then takes the software encoder) */
static inline int
venus_enc_cfg_ok(const struct venus_enc_cfg *c)
{
	return c->w >= 128 && c->h >= 128 && c->w <= 4096 && c->h <= 4096 && ((c->w | c->h) & 1) == 0 &&
	    venus_enc_mbs(c->w, c->h) <= VENUS_ENC_MBS_MAX && c->fps >= 1 && c->fps <= VENUS_ENC_FPS_MAX &&
	    c->bitrate >= VENUS_ENC_BITRATE_MIN && c->bitrate <= VENUS_ENC_BITRATE_MAX && c->gop >= 1 && c->gop <= 0x10000 &&
	    (c->profile == 1 || (!c->hevc && (c->profile == 2 || c->profile == 4)));
}

/*
 * The lowest level from 3 up whose limits (H.264 table A-1; HEVC tables A.8, A.9, main tier) hold the picture, its rate and
 * the bitrate, as the HFI's bit; the highest listed when none does.
 */
static inline uint32_t
venus_enc_level(const struct venus_enc_cfg *c)
{
	static const struct { uint32_t bit, mbps, mbs, kbps; } avc[] = {
		{ 0x100, 40500, 1620, 10000 }, { 0x200, 108000, 3600, 14000 }, { 0x400, 216000, 5120, 20000 },
		{ 0x800, 245760, 8192, 20000 }, { 0x1000, 245760, 8192, 50000 }, { 0x2000, 522240, 8704, 50000 },
		{ 0x4000, 589824, 22080, 135000 }, { 0x8000, 983040, 36864, 240000 },
	}, hvc[] = {        /* (luma samples / 256) */
		{ 0x8, 64800, 2160, 6000 }, { 0x10, 129600, 3840, 10000 }, { 0x20, 261120, 8704, 12000 },
		{ 0x40, 522240, 8704, 20000 }, { 0x80, 1044480, 34816, 25000 }, { 0x100, 2088960, 34816, 40000 },
		{ 0x200, 4177920, 34816, 60000 },
	};
	const uint32_t mbs = venus_enc_mbs(c->w, c->h), n = c->hevc ? 7 : 8;
	uint32_t i;

	for (i = 0; i < n - 1; i++) {
		if (mbs <= (c->hevc ? hvc[i].mbs : avc[i].mbs) && mbs * c->fps <= (c->hevc ? hvc[i].mbps : avc[i].mbps) &&
		    c->bitrate <= 1000 * (c->hevc ? hvc[i].kbps : avc[i].kbps)) {
			break;
		}
	}
	return c->hevc ? hvc[i].bit | 0x10000000u /* main tier */ : avc[i].bit;
}

static inline void
venus_enc_props(struct venus_enc_prop out[VENUS_ENC_PROPS], const struct venus_enc_cfg *c)
{
	const uint32_t w = c->w, h = c->h;
	const struct venus_enc_prop list[VENUS_ENC_PROPS] = {
		{ "output frame size", 0x1001u, 3, { 2, w, h } },
		{ "input frame size", 0x1001u, 3, { 1, w, h } },
		{ "input format NV12", 0x1003u, 2, { 1, 2 } },
		{ "frame rate", 0x2001u, 2, { 2, c->fps << 16 } },
		{ "intra period", 0x2006003u, 2, { c->gop - 1, 0 } },   /* {pframes, bframes} */
		{ "IDR period", 0x2006002u, 1, { 1 } },
		{ "rate control CBR CFR", 0x2005004u, 1, { 0x1000005u } },
		{ "bitrate", 0x2006001u, 2, { c->bitrate, 0xffu } },    /* layer: MSM_VIDC_ALL_LAYER_ID */
		{ "profile/level", 0x1005u, 2, { c->profile, venus_enc_level(c) } },
		{ "SPS/PPS with each IDR", 0x2006008u, 1, { 1 } },
		/* 500 at every size: with msm_vidc's 1000 above 720p30 the first picture is never answered (logs/135604, 142736) */
		{ "HRD buffer, ms", 0x200600du, 1, { 500 } },
		{ "low latency", 0x2005022u, 1, { 1 } },
		/* shortcut: one pipe (1080p in 15 ms); msm_vidc takes 2 above 720p30: try it when 1080p60 is too slow */
		{ "work route", 0x1017u, 1, { 1 } },
		{ "work mode", 0x1015u, 1, { 1 } },
		{ "video core", 0x2002u, 1, { 1 } },
	};

	for (unsigned i = 0; i < VENUS_ENC_PROPS; i++) out[i] = list[i];
}

/* hfi_cmd_session_empty_buffer_uncompressed_plane0_packet (vidc_hfi.h:427): unlike the decoder's ETB it has a view_id */
static inline void
venus_enc_etb(uint32_t p[16], uint32_t session, uint64_t ts, uint32_t flags, uint32_t size, uint32_t iova)
{
	const uint32_t v[16] = { 64, 0x211004u, session, 0, (uint32_t)(ts >> 32), (uint32_t)ts, flags, 0, 0, size, size, 0, iova, iova, 0, 0 };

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
