/*
 * The arithmetic of the video layer (MiniIOMobileFramebuffer.cpp, boot-arg fb_video_pipe=1): where a video goes on the panel, the part of
 * it the panel shows, the scaler's steps, the layout of the copy, and the limits the display takes. Plain C, so that the kernel's C++
 * and the host test (workbench/fb_video_test.c) include the same code. No register is written here; adreno.c writes the values.
 *
 * Sources: Linux's drivers/gpu/drm/msm/disp/dpu1 (dpu_plane.c: PHASE_STEP_SHIFT 21, the scale limits MAX_UPSCALE_RATIO 20 and
 * MAX_DOWNSCALE_RATIO 4 through drm_atomic_helper_check_plane_state, the even YUV source rectangle, the minimum source of 2 pixels;
 * _dpu_plane_setup_scaler3: the steps, chroma steps = luma / 2; dpu_hw_sspp.c setup_sourceaddress: plane 1 at SRC1_ADDR, pitch 0 in
 * the low half of YSTRIDE0).
 */
#ifndef FB_VIDEO_H
#define FB_VIDEO_H

#include <stdbool.h>
#include <stdint.h>

#define FB_VIDEO_RING           3u      /* the copies of video frames: frame k goes to slot k mod 3, and only video frames count */
#define FB_VIDEO_MAX_W          1920u   /* the largest video (the part of it copied) a slot holds */
#define FB_VIDEO_MAX_H          1088u
#define FB_VIDEO_MAX_SIDE       1920u   /* the longest side of a video: a portrait 1080x1920 fits (its bytes, not its height, are what a slot holds) */
#define FB_VIDEO_UV_ALIGN       64u     /* the chroma plane starts on this boundary of the slot */
#define FB_VIDEO_UPSCALE_MAX    20u     /* the largest enlargement: the destination at most this many times the source */
#define FB_VIDEO_DOWNSCALE_MAX  4u      /* the largest reduction: the source at most this many times the destination */
#define FB_VIDEO_PHASE_SHIFT    21      /* a scaler step of 1 << 21 is one source pixel a destination pixel (Linux's PHASE_STEP_SHIFT) */

/* What vig1 is given for a frame: the slot's planes (below 4 GB), the part copied (both planes' pitch is src_w bytes), its place on the
 * panel and the scaler's steps (fb_video_steps). adreno.c has the same struct, which it writes. */
struct fb_video_plan {
	uint32_t luma, chroma;
	uint32_t src_w, src_h;
	uint32_t dst_x, dst_y, dst_w, dst_h;
	uint32_t step[4];
};

/* A video layer as the swap gives it: the surface's size, the source rectangle (sw or sh <= 0: all of it), the destination on the
 * display (display coordinates, as the swap gives them, converted with fb_video_span) and the panel's size. */
struct fb_video_geom {
	uint32_t width, height;
	int32_t sx, sy, sw, sh;
	int32_t dx, dy, dw, dh;         /* on the panel, in panel pixels */
	uint32_t panel_w, panel_h;
};

/* What is on the panel of it: the copied source part (even x, y, w, h) and the visible destination (panel pixels, inside the panel). */
struct fb_video_clip {
	uint32_t src_x, src_y, src_w, src_h;
	uint32_t dst_x, dst_y, dst_w, dst_h;
};

/* The copy's layout for an NV12 part of w x h: the luma rows w bytes wide, then the interleaved chroma (w bytes a row, h / 2 rows). */
struct fb_video_layout {
	uint32_t uv_offset;             /* of the chroma plane from the slot's start */
	uint32_t bytes;                 /* of the whole slot used */
};

/*
 * A span of a layer's destination on the display, `at` and `length` long, as a span of the panel, [*p0, *p1). Worked out in 64 bits; a
 * span more than 2^30 pixels off is not drawn. false: no span at all (the same as the .cpp's panelSpan, which this replaces).
 */
static inline bool
fb_video_span(int32_t at, int32_t length, uint32_t display, uint32_t panel, int32_t * p0, int32_t * p1)
{
	int64_t from, to;

	if (display == 0) {
		return false;
	}
	from = (int64_t) at * panel / display;
	to = ((int64_t) at + length) * panel / display;
	if (to <= from || from < -(1LL << 30) || to > (1LL << 30)) {
		return false;
	}
	*p0 = (int32_t) from;
	*p1 = (int32_t) to;
	return true;
}

/* The scale of a part sw x sh (source, even) shown as dw x dh (destination): within the display's limits. */
static inline bool
fb_video_scale_ok(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
	return sw >= 2 && sh >= 2 && dw >= 1 && dh >= 1 &&
	    (uint64_t) sw <= (uint64_t) dw * FB_VIDEO_DOWNSCALE_MAX && (uint64_t) sh <= (uint64_t) dh * FB_VIDEO_DOWNSCALE_MAX &&
	    (uint64_t) dw <= (uint64_t) sw * FB_VIDEO_UPSCALE_MAX && (uint64_t) dh <= (uint64_t) sh * FB_VIDEO_UPSCALE_MAX;
}

/*
 * The visible part of the video on the panel and the source part that goes with it. The source is rounded outwards to even
 * coordinates (the chroma plane is half size both ways), so the crop may take one more source pixel than the destination
 * maps to. false: the source is not inside the video or not even, the destination is empty or off the panel, or the scale is
 * outside the display's limits.
 */
