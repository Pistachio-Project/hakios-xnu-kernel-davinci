/*
 * The digest of one plane of a RenderBox glyph-chain pass (boot-arg metal_glyphdump=N): what the lock-screen clock's passes
 * left in a colour attachment or in the stencil plane, small enough for a console, laid out so that a VERTICAL STREAK shows.
 *
 * For one plane (rows of PITCH bytes, WIDTH x HEIGHT texels of BPP bytes, one channel of it, or the stencil byte) it says:
 *   - the header: format, size, pitch, the area drawn (the box of texels that differ from texel (0, 0), the cleared value) and
 *     the range of the channel (the quantiser's scale);
 *   - a grid of GDUMP_COLS x GDUMP_ROWS texels sampled at the centres of that area's cells, each as one character of
 *     0-9a-z (the channel's range cut in 36; a stencil byte is its own value, to 35), '?' a NaN, '!' an infinity;
 *   - the first GDUMP_STREAK_COLS columns' minimum and maximum over ALL rows, two characters a column (min then max, same
 *     scale), GDUMP_STREAK_LINE columns a line: a streak is a column whose pair differs from both neighbours';
 *   - the count of columns whose value does not change over all rows ("const columns"), over the whole width and inside the
 *     drawn area. Smooth glyph edges have few; a streak is one.
 * Only the texels inside WIDTH x HEIGHT are read: the padding of a row (its pitch is longer) is never touched.
 *
 * Plain C, no Objective-C: the plug-in includes it, and the host's tests (tests/glyph_dump_test.cpp) do too. Lines are
 * "gdump: ..." handed to a callback, each under 256 bytes. Not reentrant (the column statistics are static): one caller at a time.
 */
#ifndef GLYPH_DUMP_H
#define GLYPH_DUMP_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GDUMP_COLS 48            /* the grid's columns */
#define GDUMP_ROWS 12            /* ...and rows */
#define GDUMP_STREAK_COLS 200    /* columns of min/max over all rows */
#define GDUMP_STREAK_LINE 100    /* ...per line */
#define GDUMP_MAX_WIDTH 4096     /* wider planes are cut here */

struct gdump_plane {
	const uint8_t *base;   /* row 0, column 0 */
	uint64_t pitch;        /* bytes from a row to the next */
	unsigned width, height;
	unsigned bpp;          /* bytes a texel */
	unsigned format;       /* MTLPixelFormat, as the texture says it (550 and the XR10 pair: stored as RGBA16F or narrower, see bpp) */
	unsigned channel;      /* 0 red, 1 green, 2 blue, 3 alpha */
	int integer;           /* a stencil or integer plane: the byte's value, not a float */
};

typedef void (*gdump_emit)(void *context, const char *line);

/* the channel of a format that matters to the chain: R16F distance 0, RG32F coverage G 1, alpha of the colour formats 3 */
static inline unsigned
gdump_default_channel(unsigned format)
{
	switch (format) {
	case 25: case 10: case 13: case 55: case 261: return 0;          /* R16F, R8Unorm, R8Uint, R32F, S8 */
	case 105: case 65: case 30: return 1;                            /* RG32F (coverage .g), RG16F, RG8 */
	default: return 3;                                               /* RGBA16F, 550, RGBA8, BGRA8 ...: alpha */
	}
}

static inline float
gdump_half(uint16_t h)
{
	const unsigned s = h >> 15, e = (h >> 10) & 31, m = h & 1023;
	float v;

	if (e == 0) v = ldexpf((float)m, -24);
	else if (e == 31) v = m ? NAN : INFINITY;
	else v = ldexpf((float)(m | 1024), (int)e - 25);
	return s ? -v : v;
}

/* the channel of texel (X, Y) of P as a number (a texel of a format this does not know: the byte of that channel) */
static inline float
gdump_texel(const struct gdump_plane *p, unsigned x, unsigned y)
{
	const uint8_t *t = p->base + (uint64_t)y * p->pitch + (uint64_t)x * p->bpp;
	const unsigned c = p->channel;

	if (p->integer || p->bpp == 1) return (float)t[0];
	if (p->format == 25 || p->format == 65 || p->format == 115 || ((p->format == 550 || p->format == 552 || p->format == 554) && p->bpp == 8)) {
		const unsigned comps = p->bpp / 2;   /* half floats: R16F, RG16F, RGBA16F and the XR10 rows stored as it */
		uint16_t h;

		if (c >= comps) return c == 3 ? 1.0f : 0.0f;
		memcpy(&h, t + 2 * c, 2);
		return gdump_half(h);
	}
	if (p->format == 55 || p->format == 105 || p->format == 125) {   /* R32F, RG32F, RGBA32F */
		const unsigned comps = p->bpp / 4;
		float f;

		if (c >= comps) return c == 3 ? 1.0f : 0.0f;
		memcpy(&f, t + 4 * c, 4);
		return f;
	}
	if (p->bpp == 4) {
		if (p->format == 90 || p->format == 94 || p->format == 552 || p->format == 554) {   /* 10 10 10 2: red in the low bits, but 94 (BGR10A2) has blue there */
			uint32_t w;

			memcpy(&w, t, 4);
			return c == 3 ? (float)(w >> 30) / 3.0f : (float)((w >> (10 * (p->format == 94 ? 2 - c : c))) & 1023) / 1023.0f;
		}
		if (p->format == 80 || p->format == 81) return (float)t[c == 0 ? 2 : c == 2 ? 0 : c] / 255.0f;   /* BGRA8 */
		return (float)t[c] / 255.0f;                                                                     /* RGBA8 (550 under xr10=1 too) */
	}
	return (float)t[c < p->bpp ? c : 0];
}

