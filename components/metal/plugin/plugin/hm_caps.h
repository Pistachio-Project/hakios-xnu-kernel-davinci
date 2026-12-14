/*
 * The capability probe's two pure parts (HakiosMetalCA.m: metal_caps_log=, metal_caps_deny=), kept in a header with no
 * Apple types so that the host tests run them (tests/caps_test.cpp).
 *
 *   deny list   "IMAGE:fam,fam;IMAGE:fam": a caller whose image basename contains IMAGE is told NO for those numeric
 *               MTLGPUFamily values. Up to HM_CAPS_DENY_IMAGES images of HM_CAPS_DENY_FAMILIES families; the rest is dropped.
 *   seen set    each distinct (image, selector, argument, answer) once: a 64-bit hash of the line is kept, at most
 *               HM_CAPS_SEEN_MAX of them, so a process cannot fill the log however much it asks.
 */
#ifndef HM_CAPS_H
#define HM_CAPS_H

#include <stdint.h>
#include <string.h>

#define HM_CAPS_DENY_IMAGES 8
#define HM_CAPS_DENY_FAMILIES 16
#define HM_CAPS_SEEN_MAX 300

struct hm_caps_deny {
	unsigned images;
	struct {
		char image[48];
		unsigned families;
		unsigned family[HM_CAPS_DENY_FAMILIES];
	} entry[HM_CAPS_DENY_IMAGES];
};

struct hm_caps_seen {
	unsigned count;
	uint64_t hash[HM_CAPS_SEEN_MAX];
};

/* SPEC up to a space or its end; a malformed piece (no ':', empty image, no number) is skipped, not fatal */
static inline void
hm_caps_deny_parse(struct hm_caps_deny *deny, const char *spec)
{
	memset(deny, 0, sizeof(*deny));
	while (*spec != '\0' && *spec != ' ') {
		const char *end = spec;
		const char *colon = NULL;

		while (*end != '\0' && *end != ' ' && *end != ';') {
			if (*end == ':' && colon == NULL) colon = end;
			end++;
		}
		if (colon != NULL && colon > spec && deny->images < HM_CAPS_DENY_IMAGES) {
			size_t n = (size_t)(colon - spec);
			unsigned k = deny->images;
			const char *p = colon + 1;

			if (n >= sizeof(deny->entry[k].image)) n = sizeof(deny->entry[k].image) - 1;
			memcpy(deny->entry[k].image, spec, n);
			deny->entry[k].image[n] = '\0';
			while (p < end) {
				unsigned long v = 0;
				int digits = 0;

				while (p < end && *p >= '0' && *p <= '9') {
					v = v * 10 + (unsigned long)(*p++ - '0');
					if (v > 0xffffffUL) v = 0xffffffUL;
					digits++;
				}
				if (digits != 0 && deny->entry[k].families < HM_CAPS_DENY_FAMILIES) {
					deny->entry[k].family[deny->entry[k].families++] = (unsigned)v;
				}
				while (p < end && *p != ',') p++;
				if (p < end) p++;
			}
			if (deny->entry[k].families != 0) deny->images++;
		}
		spec = *end == ';' ? end + 1 : end;
	}
}

/* whether a caller in IMAGE is told NO for FAMILY (IMAGE contains an entry's name) */
static inline int
hm_caps_denied(const struct hm_caps_deny *deny, const char *image, unsigned long family)
{
	for (unsigned i = 0; i < deny->images; i++) {
		if (strstr(image, deny->entry[i].image) == NULL) continue;
		for (unsigned j = 0; j < deny->entry[i].families; j++) {
			if (deny->entry[i].family[j] == family) return 1;
		}
	}
	return 0;
}

static inline uint64_t
hm_caps_hash(const char *text)
{
	uint64_t h = 1469598103934665603ULL;

	for (; *text != '\0'; text++) h = (h ^ (uint8_t)*text) * 1099511628211ULL;
	return h;
}

/* 1 when LINE is new and there was room for it; 0 when seen before or the set is full */
static inline int
hm_caps_seen_add(struct hm_caps_seen *seen, const char *line)
{
	uint64_t h = hm_caps_hash(line);

	for (unsigned i = 0; i < seen->count; i++) {
		if (seen->hash[i] == h) return 0;
	}
	if (seen->count >= HM_CAPS_SEEN_MAX) return 0;
	seen->hash[seen->count++] = h;
	return 1;
}

#endif
