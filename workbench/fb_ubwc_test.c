/*
 * fb_ubwc_test: the compressed screen's arithmetic (drivers/iokit/fb_ubwc.h, boot-arg fb_ubwc=1). The layout is checked against numbers
 * computed by mainline's mdp_format_ubwc_plane_sizes (sv-work/ubwc/mainline_ubwc_harness.c); the register writes are checked against
 * a fake register file, and the saved registers are put back after a compressed frame, every one of them.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "fb_ubwc.h"

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* a fake vig0 window of 0x200 bytes, word by word */
#define FAKE_WORDS 0x80u
static uint32_t regs[FAKE_WORDS];

static void
put(uint32_t off, uint32_t value)
{
	regs[off / 4] = value;
}

static uint32_t lcg_state = 4242;
static uint32_t
rnd(uint32_t n)
{
	lcg_state = lcg_state * 1664525u + 1013904223u;
	return (lcg_state >> 8) % n;
}

static bool
written_ok(uint32_t off)
{
	static const uint32_t ok[] = { 0x14, 0x18, 0x1c, 0x24, 0x28, 0x30, 0x34, 0x38, 0x44, 0x48 };

	for (unsigned i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		if (ok[i] == off) {
			return true;
		}
	}
	return false;
}

int
main(void)
{
	struct fb_ubwc_layout l;
	struct fb_ubwc_write w[FB_UBWC_WRITES];
	uint32_t before[FAKE_WORDS], firmware[FAKE_WORDS];
	uint32_t saved[FB_UBWC_SAVED];
	unsigned n;

	/* the layout: the harness's numbers, 828 x 1792 (the 828 panel's screen) and 1080 x 2340 (the Mi 9T) */
	CHECK(fb_ubwc_layout(828, 1792, &l), "828x1792 is a layout");
	CHECK(l.pitch == 3328 && l.rows == 1792 && l.flag_offset == 5963776 && l.flag_pitch == 64 && l.flag_size == 28672 &&
	    l.total == 5992448, "828x1792: pitch %u rows %u flag at %u pitch %u size %u total %u (want 3328 1792 5963776 64 28672 5992448)",
	    l.pitch, l.rows, l.flag_offset, l.flag_pitch, l.flag_size, l.total);
	CHECK(fb_ubwc_layout(1080, 2340, &l), "1080x2340 is a layout");
	CHECK(l.pitch == 4352 && l.rows == 2352 && l.flag_offset == 10235904 && l.flag_pitch == 128 && l.flag_size == 77824 &&
	    l.total == 10313728, "1080x2340: pitch %u rows %u flag at %u pitch %u size %u total %u (want 4352 2352 10235904 128 77824 10313728)",
	    l.pitch, l.rows, l.flag_offset, l.flag_pitch, l.flag_size, l.total);
	CHECK(fb_ubwc_layout(1080, 1920, &l), "1080x1920 is a layout");
	CHECK(l.pitch == 4352 && l.flag_offset == 8355840 && l.flag_size == 61440 && l.total == 8417280,
	    "1080x1920: flag at %u size %u total %u (want 8355840 61440 8417280)", l.flag_offset, l.flag_size, l.total);

	/* refusals: an empty side, a side beyond the limit */
	CHECK(!fb_ubwc_layout(0, 1792, &l), "a width of 0 is refused");
	CHECK(!fb_ubwc_layout(828, 0, &l), "a height of 0 is refused");
	CHECK(!fb_ubwc_layout(FB_UBWC_MAX_DIM + 1, 1792, &l), "a width beyond the limit is refused");

	/* the sweep: what must hold for every size the header accepts */
	for (unsigned i = 0; i < 2000; i++) {
		uint32_t width = 1 + rnd(FB_UBWC_MAX_DIM), height = 1 + rnd(FB_UBWC_MAX_DIM);

		CHECK(fb_ubwc_layout(width, height, &l), "%ux%u is a layout", width, height);
		CHECK(l.pitch % 256 == 0 && l.pitch >= width * 4 && l.pitch < width * 4 + 256, "%ux%u: pitch %u", width, height, l.pitch);
		CHECK(l.rows % 16 == 0 && l.rows >= height && l.rows < height + 16, "%ux%u: rows %u", width, height, l.rows);
		CHECK(l.flag_offset % FB_UBWC_PAGE == 0 && l.flag_offset == fb_ubwc_up((uint64_t) l.pitch * l.rows, FB_UBWC_PAGE),
		    "%ux%u: flag offset %u is not the pixels, page aligned", width, height, l.flag_offset);
		CHECK(l.flag_pitch % 64 == 0 && l.flag_pitch * 16 >= width, "%ux%u: flag pitch %u", width, height, l.flag_pitch);
		CHECK(l.flag_size % FB_UBWC_PAGE == 0 && (uint64_t) l.flag_pitch * ((height + 3) / 4) <= l.flag_size, "%ux%u: flag size %u", width,
		    height, l.flag_size);
		CHECK(l.total == l.flag_offset + l.flag_size, "%ux%u: total %u", width, height, l.total);
	}

	/* the static control: alpha's fast clear, the swizzle, the highest bank bit */
	CHECK(fb_ubwc_static_ctrl(true, 6) == 0x80000016u, "static control with alpha and swizzle 6 is %#x", fb_ubwc_static_ctrl(true, 6));
	CHECK(fb_ubwc_static_ctrl(false, 0) == 0x10u, "static control without alpha or swizzle is %#x", fb_ubwc_static_ctrl(false, 0));
	CHECK(fb_ubwc_static_ctrl(true, 0) == 0x80000010u, "static control with alpha alone is %#x", fb_ubwc_static_ctrl(true, 0));
	CHECK(fb_ubwc_static_ctrl(false, 0xfu) == 0x17u, "the swizzle is three bits (%#x)", fb_ubwc_static_ctrl(false, 0xfu));

	/* the writes for 828 x 1792 at 0xa0000000: the firmware's values first, then the compressed frame's */
	CHECK(fb_ubwc_layout(828, 1792, &l), "828x1792 again");
	memset(firmware, 0, sizeof(firmware));
	firmware[0x18 / 4] = 0x11111111u;      /* SRC1_ADDR */
	firmware[0x1c / 4] = 0x22222222u;      /* SRC2_ADDR */
	firmware[0x28 / 4] = 0x33333333u;      /* YSTRIDE1 */
	firmware[0x38 / 4] = 0x00000002u;      /* OP_MODE: a bit that must stay */
	firmware[0x44 / 4] = 0x44444444u;      /* UBWC_STATIC_CTRL */
	firmware[0x48 / 4] = 0x00000087u;      /* FETCH_CONFIG: the reset value */
	firmware[0x30 / 4] = 0x000236ffu;      /* SRC_FORMAT of the firmware's picture */
	firmware[0x34 / 4] = 0x03020001u;      /* SRC_UNPACK: the firmware's linear BGRA, B first */
	n = fb_ubwc_plan(&l, 0xa0000000u, 0x000236ffu, 0x00000002u, true, 6, w);
	CHECK(n == FB_UBWC_WRITES, "the plan has %u writes (want %u)", n, FB_UBWC_WRITES);
	for (unsigned i = 0; i < n; i++) {
		CHECK(written_ok(w[i].off), "the plan writes %#x, which is not a register of the compressed frame", w[i].off);
	}
	memcpy(regs, firmware, sizeof(regs));
	for (unsigned i = 0; i < n; i++) {
		put(w[i].off, w[i].val);
	}
	CHECK(regs[0x14 / 4] == 0xa0000000u, "SRC0_ADDR %#x", regs[0x14 / 4]);
	CHECK(regs[0x18 / 4] == 0, "SRC1_ADDR %#x", regs[0x18 / 4]);
	CHECK(regs[0x1c / 4] == 0xa0000000u + 5963776u, "SRC2_ADDR %#x (want the flag plane at +5963776)", regs[0x1c / 4]);
	CHECK(regs[0x24 / 4] == 3328, "YSTRIDE0 %u", regs[0x24 / 4]);
	CHECK(regs[0x28 / 4] == 64, "YSTRIDE1 %u", regs[0x28 / 4]);
	CHECK(regs[0x30 / 4] == 0x800236ffu, "SRC_FORMAT %#x (want 0x800236ff)", regs[0x30 / 4]);
	CHECK(regs[0x38 / 4] == 0x80000003u, "OP_MODE %#x (want 0x80000003: BWC_EN, PE_OVERRIDE, the firmware's bit 1)", regs[0x38 / 4]);
	CHECK(regs[0x44 / 4] == 0x80000016u, "UBWC_STATIC_CTRL %#x", regs[0x44 / 4]);
	CHECK(regs[0x48 / 4] == 0x40087u, "FETCH_CONFIG %#x", regs[0x48 / 4]);
	CHECK(regs[0x34 / 4] == 0x03010002u, "SRC_UNPACK %#x (want 0x03010002: R, G, B, A in memory, the GPU's tiles)", regs[0x34 / 4]);
	CHECK(w[9].off == 0x34u && w[9].val == FB_UBWC_UNPACK_RGBA, "the last write is SRC_UNPACK %#x = %#x", w[9].off, w[9].val);
	CHECK(FB_UBWC_SAVED == 7 && fb_ubwc_saved_regs[FB_UBWC_SAVED - 1] == 0x34u, "SRC_UNPACK is the last saved register (%u of them)", (unsigned) FB_UBWC_SAVED);
	for (unsigned i = 0; i < FB_UBWC_SAVED; i++) {
		CHECK(written_ok(fb_ubwc_saved_regs[i]), "saved register %#x is not one the plan writes", fb_ubwc_saved_regs[i]);
	}

	/* program compressed, then back to linear: the registers the compressed frame changes are saved first (the ones adreno.c keeps in
	 * scanout_regs, and fb_ubwc_saved_regs); a linear frame writes its own, then restore puts all of them back. Every register of the
	 * file must then be the one it was */
	static const uint32_t linear_regs[] = { 0x14, 0x24, 0x30 };
	uint32_t saved_linear[3];

	memcpy(before, firmware, sizeof(before));
	memcpy(regs, firmware, sizeof(regs));
	for (unsigned i = 0; i < FB_UBWC_SAVED; i++) {
		saved[i] = regs[fb_ubwc_saved_regs[i] / 4];
	}
	for (unsigned i = 0; i < 3; i++) {
		saved_linear[i] = regs[linear_regs[i] / 4];
	}
	n = fb_ubwc_plan(&l, 0xa0000000u, regs[0x30 / 4], regs[0x38 / 4], true, 6, w);
	for (unsigned i = 0; i < n; i++) {
		put(w[i].off, w[i].val);
	}
	CHECK(regs[0x44 / 4] != before[0x44 / 4], "the compressed frame changed the static control");
	/* a linear frame at another surface: the pixels, the pitch and the format as adreno.c's show() writes them */
	put(0x14, 0xb0000000u);
	put(0x24, 3312u);
	put(0x30, 0x000236ffu & ~(1u << 8));
	/* restore: the firmware's values back, the linear ones and the saved ones */
	for (unsigned i = 0; i < FB_UBWC_SAVED; i++) {
		put(fb_ubwc_saved_regs[i], saved[i]);
	}
	for (unsigned i = 0; i < 3; i++) {
		put(linear_regs[i], saved_linear[i]);
	}
	for (unsigned i = 0; i < FAKE_WORDS; i++) {
		CHECK(regs[i] == before[i], "after the restore, register %#x is %#x (want %#x)", i * 4, regs[i], before[i]);
	}

	/* the planned writes with a compressed frame's OP_MODE over a firmware value with BWC_EN and PE_OVERRIDE set: unchanged */
	n = fb_ubwc_plan(&l, 0x1000u, 0x000236ffu, 0x80000001u, false, 0, w);
	CHECK(w[6].off == FB_UBWC_OP_MODE && w[6].val == 0x80000001u, "OP_MODE over BWC_EN and PE_OVERRIDE is %#x", w[6].val);
	CHECK(w[5].val == (0x000236ffu | 0x80000000u), "SRC_FORMAT with no alpha: %#x", w[5].val);
	CHECK(w[7].val == 0x10u, "static control without alpha and swizzle 0: %#x", w[7].val);
	CHECK(n == FB_UBWC_WRITES, "the plan has %u writes", n);

	printf("fb_ubwc_test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