static inline bool
fb_video_clip(const struct fb_video_geom * g, struct fb_video_clip * out)
{
	int64_t sx = g->sx, sy = g->sy, sw = g->sw, sh = g->sh, x0, x1, y0, y1, cx0, cx1, cy0, cy1;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = g->width;
		sh = g->height;
	}
	if (sx < 0 || sy < 0 || sw < 0 || sh < 0 || sx + sw > g->width || sy + sh > g->height) {
		return false;
	}
	if ((sx | sy | sw | sh) & 1) {
		return false;
	}
	if (g->dw <= 0 || g->dh <= 0) {
		return false;
	}
	x0 = g->dx > 0 ? g->dx : 0;
	y0 = g->dy > 0 ? g->dy : 0;
	x1 = (int64_t) g->dx + g->dw < g->panel_w ? (int64_t) g->dx + g->dw : g->panel_w;
	y1 = (int64_t) g->dy + g->dh < g->panel_h ? (int64_t) g->dy + g->dh : g->panel_h;
	if (x1 <= x0 || y1 <= y0) {
		return false;
	}
	/* the source pixels the visible columns and rows map to: floor at the start, ceiling at the end, both to even */
	cx0 = sx + ((x0 - g->dx) * sw) / g->dw;
	cx1 = sx + ((x1 - g->dx) * sw + g->dw - 1) / g->dw;
	cy0 = sy + ((y0 - g->dy) * sh) / g->dh;
	cy1 = sy + ((y1 - g->dy) * sh + g->dh - 1) / g->dh;
	cx0 &= ~(int64_t) 1;
	cy0 &= ~(int64_t) 1;
	cx1 = (cx1 + 1) & ~(int64_t) 1;
	cy1 = (cy1 + 1) & ~(int64_t) 1;
	cx1 = cx1 < sx + sw ? cx1 : sx + sw;
	cy1 = cy1 < sy + sh ? cy1 : sy + sh;
	if (cx0 < sx || cy0 < sy || cx1 - cx0 < 2 || cy1 - cy0 < 2) {
		return false;
	}
	if (!fb_video_scale_ok((uint32_t) (cx1 - cx0), (uint32_t) (cy1 - cy0), (uint32_t) (x1 - x0), (uint32_t) (y1 - y0))) {
		return false;
	}
	out->src_x = (uint32_t) cx0;
	out->src_y = (uint32_t) cy0;
	out->src_w = (uint32_t) (cx1 - cx0);
	out->src_h = (uint32_t) (cy1 - cy0);
	out->dst_x = (uint32_t) x0;
	out->dst_y = (uint32_t) y0;
	out->dst_w = (uint32_t) (x1 - x0);
	out->dst_h = (uint32_t) (y1 - y0);
	return true;
}

/* The scaler's steps for a w x h part shown as dw x dh: luma horizontal, luma vertical, and the chroma's, half of the luma's. */
static inline void
fb_video_steps(uint32_t w, uint32_t h, uint32_t dw, uint32_t dh, uint32_t step[4])
{
	step[0] = (uint32_t) ((((uint64_t) w << FB_VIDEO_PHASE_SHIFT) / dw) & 0xffffffu);
	step[1] = (uint32_t) ((((uint64_t) h << FB_VIDEO_PHASE_SHIFT) / dh) & 0xffffffu);
	step[2] = step[0] / 2;
	step[3] = step[1] / 2;
}

/* The MDP clock (Hz) a dst_w x dst_h destination shown from src_h lines needs, at vtotal lines and hz frames a second: Linux's
 * _dpu_plane_calc_clk (dst_w * vtotal * fps * the vertical scale, max(src_h, dst_h) / dst_h), with the catalog's 105%. */
static inline uint64_t
fb_video_clock_need(uint32_t dst_w, uint32_t dst_h, uint32_t src_h, uint32_t vtotal, uint32_t hz)
{
	uint64_t v = src_h > dst_h ? src_h : dst_h;

	return (uint64_t) dst_w * vtotal * hz * v * 105 / (100 * (uint64_t) dst_h);
}

/* The copy's layout for an NV12 part w x h (fb_video_fits first). */
static inline struct fb_video_layout
fb_video_layout_of(uint32_t w, uint32_t h)
{
	struct fb_video_layout l;

	l.uv_offset = (w * h + FB_VIDEO_UV_ALIGN - 1) / FB_VIDEO_UV_ALIGN * FB_VIDEO_UV_ALIGN;
	l.bytes = l.uv_offset + w * (h / 2);
	return l;
}

/* Whether a w x h part fits a slot: even, each side at most FB_VIDEO_MAX_SIDE, and its copy no larger than a slot (the slot is
 * FB_VIDEO_MAX_W x FB_VIDEO_MAX_H in bytes, so 1080x1920 fits and 1920x1090 does not). */
static inline bool
fb_video_fits(uint32_t w, uint32_t h)
{
	return w >= 2 && h >= 2 && (w & 1) == 0 && (h & 1) == 0 && w <= FB_VIDEO_MAX_SIDE && h <= FB_VIDEO_MAX_SIDE &&
	    fb_video_layout_of(w, h).bytes <= fb_video_layout_of(FB_VIDEO_MAX_W, FB_VIDEO_MAX_H).bytes;
}

#endif /* FB_VIDEO_H */
