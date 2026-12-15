/*
 * The capability probe's pure parts (HakiosMetalCA.m: metal_caps_log=, metal_caps_deny=, metal_caps_set=), kept in a header with no
 * Apple types so that the host tests run them (tests/caps_test.cpp).
 *
 *   deny list   "IMAGE:fam,fam;IMAGE:fam": a caller whose image basename contains IMAGE is told NO for those numeric
 *               MTLGPUFamily values. Up to HM_CAPS_DENY_IMAGES images of HM_CAPS_DENY_FAMILIES families; the rest is dropped.
 *   set table   "SELECTOR=VALUE,SELECTOR=VALUE" (metal_caps_set=): the answer of any selector of HM_CAPS_SELECTORS, and
 *               their defaults (Adreno's NO or Apple's own answer).
 *   seen set    each distinct (image, selector, argument, answer) once: a 64-bit hash of the line is kept, at most
 *               HM_CAPS_SEEN_MAX of them, so a process cannot fill the log however much it asks.
 */
#ifndef HM_CAPS_H
#define HM_CAPS_H

#include <stdint.h>
#include <stdio.h>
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

/*
 * The families denied when the boot line says nothing: CoreAnimation is told NO for Apple4 (1004), the family that gates
 * its compute backdrop blur. That path's imageblocks have no tile memory to live in on Adreno (compute cannot reach GMEM),
 * so they are threadgroup memory instead: no faster than CoreAnimation's fragment blur (ui_bench, 2026-12-15: 1% low 11.4
 * with them, 19.5 without, GPU time 28.0 s against 20.5 s), and its glass (the lock clock, the lock buttons) came out wrong.
 */
#define HM_CAPS_DENY_DEFAULT "QuartzCore:1004"

/* the deny spec for the boot-arg's VALUE ("" when absent): the default, then VALUE; a VALUE starting with '-' drops the
 * default and keeps the rest ("-" alone denies nothing). OUT holds SIZE bytes. */
static inline void
hm_caps_deny_spec(const char *value, char *out, size_t size)
{
	if (size == 0) return;
	if (value[0] == '-') snprintf(out, size, "%s", value + 1);
	else if (value[0] == '\0') snprintf(out, size, "%s", HM_CAPS_DENY_DEFAULT);
	else snprintf(out, size, "%s;%s", HM_CAPS_DENY_DEFAULT, value);
}

/* whether any entry denies FAMILY: a caller asking about another family needs no image lookup */
static inline int
hm_caps_family_listed(const struct hm_caps_deny *deny, unsigned long family)
{
	for (unsigned i = 0; i < deny->images; i++) {
		for (unsigned j = 0; j < deny->entry[i].families; j++) {
			if (deny->entry[i].family[j] == family) return 1;
		}
	}
	return 0;
}

/*
 * The wrapped selectors without an argument, in one list: X(selector, default). The default is what the device answers
 * when metal_caps_set= does not name the selector: a number, or HM_CAPS_BASE for "what Apple's _MTLDevice answers". The
 * principle is YES only for a path that suits Adreno 618; the rest is NO.
 *
 *   tile shaders, raster order groups, lossy compression: this driver has no tile-shader GMEM work, no ROG, and UBWC is
 *   lossless. Memoryless targets: YES (what Apple's base answered before this table): CoreAnimation's main-pass
 *   intermediates (RGBA16Float, R32Float) are then memoryless, and the driver neither loads nor stores them (no DRAM
 *   traffic for the attachment; QuartzCore new_metal_context drops the memoryless request when this is NO).
 *   iosurfaceReadOnlyTextureAlignmentBytes: QuartzCore raises its IOSurface row alignment to it (_CADeviceSetMinimumAlignment);
 *   Apple's answer by default, 64 to A/B (the driver copies an IOSurface whose rows are not 64-byte multiples). Extended XR10 moves CoreAnimation from format 550 to 552 (8 B/px).
 *   Argument buffers: tier 1 at most (0; tier 2 is not served, gpuResourceID is 0). Function pointers from render: YES since
 *   2026-12-15 (runs 191117, 195024: RenderBox builds and binds its visible function tables, fps alike). Ray tracing, function pointers and
 *   dynamic libraries: NO. supports32BitFloatFiltering: NO until measured on the phone; the TP filters R32Float, RG32Float
 *   and RGBA32Float linearly (texture.hpp: formatLinearFilterable) and the samplers already say so, so YES is a switch. supportsCorrectTextureUsageBits: no Apple method exists; the device
 *   gains it only when metal_caps_set names it (default 0 = not added). Most NOs here were already NO through Apple's nil
 *   _featureQueries; only tile shaders, ROG, lossy and XR10 change behaviour.
 */
#define HM_CAPS_BASE (-1L)
#define HM_CAPS_SELECTORS(X)						\
	X(readWriteTextureSupport, HM_CAPS_BASE)			\
	X(argumentBuffersSupport, 0)					\
	X(supportsRaytracing, 0)					\
	X(supportsRaytracingFromRender, 0)				\
	X(supportsFunctionPointers, 0)					\
	X(supportsFunctionPointersFromRender, 1)			\
	X(supportsDynamicLibraries, 0)					\
	X(supports32BitFloatFiltering, 0)				\
	X(supportsBCTextureCompression, HM_CAPS_BASE)			\
	X(supportsPullModelInterpolation, HM_CAPS_BASE)			\
	X(supportsShaderBarycentricCoordinates, HM_CAPS_BASE)		\
	X(supportsTileShaders, 0)					\
	X(supportsRasterOrderGroups, 0)					\
	X(areRasterOrderGroupsSupported, 0)				\
	X(supportsMemorylessRenderTargets, 1)				\
	X(supportsLossyCompression, 0)					\
	X(supportsExtendedXR10Formats, 0)				\
	X(supportsCorrectTextureUsageBits, 0)			\
	X(iosurfaceReadOnlyTextureAlignmentBytes, HM_CAPS_BASE)

