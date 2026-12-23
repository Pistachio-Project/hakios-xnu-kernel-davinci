/* The encoder's stream as Venus writes it (Annex B) taken apart into NAL units. Pure: video_encoder.c, workbench/annexb_test.c. */
#ifndef HAKIOS_ANNEXB_H
#define HAKIOS_ANNEXB_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the next NAL unit from *at on: its start and *len, without start code and trailing zeros; NULL: none left */
static inline const uint8_t *
annexb_next(const uint8_t *p, size_t size, size_t *at, size_t *len)
{
	for (size_t i = *at; i + 3 <= size; i++) {
		size_t from = i + 3, to = from;

		if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) {
			continue;
		}
		while (to < size && !(to + 3 <= size && p[to] == 0 && p[to + 1] == 0 && p[to + 2] <= 1)) {
			to++;
		}
		*at = to;
		while (to > from && p[to - 1] == 0) {   /* (a unit never ends in a zero byte) */
			to--;
		}
		if (to > from) {
			*len = to - from;
			return p + from;
		}
		i = *at - 1;    /* (an empty unit) */
	}
	*at = size;
	return NULL;
}

enum nal_kind { NAL_SLICE, NAL_KEY, NAL_PARAMS, NAL_DROP };

/* a slice, one of a key frame, a parameter set, or what a sample has none of (H.264's access unit delimiters, HEVC's) */
static inline enum nal_kind
nal_kind(const uint8_t *nal, bool hevc)
{
	int t = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;

	if (hevc) {
		return t >= 32 && t <= 34 ? NAL_PARAMS : t == 35 ? NAL_DROP : t >= 16 && t <= 21 ? NAL_KEY : NAL_SLICE;
	}
	return t == 7 || t == 8 ? NAL_PARAMS : t == 9 ? NAL_DROP : t == 5 ? NAL_KEY : NAL_SLICE;
}
#endif
