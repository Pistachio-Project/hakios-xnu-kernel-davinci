/*
 * The compressed (UBWC) screen: the layout of a surface's memory and the display's registers for it (MiniIOSurface.cpp makes the
 * memory, boot-arg fb_ubwc=1; adreno.c writes the registers; MiniIOMobileFramebuffer.cpp decides). Plain C, no kernel calls, so
 * the kernel's C++ and the host test (workbench/fb_ubwc_test.c) include the same code.
 *
 * Layout: mainline's drm/msm mdp_format_ubwc_plane_sizes (drivers/gpu/drm/msm/disp/mdp_format.c): the pixels at pitch
 * round_up(w * 4, 256), rows round_up(h, 16), padded to a page; then, page aligned, the flag plane at pitch round_up(ceil(w / 16), 64),
 * rows round_up(ceil(h / 4), 16), padded to a page. Register values: mainline's dpu_hw_sspp.c (setup_sourceaddress, setup_format,
 * the ubwc 2.0 branch, FETCH_CONFIG) and include/linux/soc/qcom/ubwc.h (qcom_ubwc_swizzle: 6 for UBWC 2.0 with no disable flags).
 */
#ifndef FB_UBWC_H
#define FB_UBWC_H

#include <stdbool.h>
#include <stdint.h>

#define FB_UBWC_PAGE            4096u
#define FB_UBWC_MAX_DIM         8192u   /* the largest side of a compressed surface (the screen is 1080 x 2340) */
#define FB_UBWC_HBB             14u     /* highest bank bit of the GPU and the display (sm7150 ubwc_2_0_hbb14) */
#define FB_UBWC_SWIZZLE         6u      /* qcom_ubwc_swizzle for UBWC 2.0: levels 2 and 3 (what the GPU reports as UBWC_SWIZZLE) */
#define FB_UBWC_FRAME_FORMAT    2u      /* SRC_FORMAT bits 31:30 for a UBWC fetch (mainline: MDP_FETCH_UBWC) */

/* SSPP registers, offsets from vig0's base (dpu_hw_sspp.c) */
#define FB_UBWC_SRC1_ADDR       0x18u
#define FB_UBWC_SRC2_ADDR       0x1cu
#define FB_UBWC_YSTRIDE1        0x28u
#define FB_UBWC_SRC_UNPACK      0x34u
#define FB_UBWC_OP_MODE         0x38u
#define FB_UBWC_STATIC_CTRL     0x44u
#define FB_UBWC_FETCH_CONFIG    0x48u
#define FB_UBWC_OP_BWC_EN       (1u << 0)
#define FB_UBWC_OP_PE_OVERRIDE  (1u << 31)
/*
 * SRC_UNPACK for a compressed frame: the element that comes first in memory is R, then G, B, A. The GPU's CCU writes tiles in WZYX whatever the
 * format's swap (plug-in texture.cpp, the tiled layout; Mesa fd6_pipe2swap), so memory is R,G,B,A where the firmware's linear BGRA is B,G,R,A.
 * Value as sde_hw_sspp.c builds it: element[3] << 24 | [2] << 16 | [1] << 8 | [0], elements from sde_formats.c's ABGR8888 (C2_R_Cr, C0_G_Y,
 * C1_B_Cb, C3_ALPHA). sde's own UBWC BGRA8888 row says B first (0x03020001): that is the conflict the Mi 9T test has to settle.
 */
#define FB_UBWC_UNPACK_RGBA     0x03010002u

/* What a compressed surface's memory is: all in bytes; the flag plane starts at flag_offset from the first pixel. */
struct fb_ubwc_layout {
	uint32_t pitch;         /* the pixels' row, bytes (SRC_YSTRIDE0) */
	uint32_t rows;          /* the pixel rows, rounded to 16 */
	uint32_t flag_offset;   /* the flag plane, from the first pixel (= the pixels' size, page aligned) */
	uint32_t flag_pitch;    /* the flag plane's row, bytes (SRC_YSTRIDE1) */
	uint32_t flag_size;     /* the flag plane's size, page rounded */
	uint32_t total;         /* flag_offset + flag_size: what the surface's memory holds after its offset */
};

/* round v up to a multiple of a (a is not a power of two here: the 4 KB page is, the others are) */
static inline uint64_t
fb_ubwc_up(uint64_t v, uint64_t a)
{
	return (v + a - 1) / a * a;
}