enum hm_caps_selector {
#define X(name, value) hm_caps_sel_##name,
	HM_CAPS_SELECTORS(X)
#undef X
	HM_CAPS_SELECTOR_COUNT
};

static const struct {
	const char *name;
	long value;
} hm_caps_selector_table[HM_CAPS_SELECTOR_COUNT] = {
#define X(name, value) { #name, value },
	HM_CAPS_SELECTORS(X)
#undef X
};

/*
 * metal_caps_set=SELECTOR=VALUE,SELECTOR=VALUE: the answer of each selector of the table above, whatever the default is.
 * VALUE is decimal digits; SELECTOR is matched whole and exactly; a piece that is malformed, names another selector or
 * repeats one is skipped (the first wins). Stops at a space (the next boot-arg). `value[i]` is the effective answer of
 * selector i: HM_CAPS_BASE (Apple's) or a number; `set` says whether metal_caps_set= named it.
 */
struct hm_caps_values {
	long value[HM_CAPS_SELECTOR_COUNT];
	unsigned char set[HM_CAPS_SELECTOR_COUNT];
};

static inline void
hm_caps_set_parse(struct hm_caps_values *out, const char *spec)
{
	for (unsigned i = 0; i < HM_CAPS_SELECTOR_COUNT; i++) {
		out->value[i] = hm_caps_selector_table[i].value;
		out->set[i] = 0;
	}
	while (*spec != '\0' && *spec != ' ') {
		const char *end = spec;
		const char *eq = NULL;

		while (*end != '\0' && *end != ' ' && *end != ',') {
			if (*end == '=' && eq == NULL) eq = end;
			end++;
		}
		if (eq != NULL && eq > spec && eq + 1 < end) {
			unsigned long v = 0;
			const char *p = eq + 1;

			while (p < end && *p >= '0' && *p <= '9') {
				v = v * 10 + (unsigned long)(*p++ - '0');
				if (v > 0xffffffUL) v = 0xffffffUL;
			}
			if (p == end) {
				for (unsigned i = 0; i < HM_CAPS_SELECTOR_COUNT; i++) {
					const char *name = hm_caps_selector_table[i].name;

					if (strlen(name) == (size_t)(eq - spec) && memcmp(name, spec, (size_t)(eq - spec)) == 0) {
						if (!out->set[i]) {
							out->value[i] = (long)v;
							out->set[i] = 1;
						}
						break;
					}
				}
			}
		}
		spec = *end == ',' ? end + 1 : end;
	}
}

/* the answer for selector I: VALUE unless it is HM_CAPS_BASE, then BASE (what Apple's class said) */
static inline long
hm_caps_pick(const struct hm_caps_values *values, unsigned i, long base)
{
	return values->value[i] == HM_CAPS_BASE ? base : values->value[i];
}

/* "name=value name=value ...": the effective answers, for the one line at the first queue ("base" for Apple's) */
static inline void
hm_caps_values_line(const struct hm_caps_values *values, char *out, size_t size)
{
	size_t n = 0;

	if (size == 0) return;
	out[0] = '\0';
	for (unsigned i = 0; i < HM_CAPS_SELECTOR_COUNT && n < size; i++) {
		int w;

		if (values->value[i] == HM_CAPS_BASE) w = snprintf(out + n, size - n, "%s%s=base", n ? " " : "", hm_caps_selector_table[i].name);
		else w = snprintf(out + n, size - n, "%s%s=%ld", n ? " " : "", hm_caps_selector_table[i].name, values->value[i]);
		if (w < 0) break;
		n += (size_t)w;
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

/* MPSDevice::GetMPSDevice (MPSCore, iOS 27 0x24e2b446c..0x24e2b448c): its Apple6 branch is taken only for [device name]
 * equal to "Apple A13 GPU"; any other name returns NULL there (0x24e2b4620) without trying 1005 -> MPSKernel.mm:60.
 * 1007, 1005, 1004, 1002 have default variants: 1006 is the only family with a NULL path. */
#define HM_CAPS_MPS_IMAGE "MPSCore"
#define HM_CAPS_MPS_APPLE6_NAME "Apple A13 GPU"

/* what a caller in IMAGE is told for FAMILY: the base answer unless denied */
static inline int
hm_caps_family_for(const struct hm_caps_deny *deny, const char *image, unsigned long family, int base)
{
	return base && !hm_caps_denied(deny, image, family);
}

/* the device name MPSCore must see, or NULL for the device's own */
static inline const char *
hm_caps_device_name_for(const char *image, int apple6, int apple7)
{
	if (image == NULL || strcmp(image, HM_CAPS_MPS_IMAGE) != 0) return NULL;	/* exact basename, not substring */
	return apple6 && !apple7 ? HM_CAPS_MPS_APPLE6_NAME : NULL;
}

/* whether -name has to look up its caller at all, from the profile's own 1006/1007: not below Apple6, and not at Apple7
 * unless a deny can take 1007 away from a caller (MPSCore:1007 at an Apple7 profile leaves it 1006 YES, 1007 NO) */
static inline int
hm_caps_name_needs_image(const struct hm_caps_deny *deny, int base6, int base7)
{
	return base6 && (!base7 || hm_caps_family_listed(deny, 1007));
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
