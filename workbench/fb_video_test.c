/*
 * fb_video_test: the arithmetic of the video layer (drivers/iokit/fb_video.h, boot-arg fb_video_pipe=1). Worked values, the limits
 * the display takes, and a sweep of random geometries that checks what must hold for every clip the header accepts.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "fb_video.h"

static int fails, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t lcg_state = 12345;
static uint32_t
rnd(uint32_t n)
{
	lcg_state = lcg_state * 1664525u + 1013904223u;
	return (lcg_state >> 8) % n;
}

int
main(void)
{
	int32_t p0 = -1, p1 = -1;
	struct fb_video_geom g;
	struct fb_video_clip c;
	struct fb_video_layout l;
	uint32_t step[4];

	/* spans: the study's worked values, 1792 -> 2340 */
	CHECK(fb_video_span(328, 466, 1792, 2340, &p0, &p1) && p0 == 428 && p1 == 1036, "span 328+466 gives %d..%d", p0, p1);
	CHECK(!fb_video_span(0, 0, 1792, 2340, &p0, &p1), "an empty span is not a span");
	CHECK(!fb_video_span(0, 10, 0, 2340, &p0, &p1), "a display of 0 has no span");
	CHECK(fb_video_span(-100, 1280, 1080, 2340, &p0, &p1) && p0 == -216 && p1 == 2556, "a span off the left edge gives %d..%d", p0, p1);
	CHECK(!fb_video_span(0, 2, 1, 0x7fffffffu, &p0, &p1), "a span beyond 2^30 panel pixels is refused");

	/* the scale limits: 4x down, 20x up, at least 2 source pixels */
	CHECK(fb_video_scale_ok(1920, 1080, 1080, 2340), "1920x1080 to 1080x2340 is inside the limits");
	CHECK(fb_video_scale_ok(1920, 1080, 480, 270), "a 4x reduction is inside the limits");
	CHECK(!fb_video_scale_ok(1920, 1080, 479, 270), "a reduction beyond 4x is refused");
	CHECK(fb_video_scale_ok(2, 2, 40, 40), "a 20x enlargement is inside the limits");
	CHECK(!fb_video_scale_ok(2, 2, 41, 40), "an enlargement beyond 20x is refused");
	CHECK(!fb_video_scale_ok(1, 2, 1, 2), "a source of 1 pixel is refused");

	/* the clip: the whole video on a panel of 1080 x 2340 */
	memset(&g, 0, sizeof(g));
	g.width = 1920; g.height = 1080;
	g.dx = 0; g.dy = 0; g.dw = 1080; g.dh = 2340;
	g.panel_w = 1080; g.panel_h = 2340;
	CHECK(fb_video_clip(&g, &c), "the whole video is clipped");
	CHECK(c.src_x == 0 && c.src_y == 0 && c.src_w == 1920 && c.src_h == 1080, "whole source %u,%u %ux%u", c.src_x, c.src_y, c.src_w, c.src_h);
	CHECK(c.dst_x == 0 && c.dst_y == 0 && c.dst_w == 1080 && c.dst_h == 2340, "whole destination %u,%u %ux%u", c.dst_x, c.dst_y, c.dst_w, c.dst_h);

	/* a video that starts 100 panel pixels off the left edge: the visible columns are 0..1079 */
	g.dx = -100; g.dw = 1180;
	CHECK(fb_video_clip(&g, &c), "a video off the left edge is clipped");
	CHECK(c.src_x == 162 && c.src_w == 1758, "clipped source x %u w %u (want 162, 1758)", c.src_x, c.src_w);
	CHECK(c.dst_x == 0 && c.dst_w == 1080, "clipped destination x %u w %u", c.dst_x, c.dst_w);
	g.dx = 0; g.dw = 1080;

	/* refusals: odd source, empty or off-panel destination, a source outside the video, a scale too large */
	g.sx = 1; g.sy = 0; g.sw = 1918; g.sh = 1080;
	CHECK(!fb_video_clip(&g, &c), "an odd source x is refused");
	g.sx = 0; g.sw = 2000;
	CHECK(!fb_video_clip(&g, &c), "a source beyond the video is refused");
	g.sw = 0; g.sh = 0;
	g.dw = 0;
	CHECK(!fb_video_clip(&g, &c), "an empty destination is refused");
	g.dw = 1080; g.dx = 5000;
	CHECK(!fb_video_clip(&g, &c), "a destination off the panel is refused");
	g.dx = 0; g.dw = 100;
	CHECK(!fb_video_clip(&g, &c), "a reduction beyond 4x is refused");
	g.dw = 1080;

	/* the scaler's steps: 1 << 21 is one source pixel a destination pixel; chroma is half of luma */
	fb_video_steps(1920, 1080, 1080, 2340, step);
	CHECK(step[0] == 3728270u && step[1] == 967916u, "steps %u %u (want 3728270, 967916)", step[0], step[1]);
	CHECK(step[2] == step[0] / 2 && step[3] == step[1] / 2, "chroma steps are half of luma");
	fb_video_steps(100, 100, 100, 100, step);
	CHECK(step[0] == 1u << 21 && step[1] == 1u << 21, "a 1:1 step is 1 << 21 (got %u)", step[0]);

	/* the fit: even, at most a slot */
	CHECK(fb_video_fits(1920, 1088), "a full slot fits");
	CHECK(!fb_video_fits(1922, 1088) && !fb_video_fits(1920, 1090), "an oversize part does not fit");
	CHECK(fb_video_fits(1080, 1920) && fb_video_fits(1088, 1920), "a portrait full-HD video fits");
	CHECK(!fb_video_fits(1920, 1920) && !fb_video_fits(1080, 1922), "a portrait part over the bytes or the side does not fit");
	CHECK(!fb_video_fits(0, 1080) && !fb_video_fits(1919, 1080), "an empty or odd part does not fit");

	/* the MDP clock a 1080 x 608 video of 1080 source lines needs at 2400 lines and 60 Hz: about 290 MHz (105%) */
	CHECK(fb_video_clock_need(1080, 608, 1080, 2400, 60) / 1000000 == 290, "clock need %llu",
	    (unsigned long long) fb_video_clock_need(1080, 608, 1080, 2400, 60));
	CHECK(fb_video_clock_need(1080, 2340, 1080, 2400, 60) < fb_video_clock_need(1080, 608, 1080, 2400, 60), "a taller destination needs less clock");

	/* the layout: chroma on 64, luma then interleaved chroma */
	l = fb_video_layout_of(1920, 1080);
	CHECK(l.uv_offset == 2073600u && l.bytes == 3110400u, "1920x1080 layout %u %u", l.uv_offset, l.bytes);
	l = fb_video_layout_of(10, 6);
	CHECK(l.uv_offset == 64u && l.bytes == 94u, "10x6 layout %u %u (want 64, 94)", l.uv_offset, l.bytes);
	CHECK(l.uv_offset % FB_VIDEO_UV_ALIGN == 0, "chroma is on its alignment");

	/* a sweep: every clip the header accepts is inside the video and the panel, even, and inside the scaler's limits */
	for (unsigned i = 0; i < 200000; i++) {
		struct fb_video_geom r;
		struct fb_video_clip k;
		uint32_t w = 2 * (1 + rnd(1920 / 2)), h = 2 * (1 + rnd(FB_VIDEO_MAX_SIDE / 2));

		memset(&r, 0, sizeof(r));
		r.width = w; r.height = h;
		r.sx = (int32_t) (2 * rnd(w / 2)); r.sy = (int32_t) (2 * rnd(h / 2));
		r.sw = (int32_t) (2 * (1 + rnd((w - (uint32_t) r.sx) / 2)));      /* even, and inside the video */
		r.sh = (int32_t) (2 * (1 + rnd((h - (uint32_t) r.sy) / 2)));
		r.panel_w = 1080; r.panel_h = 2340;
		r.dx = (int32_t) rnd(2400) - 600; r.dy = (int32_t) rnd(2800) - 400;
		r.dw = (int32_t) rnd(1400) + 1; r.dh = (int32_t) rnd(2800) + 1;
		if (!fb_video_clip(&r, &k)) {
			continue;
		}
		CHECK(k.src_x % 2 == 0 && k.src_y % 2 == 0 && k.src_w % 2 == 0 && k.src_h % 2 == 0, "sweep %u: source not even", i);
		CHECK(k.src_x + k.src_w <= w && k.src_y + k.src_h <= h, "sweep %u: source outside the video", i);
		CHECK(k.dst_x + k.dst_w <= r.panel_w && k.dst_y + k.dst_h <= r.panel_h, "sweep %u: destination off the panel", i);
		CHECK(fb_video_scale_ok(k.src_w, k.src_h, k.dst_w, k.dst_h), "sweep %u: scale outside the limits", i);
		if (fb_video_fits(k.src_w, k.src_h)) {
			l = fb_video_layout_of(k.src_w, k.src_h);
			CHECK(l.bytes <= (uint32_t) FB_VIDEO_MAX_W * FB_VIDEO_MAX_H * 3 / 2 + FB_VIDEO_UV_ALIGN, "sweep %u: layout over a slot", i);
		}
	}

	printf("fb_video_test: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