/* The layout of a width x height surface of 4-byte pixels. false if a side is 0 or too large for a compressed surface. */
static inline bool
fb_ubwc_layout(uint32_t width, uint32_t height, struct fb_ubwc_layout * l)
{
	uint64_t pitch, rows, data, fpitch, frows, fsize;

	if (width == 0 || height == 0 || width > FB_UBWC_MAX_DIM || height > FB_UBWC_MAX_DIM) {
		return false;
	}
	pitch = fb_ubwc_up((uint64_t) width * 4, 256);
	rows = fb_ubwc_up(height, 16);
	data = fb_ubwc_up(pitch * rows, FB_UBWC_PAGE);
	fpitch = fb_ubwc_up((width + 15) / 16, 64);
	frows = fb_ubwc_up((height + 3) / 4, 16);
	fsize = fb_ubwc_up(fpitch * frows, FB_UBWC_PAGE);
	l->pitch = (uint32_t) pitch;
	l->rows = (uint32_t) rows;
	l->flag_offset = (uint32_t) data;
	l->flag_pitch = (uint32_t) fpitch;
	l->flag_size = (uint32_t) fsize;
	l->total = (uint32_t) (data + fsize);
	return true;
}

/* UBWC_STATIC_CTRL for UBWC 2.0: fast clear (bit 31) for a surface with alpha, the swizzle (bits 2:0), (highest bank bit - 13) at bit 4 */
static inline uint32_t
fb_ubwc_static_ctrl(bool alpha, uint32_t swizzle)
{
	return (alpha ? 1u << 31 : 0) | (swizzle & 7u) | ((FB_UBWC_HBB - 13u) << 4);
}

/* One register write: the offset from vig0's base and the value */
struct fb_ubwc_write {
	uint32_t off, val;
};

#define FB_UBWC_WRITES 10

/*
 * The writes that show a compressed surface at base (its first pixel, below 4 GB), in the order adreno.c makes them. format and opmode are
 * the pipe's SRC_FORMAT and SRC_OP_MODE as the firmware left them (the caller passes what it would write for a linear frame). Returns the
 * number of writes (FB_UBWC_WRITES). The registers they change are the ones fb_ubwc_saved_regs lists, plus SRC0_ADDR, YSTRIDE0 and
 * SRC_FORMAT, which the linear path writes anyway.
 */
static inline unsigned
fb_ubwc_plan(const struct fb_ubwc_layout * l, uint32_t base, uint32_t format, uint32_t opmode, bool alpha, uint32_t swizzle,
    struct fb_ubwc_write out[FB_UBWC_WRITES])
{
	unsigned n = 0;

	out[n].off = 0x14u;                                             /* SRC0_ADDR: the pixels */
	out[n++].val = base;
	out[n].off = FB_UBWC_SRC1_ADDR;                                 /* the second plane: none in RGB (dpu_hw_sspp.c, plane_addr[1] is 0) */
	out[n++].val = 0;
	out[n].off = FB_UBWC_SRC2_ADDR;                                 /* the flag plane (plane 2 is the luma metadata) */
	out[n++].val = base + l->flag_offset;
	out[n].off = 0x24u;                                             /* SRC_YSTRIDE0: pitch of plane 0; plane 1 has none */
	out[n++].val = l->pitch;
	out[n].off = FB_UBWC_YSTRIDE1;                                  /* SRC_YSTRIDE1: pitch of the flag plane */
	out[n++].val = l->flag_pitch;
	out[n].off = 0x30u;                                             /* SRC_FORMAT: FRAME_FORMAT = UBWC in bits 31:30 */
	out[n++].val = (format & ~(3u << 30)) | (FB_UBWC_FRAME_FORMAT << 30);
	out[n].off = FB_UBWC_OP_MODE;                                   /* BWC_EN and PE_OVERRIDE set, the rest as the firmware left it */
	out[n++].val = (opmode & ~(FB_UBWC_OP_BWC_EN | FB_UBWC_OP_PE_OVERRIDE)) | FB_UBWC_OP_BWC_EN | FB_UBWC_OP_PE_OVERRIDE;
	out[n].off = FB_UBWC_STATIC_CTRL;
	out[n++].val = fb_ubwc_static_ctrl(alpha, swizzle);
	out[n].off = FB_UBWC_FETCH_CONFIG;                              /* the reset value 0x87 with the highest bank bit - 13 at bit 18 */
	out[n++].val = 0x87u | ((FB_UBWC_HBB - 13u) << 18);
	out[n].off = FB_UBWC_SRC_UNPACK;                                /* the element order of a compressed frame (FB_UBWC_UNPACK_RGBA) */
	out[n++].val = FB_UBWC_UNPACK_RGBA;
	return n;
}

/* The registers a compressed frame changes that a linear frame does not write: saved before the first compressed one, put back
 * for a linear one */
static const uint32_t fb_ubwc_saved_regs[] = { FB_UBWC_SRC1_ADDR, FB_UBWC_SRC2_ADDR, FB_UBWC_YSTRIDE1, FB_UBWC_OP_MODE,
	FB_UBWC_STATIC_CTRL, FB_UBWC_FETCH_CONFIG, FB_UBWC_SRC_UNPACK };
#define FB_UBWC_SAVED (sizeof(fb_ubwc_saved_regs) / sizeof(fb_ubwc_saved_regs[0]))

#endif /* FB_UBWC_H */