static inline char
gdump_glyph(float v, float lo, float hi, int integer)
{
	static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
	int q;

	if (isnan(v)) return '?';
	if (isinf(v)) return '!';
	if (integer) {
		q = v < 0 ? 0 : v > 35 ? 35 : (int)v;
	} else if (hi > lo) {
		q = (int)((v - lo) / (hi - lo) * 35.999f);
	} else {
		q = 0;
	}
	return digits[q < 0 ? 0 : q > 35 ? 35 : q];
}

/* the digest of P, each line to EMIT; TAG says which pass and attachment ("cb1 p2 c1") and follows "gdump: " on every line.
 * 1 + GDUMP_ROWS + 2 + 1 lines for a plane of 200 columns or more */
static inline void
gdump_digest(const struct gdump_plane *p, const char *tag, gdump_emit emit, void *context)
{
	static float cmin[GDUMP_MAX_WIDTH], cmax[GDUMP_MAX_WIDTH];
	static unsigned char cnan[GDUMP_MAX_WIDTH];
	char line[256];
	const unsigned w = p->width < GDUMP_MAX_WIDTH ? p->width : GDUMP_MAX_WIDTH, h = p->height;
	unsigned x, y, ax0 = w, ay0 = h, ax1 = 0, ay1 = 0, constAll = 0, constArea = 0;
	float lo = INFINITY, hi = -INFINITY, bg;

	if (w == 0 || h == 0 || p->base == NULL) {
		snprintf(line, sizeof(line), "gdump: %s empty plane %ux%u", tag, p->width, p->height);
		emit(context, line);
		return;
	}
	bg = gdump_texel(p, 0, 0);
	for (x = 0; x < w; x++) {
		cmin[x] = INFINITY, cmax[x] = -INFINITY, cnan[x] = 0;
	}
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			const float v = gdump_texel(p, x, y);

			if (isnan(v)) {
				cnan[x] = 1;
				continue;
			}
			if (v < cmin[x]) cmin[x] = v;
			if (v > cmax[x]) cmax[x] = v;
			if (v != bg) {
				if (x < ax0) ax0 = x;
				if (x > ax1) ax1 = x;
				if (y < ay0) ay0 = y;
				if (y > ay1) ay1 = y;
			}
		}
	}
	for (x = 0; x < w; x++) {
		if (cmin[x] < lo) lo = cmin[x];
		if (cmax[x] > hi) hi = cmax[x];
	}
	if (ax0 > ax1 || ay0 > ay1) {   /* nothing differs from the corner: the whole plane is "the area" */
		ax0 = 0, ax1 = w - 1, ay0 = 0, ay1 = h - 1;
	}
	if (lo > hi) lo = hi = 0;
	for (x = 0; x < w; x++) {
		const int constant = !cnan[x] && cmin[x] == cmax[x];

		constAll += constant;
		constArea += constant && x >= ax0 && x <= ax1;
	}
	snprintf(line, sizeof(line), "gdump: %s f%u %ux%u pitch %llu bpp %u ch %u area x%u-%u y%u-%u range %g..%g", tag, p->format, p->width, p->height,
		 (unsigned long long)p->pitch, p->bpp, p->channel, ax0, ax1, ay0, ay1, (double)lo, (double)hi);
	emit(context, line);
	{
		const unsigned aw = ax1 - ax0 + 1, ah = ay1 - ay0 + 1;

		for (unsigned r = 0; r < GDUMP_ROWS; r++) {
			char cells[GDUMP_COLS + 1];
			const unsigned sy = ay0 + (unsigned)(((2ull * r + 1) * ah) / (2ull * GDUMP_ROWS));

			for (unsigned c = 0; c < GDUMP_COLS; c++) {
				const unsigned sx = ax0 + (unsigned)(((2ull * c + 1) * aw) / (2ull * GDUMP_COLS));

				cells[c] = gdump_glyph(gdump_texel(p, sx, sy), lo, hi, p->integer);
			}
			cells[GDUMP_COLS] = '\0';
			snprintf(line, sizeof(line), "gdump: %s g%02u y%u: %s", tag, r, sy, cells);
			emit(context, line);
		}
	}
	{
		const unsigned n = w < GDUMP_STREAK_COLS ? w : GDUMP_STREAK_COLS;

		for (unsigned from = 0; from < n; from += GDUMP_STREAK_LINE) {
			char pairs[2 * GDUMP_STREAK_LINE + 1];
			const unsigned to = from + GDUMP_STREAK_LINE < n ? from + GDUMP_STREAK_LINE : n;
			unsigned k = 0;

			for (x = from; x < to; x++) {
				pairs[k++] = cnan[x] ? '?' : gdump_glyph(cmin[x], lo, hi, p->integer);
				pairs[k++] = cnan[x] ? '?' : gdump_glyph(cmax[x], lo, hi, p->integer);
			}
			pairs[k] = '\0';
			snprintf(line, sizeof(line), "gdump: %s cols %u-%u min/max: %s", tag, from, to - 1, pairs);
			emit(context, line);
		}
	}
	snprintf(line, sizeof(line), "gdump: %s const columns %u of %u, %u of %u in the area", tag, constAll, w, constArea, ax1 - ax0 + 1);
	emit(context, line);
}

#endif
