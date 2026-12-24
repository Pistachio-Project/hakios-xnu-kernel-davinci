/*
 * Whether an HEVC format is what our Venus decoder takes: Main profile, 8-bit, 4:2:0 (-> NV12), not a still picture. Pure:
 * video_decoder.c and its host test (workbench/hevc_format_test.c). NULL: taken; else why not.
 */
#include <stddef.h>
#include <stdint.h>

/* general_profile_space|tier|profile_idc (the byte after the configuration version, or the SPS's 4th byte) and the first
 * byte of the compatibility flags. Main Still Picture (profile 3: HEIC stills, Apple's are this) stays on software. */
static inline const char *
hevc_profile_refused(uint8_t profile, uint8_t compat)
{
	if (profile >> 6) {
		return "a profile space";
	}
	if ((profile & 0x1f) == 3) {
		return "a still picture (Main Still Picture)";
	}
	if ((profile & 0x1f) != 1 && !(compat & 0x40)) {     /* general_profile_idc 1, or compatibility flag 1 set */
		return "not the Main profile";
	}
	return NULL;
}

/* an hvcC record (ISO/IEC 14496-15 8.3.3.1.2): profile, chroma_format_idc, bit depths. Every byte read is below 22 */
static inline const char *
hevc_hvcc_refused(const uint8_t *c, size_t len)
{
	const char *why;

	if (len < 22) {
		return "an hvcC too short to read";
	}
	if ((why = hevc_profile_refused(c[1], c[2])) != NULL) {
		return why;
	}
	if ((c[16] & 3) != 1) {
		return "not 4:2:0";
	}
	if ((c[17] & 7) != 0 || (c[18] & 7) != 0) {
		return "more than 8 bits (Main 10)";
	}
	return NULL;
}

/* without one, an SPS NAL unit: two bytes of NAL header, vps_id and sub-layer count, profile_space/tier/profile_idc,
 * then the 32 compatibility flags (the profile only: a Main stream has 8 bits) */
static inline const char *
hevc_sps_refused(const uint8_t *sps, size_t len)
{
	if (len < 8 || ((sps[0] >> 1) & 0x3f) != 33) {
		return "no hvcC and no SPS to read the profile from";
	}
	return hevc_profile_refused(sps[3], sps[4]);
}
