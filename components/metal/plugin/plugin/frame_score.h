/*
 * The second frame score: the pacing figures with the idle tails left out.
 *
 * The first score (hm_fps_commit's) takes any gap under 250 ms while the screen "moves" as a frame. That scores the idle tail
 * at the end of an animation -- one lone commit 0.9-1.2 s after a swipe, quiet on both sides -- as a frame of 230-250 ms. Here a
 * frame of more than 50 ms is held until the next one shows what it was: if that follows within 34 ms the held frame was a real
 * (slow) frame in the middle of movement and is scored; if not, it was an idle tail: counted apart (fs_tails, fs_tail_sum),
 * not scored, and the movement is over. A gap of 250 ms or more is a pause as before (it ends the movement, and is not scored
 * as a tail either). A tick (100 ms +-1.5 ms after the frame before, an idle display link) is left out and changes nothing.
 *
 * Plain C, no Objective-C: the plug-in includes it, and the host's tests (tests/frame_score_test.cpp) do too.
 */
#ifndef FRAME_SCORE_H
#define FRAME_SCORE_H

#include <string.h>

#define FS_BINS 500          /* 0.5 ms bins to 250 ms, as the first score's */
#define FS_HOLD 0.050        /* a frame over this is held */
#define FS_FOLLOW 0.034      /* ...and real if the next frame follows within this */
#define FS_PAUSE 0.250
#define FS_HITCH 0.09995     /* the first score's hitch (a frame of 100.0 ms is one) */

/* the state: one per stream of frames */
struct fs_state {
	int moving;
	unsigned run;            /* consecutive frames within 50 ms: three of them and the screen is moving */
	int held;                /* a frame over 50 ms waits for the next one */
	double heldFrame;
	unsigned long long heldTag;   /* what the caller says about the held frame (carried to the verdict, not read here) */
};

/* what one fs_feed decided about the frame held before it, and about the frame it was given */
struct fs_out {
	int scored;              /* frames scored now: 0, 1, or 2 (the held one, then this one) */
	double frame[2];
	unsigned long long tag[2];   /* the tags of those (this frame's is 0) */
	int resolved;            /* the held frame was settled: 1 real (also in frame[0]), 2 idle tail */
	double resolvedFrame;
	unsigned long long resolvedTag;
};

/* a figure: what a stretch of frames came to */
struct fs_figure {
	unsigned bins[FS_BINS];
	unsigned frames, tails;
	double sum, worst, tailSum;
};

static inline unsigned
fs_bin(double frame)
{
	const unsigned b = (unsigned)(frame * 2000.0);

	return b < FS_BINS - 1 ? b : FS_BINS - 1;
}

static inline int
fs_is_tick(double frame)
{
	return frame >= 0.0985 && frame <= 0.1015;
}

static inline void
fs_figure_add(struct fs_figure *f, const struct fs_out *o)
{
	for (int i = 0; i < o->scored; i++) {
		f->bins[fs_bin(o->frame[i])]++;
		f->frames++;
		f->sum += o->frame[i];
		if (o->frame[i] > f->worst) f->worst = o->frame[i];
	}
	if (o->resolved == 2) {
		f->tails++;
		f->tailSum += o->resolvedFrame;
	}
}

/* one frame, `frame` seconds after the one before (tag: for the caller's use, kept with it if it is held) */
static inline void
fs_feed(struct fs_state *s, double frame, unsigned long long tag, struct fs_out *o)
{
	memset(o, 0, sizeof(*o));
	if (s->held) {
		/* the held frame is settled by this one, a tick too (it came after 100 ms) */
		s->held = 0;
		o->resolvedFrame = s->heldFrame;
		o->resolvedTag = s->heldTag;
		if (frame <= FS_FOLLOW) {
			o->resolved = 1;
			o->frame[o->scored] = s->heldFrame;
			o->tag[o->scored++] = s->heldTag;
		} else {
			o->resolved = 2;
			s->moving = 0;
			s->run = 0;
		}
	}
	if (frame >= FS_PAUSE) {
		s->moving = 0;
		s->run = 0;
		return;
	}
	if (fs_is_tick(frame)) {
		return;
	}
	if (frame > FS_HOLD) {
		if (s->moving) {
			s->held = 1;
			s->heldFrame = frame;
			s->heldTag = tag;
		} else {
			s->run = 0;
		}
		return;
	}
	if (s->moving) {
		o->frame[o->scored] = frame;
		o->tag[o->scored++] = 0;
	}
	if (++s->run >= 3) s->moving = 1;
}

/* the figure as it stands with a frame still held counted as an idle tail (a window or the run ends); the state is not touched */
static inline struct fs_figure
fs_view(const struct fs_figure *f, const struct fs_state *s)
{
	struct fs_figure v = *f;

	if (s->held) {
		v.tails++;
		v.tailSum += s->heldFrame;
	}
	return v;
}

/* the bins' numbers, as the first score's line gives them: fps on average, 1% low, 0.1% low (the average fps of the slowest
 * 1% and 0.1% of the frames, at least one each); no frames, all 0 */
static inline void
fs_bins_stats(const unsigned *bins, unsigned frames, double *avg, double *low1, double *low01)
{
	double total = 0, s1 = 0, s01 = 0;
	unsigned n1 = frames / 100 ? frames / 100 : 1, n01 = frames / 1000 ? frames / 1000 : 1, k1 = 0, k01 = 0;

	*avg = *low1 = *low01 = 0;
	if (frames == 0) return;
	for (unsigned b = 0; b < FS_BINS; b++) total += bins[b] * ((b + 0.5) / 2000.0);
	for (int b = FS_BINS - 1; b >= 0 && (k1 < n1 || k01 < n01); b--) {
		for (unsigned i = 0; i < bins[b] && (k1 < n1 || k01 < n01); i++) {
			const double t = (b + 0.5) / 2000.0;

			if (k1 < n1) { s1 += t; k1++; }
			if (k01 < n01) { s01 += t; k01++; }
		}
	}
	*avg = frames / total;
	*low1 = k1 ? k1 / s1 : 0.0;
	*low01 = k01 ? k01 / s01 : 0.0;
}

static inline void
fs_stats(const struct fs_figure *f, double *avg, double *low1, double *low01)
{
	fs_bins_stats(f->bins, f->frames, avg, low1, low01);
}

/* a gap that held no client work: no buffers made, at most one command buffer, the process's CPU near its idle floor */
static inline int
fs_idle_gap(unsigned long long buffersMade, unsigned cbs, double procMs, double frameMs)
{
	return buffersMade == 0 && cbs <= 1 && procMs <= 2.0 + 0.02 * frameMs;
}

#endif
