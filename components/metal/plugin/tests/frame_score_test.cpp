// The second frame score (plugin/frame_score.h): a frame over 50 ms is held, real if the next follows within 34 ms, else an idle tail.
#include "test.hpp"

#include "../plugin/frame_score.h"

namespace {

struct Run {
    fs_state s{};
    fs_figure f{};
    unsigned real = 0, tail = 0;
    unsigned long long lastTag = 0;
    void feed(double frame, unsigned long long tag = 0) {
        fs_out o;
        fs_feed(&s, frame, tag, &o);
        fs_figure_add(&f, &o);
        if (o.resolved == 1) { real++; lastTag = o.resolvedTag; }
        if (o.resolved == 2) tail++;
    }
    void move(int n = 5, double dt = 0.0167) {
        for (int i = 0; i < n; i++) feed(dt);
    }
};

}  // namespace

TEST(frame_score_steady_60) {
    Run r;
    r.move(60);
    // the first three frames only start the movement (three within 50 ms)
    CHECK_EQ(r.f.frames, 57u);
    double avg, l1, l01;
    fs_stats(&r.f, &avg, &l1, &l01);
    CHECK(avg > 59 && avg < 61);
    CHECK(l1 > 59 && l1 < 61);
}

TEST(frame_score_idle_tail_is_not_a_frame) {
    Run r;
    r.move(10);
    const unsigned before = r.f.frames;
    r.feed(0.240);       // the lone commit after the swipe
    CHECK_EQ(r.f.frames, before);
    r.feed(0.800);       // and the quiet after it: a pause
    CHECK_EQ(r.tail, 1u);
    CHECK_EQ(r.f.tails, 1u);
    CHECK(r.f.tailSum > 0.239 && r.f.tailSum < 0.241);
    CHECK_EQ(r.f.frames, before);
    CHECK(!r.s.moving);
    CHECK(r.f.worst < 0.02);
}

TEST(frame_score_slow_frame_followed_quickly_is_real) {
    Run r;
    r.move(10);
    const unsigned before = r.f.frames;
    r.feed(0.120, 7);    // held
    CHECK_EQ(r.f.frames, before);
    r.feed(0.016);       // follows within 34 ms
    CHECK_EQ(r.real, 1u);
    CHECK_EQ(r.lastTag, 7ull);
    CHECK_EQ(r.f.frames, before + 2);
    CHECK(r.f.worst > 0.119);
    CHECK(r.s.moving);
    CHECK_EQ(r.f.tails, 0u);
}

TEST(frame_score_follow_threshold) {
    Run a;
    a.move(10);
    a.feed(0.080);
    a.feed(0.034);
    CHECK_EQ(a.real, 1u);
    Run b;
    b.move(10);
    b.feed(0.080);
    b.feed(0.035);
    CHECK_EQ(b.tail, 1u);
    CHECK(!b.s.moving);
}

TEST(frame_score_tail_then_new_animation) {
    Run r;
    r.move(10);
    r.feed(0.230);
    r.feed(0.600);   // pause
    r.move(10);
    CHECK_EQ(r.tail, 1u);
    CHECK_EQ(r.real, 0u);
    CHECK_EQ(r.f.frames, 7u + 7u);   // the first three frames of each run start the movement; the tail itself is not scored
}

TEST(frame_score_ticks_left_out) {
    Run r;
    r.move(10);
    const unsigned before = r.f.frames;
    r.feed(0.100);
    r.feed(0.100);
    r.feed(0.0995);
    CHECK_EQ(r.f.frames, before);
    CHECK_EQ(r.f.tails, 0u);
    CHECK(r.s.moving);
}

TEST(frame_score_slow_frame_when_not_moving_is_nothing) {
    Run r;
    r.feed(0.120);
    r.feed(0.016);
    CHECK_EQ(r.f.frames, 0u);
    CHECK_EQ(r.f.tails, 0u);
}

TEST(frame_score_view_flushes_held) {
    Run r;
    r.move(10);
    r.feed(0.200);
    fs_figure v = fs_view(&r.f, &r.s);
    CHECK_EQ(v.tails, 1u);
    CHECK_EQ(r.f.tails, 0u);   // the state is untouched
    r.feed(0.010);
    CHECK_EQ(r.real, 1u);
}

TEST(frame_score_idle_gap) {
    CHECK(fs_idle_gap(0, 0, 0.5, 230));
    CHECK(fs_idle_gap(0, 1, 3.0, 230));
    CHECK(!fs_idle_gap(1, 1, 0.5, 230));
    CHECK(!fs_idle_gap(0, 2, 0.5, 230));
    CHECK(!fs_idle_gap(0, 1, 40.0, 230));
}
