/*
 * What the DSP's accelerometer and gyroscope events become for Darwin (drivers/board/sensors_see_hid.h), as it is: the frame
 * and the units (m/s^2 on Android's axes, the reaction to gravity, in; milli-g of gravity and milli-rad/s on an iPhone's axes out),
 * checked against what an Android phone and an iPhone are known to read held each way up and through the orientation detector
 * the kernel really uses (board/orientation_core.h); the gyroscope's rates and the way a turn reads; which of the 50 samples a
 * second are put out, which carry the gyroscope's rates and which do not; the flip mask and the gyroscope it refuses; and what a
 * sample that is not a reading (a float that is not a number, too few floats, absurd values) does -- nothing.
 *
 *   sensors_see_hid_test SCENARIO
 */
#include "fakekernel.h"
#include "board/sensors_see_hid.h"
#include "board/orientation_core.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint32_t
bits_of(float f)
{
	uint32_t b;

	memcpy(&b, &f, 4);
	return b;
}

static struct see_sample
triple(float x, float y, float z)
{
	struct see_sample s;

	memset(&s, 0, sizeof(s));
	s.bits[0] = bits_of(x);
	s.bits[1] = bits_of(y);
	s.bits[2] = bits_of(z);
	s.count = 3;
	s.status = 3;
	return s;
}

/* what the state under test was given */
static struct {
	unsigned pushed, published, rated;
	int32_t mg[3], rate[3];
	bool last_published, last_rated;
	struct orient_detector detector;
	int orientation;
} got;

static void
take(__unused void *context, const int32_t mg[3], const int32_t *rate, bool publish)
{
	got.pushed++;
	got.last_published = publish;
	got.last_rated = rate != NULL;
	if (publish) {
		got.published++;
		got.rated += rate != NULL;
		for (unsigned i = 0; i < 3; i++) {
			got.mg[i] = mg[i];
			got.rate[i] = rate != NULL ? rate[i] : 0;
		}
	}
	got.orientation = orient_update(&got.detector, mg[0], mg[1], mg[2]);
}

static void
fresh(struct see_hid *h, uint32_t interval_ms, uint32_t flip)
{
	memset(&got, 0, sizeof(got));
	orient_reset(&got.detector);
	see_hid_init(h, interval_ms, flip, take, NULL);
}

#define G       9.80665f

/* a phone held still one way up for a second, 50 samples: the orientation Darwin ends up with */
static int
held(float x, float y, float z, int32_t out[3])
{
	struct see_hid h;
	struct see_sample s = triple(x, y, z);

	fresh(&h, 100, 0);
	for (unsigned i = 0; i < 50; i++) {
		see_hid_sample(&h, 0, &s, 1000000ull + i * 20000ull);
	}
	for (unsigned i = 0; i < 3; i++) {
		out[i] = got.mg[i];
	}
	return got.orientation;
}

/*
 * An Android phone reads the reaction to gravity: face up (0, 0, +g), upright in portrait (0, +g, 0), on its left edge (+g, 0,
 * 0), on its right edge (-g, 0, 0), upside down (0, -g, 0), face down (0, 0, -g). An iPhone's CoreMotion reads gravity, the other
 * way: face up z = -1, portrait y = -1, UIDeviceOrientationLandscapeLeft (the phone turned counter-clockwise: its left edge
 * down) x = -1, LandscapeRight x = +1, upside down y = +1, face down z = +1. The detector's names for them are UIKit's.
 */
static void
frame(void)
{
	static const struct {
		const char *what;
		float v[3];
		int32_t mg[3];
		int orientation;
	} cases[] = {
		{ "face up", { 0, 0, G }, { 0, 0, -1000 }, ORIENT_FACE_UP },
		{ "portrait", { 0, G, 0 }, { 0, -1000, 0 }, ORIENT_PORTRAIT },
		{ "left edge down (landscape left)", { G, 0, 0 }, { -1000, 0, 0 }, ORIENT_LANDSCAPE_LEFT },
		{ "right edge down (landscape right)", { -G, 0, 0 }, { 1000, 0, 0 }, ORIENT_LANDSCAPE_RIGHT },
		{ "upside down", { 0, -G, 0 }, { 0, 1000, 0 }, ORIENT_PORTRAIT_UPSIDE_DOWN },
		{ "face down", { 0, 0, -G }, { 0, 0, 1000 }, ORIENT_FACE_DOWN },
		/* the first run's own reading (logs/235405-run.log: a phone face up on a desk, 9.554 9.794 9.981 in z over the first events) */
		{ "the phone on the desk", { -0.088f, 0.099f, 9.961f }, { 9, -10, -1016 }, ORIENT_FACE_UP },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int32_t mg[3];
		int o = held(cases[i].v[0], cases[i].v[1], cases[i].v[2], mg);

		CHECK(abs(mg[0] - cases[i].mg[0]) <= 1 && abs(mg[1] - cases[i].mg[1]) <= 1 && abs(mg[2] - cases[i].mg[2]) <= 1,
		    "%s: %d %d %d, wanted %d %d %d", cases[i].what, mg[0], mg[1], mg[2], cases[i].mg[0], cases[i].mg[1], cases[i].mg[2]);
		CHECK(o == cases[i].orientation, "%s: orientation %d, wanted %d", cases[i].what, o, cases[i].orientation);
	}
}

/* turned from portrait to landscape and back, at 50 samples a second: settles within a second, no flapping through face up */
static void
turning(void)
{
	struct see_hid h;
	uint64_t t = 1000000;
	int seen[8] = { 0 };
	unsigned flaps = 0;
	int last = 0;
	struct see_sample portrait = triple(0, G, 0), landscape = triple(G, 0, 0);

	fresh(&h, 100, 0);
	for (unsigned i = 0; i < 100; i++, t += 20000) {
		see_hid_sample(&h, 0, &portrait, t);
	}
	CHECK(got.orientation == ORIENT_PORTRAIT, "portrait: %d", got.orientation);
	for (unsigned i = 0; i < 50; i++, t += 20000) {
		see_hid_sample(&h, 0, &landscape, t);
		seen[got.orientation]++;
		flaps += got.orientation != last && last != 0;
		last = got.orientation;
	}
	CHECK(got.orientation == ORIENT_LANDSCAPE_LEFT, "landscape left within a second: %d", got.orientation);
	CHECK(seen[ORIENT_FACE_UP] == 0 && seen[ORIENT_FACE_DOWN] == 0 && flaps <= 1, "no stop at face up or down on the way: %d %d, %u changes",
	    seen[ORIENT_FACE_UP], seen[ORIENT_FACE_DOWN], flaps);
}

/* the gyroscope: the same numbers in rad/s as milli-rad/s, signs kept, a turn to the left of a phone lying face up reads +z */
static void
gyro(void)
{
	struct see_hid h;
	struct see_sample accel = triple(0, 0, G), g = triple(0.1f, -0.2f, 0.3f);

	fresh(&h, 100, 0);
	CHECK(h.gyro_ok && h.gyro_mount.sign[0] == 1 && h.gyro_mount.sign[1] == 1 && h.gyro_mount.sign[2] == 1,
	    "the gyroscope's mount is the identity: %d %d %d", h.gyro_mount.sign[0], h.gyro_mount.sign[1], h.gyro_mount.sign[2]);
	CHECK(h.accel_mount.sign[0] == -1 && h.accel_mount.sign[1] == -1 && h.accel_mount.sign[2] == -1, "and the accelerometer's every sign turned");
	see_hid_sample(&h, 1, &g, 1000000);
	CHECK(h.have_rate && got.pushed == 0, "the rates are kept for the next accelerometer sample, nothing given by themselves");
	see_hid_sample(&h, 0, &accel, 1010000);
	CHECK(got.published == 1 && got.rated == 1, "carried by the sample: %u %u", got.published, got.rated);
	CHECK(got.rate[0] == 100 && got.rate[1] == -200 && got.rate[2] == 300, "milli-rad/s: %d %d %d", got.rate[0], got.rate[1], got.rate[2]);
}

/* 50 samples a second in, one every `interval' out; the first at once; every one into the detector */
static void
thinning(void)
{
	static const uint32_t intervals[] = { 20, 50, 100, 250, 1000 };
	/* of 50 samples 20 ms apart (t = 0 ... 980 ms): one is put out at the first event at least the interval after the last put out, so a
	 * 50 ms interval gives one every 60 ms (0, 60, 120 ... 960: 17), a 250 ms one every 260 ms (0, 260, 520, 780: 4) */
	static const unsigned expected[] = { 50, 17, 10, 4, 1 };

	for (unsigned k = 0; k < sizeof(intervals) / sizeof(intervals[0]); k++) {
		struct see_hid h;
		struct see_sample s = triple(0, 0, G);

		fresh(&h, intervals[k], 0);
		for (unsigned i = 0; i < 50; i++) {
			see_hid_sample(&h, 0, &s, 5000000ull + i * 20000ull);
			CHECK(i != 0 || got.last_published, "the first is put out at once (interval %u ms)", intervals[k]);
		}
		CHECK(got.pushed == 50, "all 50 reach the detector (interval %u): %u", intervals[k], got.pushed);
		CHECK(got.published == expected[k], "interval %u ms: %u put out, wanted %u", intervals[k], got.published, expected[k]);
	}
	{
		struct see_hid h;

		see_hid_init(&h, 1, 0, take, NULL);
		CHECK(h.interval_us == SEE_HID_MS_MIN * 1000, "an interval below the least is the least: %u", h.interval_us);
		see_hid_init(&h, 1000000, 0, take, NULL);
		CHECK(h.interval_us == SEE_HID_MS_MAX * 1000, "and above the most is the most: %u", h.interval_us);
		see_hid_init(&h, 0, 0, take, NULL);
		CHECK(h.interval_us == SEE_HID_MS_MIN * 1000, "0 is the least too: %u", h.interval_us);
	}
	/* a clock that stands still (two events with the same time) puts out one, not two */
	{
		struct see_hid h;
		struct see_sample s = triple(0, 0, G);

		fresh(&h, 100, 0);
		see_hid_sample(&h, 0, &s, 7000000);
		see_hid_sample(&h, 0, &s, 7000000);
		CHECK(got.published == 1 && got.pushed == 2, "same time: %u put out, %u pushed", got.published, got.pushed);
	}
}

/* which samples carry rates: fresh ones only, none before the first gyroscope sample, none when it has stopped */
static void
pairing(void)
{
	struct see_hid h;
	struct see_sample a = triple(0, 0, G), g = triple(0.01f, 0.02f, 0.03f);
	uint64_t t = 2000000;

	fresh(&h, 100, 0);
	see_hid_sample(&h, 0, &a, t);
	CHECK(got.published == 1 && got.rated == 0, "no gyroscope yet: no rates");
	see_hid_sample(&h, 1, &g, t + 30000);
	see_hid_sample(&h, 0, &a, t + 100000);
	CHECK(got.published == 2 && got.rated == 1 && got.rate[2] == 30, "a fresh gyroscope sample is attached: %u %d", got.rated, got.rate[2]);
	/* the gyroscope goes quiet: the last rates (taken at t + 30 ms) are carried for SEE_HID_RATE_FRESH_US and then not any more */
	see_hid_sample(&h, 0, &a, t + 30000 + SEE_HID_RATE_FRESH_US);
	CHECK(got.published == 3 && got.rated == 2, "still fresh at exactly the limit: %u rated of %u", got.rated, got.published);
	see_hid_sample(&h, 0, &a, t + 30000 + SEE_HID_RATE_FRESH_US + 100000);
	CHECK(got.published == 4 && got.rated == 2 && !got.last_rated, "stale: not attached (%u rated of %u)", got.rated, got.published);
	/* one tick past the limit */
	fresh(&h, 100, 0);
	see_hid_sample(&h, 1, &g, t);
	see_hid_sample(&h, 0, &a, t + SEE_HID_RATE_FRESH_US + 1);
	CHECK(got.published == 1 && got.rated == 0, "one microsecond past the limit: not attached");
	/* a sample that is not put out carries nothing, whatever the gyroscope says */
	see_hid_sample(&h, 1, &g, t + SEE_HID_RATE_FRESH_US + 5000);
	see_hid_sample(&h, 0, &a, t + SEE_HID_RATE_FRESH_US + 10000);
	CHECK(got.published == 1 && !got.last_published && !got.last_rated, "a sample that is only for the detector has no rates");
}

/* the flip mask, and the gyroscope refused when the mount is no longer a mirror */
static void
flipping(void)
{
	struct see_hid h;
	struct see_sample a = triple(1.0f, 2.0f, 3.0f), g = triple(0.1f, 0.2f, 0.3f);

	/* flip x: Darwin's x is +SEE's: +102 mg; but the mount is then a rotation, so no gyroscope */
	fresh(&h, 100, 1);
	see_hid_sample(&h, 1, &g, 100);
	see_hid_sample(&h, 0, &a, 200);
	CHECK(got.mg[0] == 102 && got.mg[1] == -204 && got.mg[2] == -306, "x flipped back: %d %d %d", got.mg[0], got.mg[1], got.mg[2]);
	CHECK(!h.gyro_ok && got.rated == 0 && !h.have_rate, "and no gyroscope (the mount is not a mirror)");
	/* two axes flipped: a mirror again */
	fresh(&h, 100, 3);
	see_hid_sample(&h, 1, &g, 100);
	see_hid_sample(&h, 0, &a, 200);
	CHECK(got.mg[0] == 102 && got.mg[1] == 204 && got.mg[2] == -306 && h.gyro_ok && got.rated == 1, "x and y flipped: %d %d %d, gyro %d", got.mg[0],
	    got.mg[1], got.mg[2], h.gyro_ok);
	CHECK(got.rate[0] == -100 && got.rate[1] == -200 && got.rate[2] == 300, "its rates through the same mount: %d %d %d", got.rate[0], got.rate[1],
	    got.rate[2]);
	/* all three: not a mirror (a rotation by nothing, flipped: the identity) */
	fresh(&h, 100, 7);
	CHECK(!h.gyro_ok && h.accel_mount.sign[0] == 1 && h.accel_mount.sign[2] == 1, "all flipped: the identity, no gyroscope");
	/* bits past the three are not looked at */
	fresh(&h, 100, 0xfffffff8);
	CHECK(h.accel_mount.sign[0] == -1 && h.accel_mount.sign[1] == -1 && h.accel_mount.sign[2] == -1, "no flip from other bits");
}

/* what is not a reading */
static void
not_a_reading(void)
{
	struct see_hid h;
	struct see_sample s = triple(0, 0, G);
	static const float bad[] = { 1e30f, -1e30f };

	fresh(&h, 100, 0);
	s.bits[2] = 0x7fc00000;                         /* NaN: refused (not a plausible 0 put out) */
	see_hid_sample(&h, 0, &s, 1000);
	CHECK(h.rejected == 1 && got.pushed == 0, "a NaN is refused: %u %u", h.rejected, got.pushed);
	s.bits[2] = 0x7f800000;                         /* +infinity: past the limit */
	see_hid_sample(&h, 0, &s, 2000);
	CHECK(h.rejected == 2 && got.pushed == 0, "an infinity is refused: %u %u", h.rejected, got.pushed);
	for (unsigned i = 0; i < 2; i++) {
		s = triple(0, 0, bad[i]);
		see_hid_sample(&h, 0, &s, 3000 + i);
	}
	CHECK(h.rejected == 4 && got.pushed == 0, "so are the huge: %u", h.rejected);
	s = triple(0, 0, G);
	s.count = 2;
	see_hid_sample(&h, 0, &s, 4000);
	s.count = 0;
	see_hid_sample(&h, 0, &s, 4001);
	CHECK(h.rejected == 6 && got.pushed == 0, "too few floats: %u", h.rejected);
	s = triple(0, 0, G);
	s.count = 5;                                    /* more than three (a batch of values): the first three are the reading */
	see_hid_sample(&h, 0, &s, 5000000);
	CHECK(got.pushed == 1 && got.mg[2] == -1000, "more floats than three: the first three");
	/* the other sensors (and an absurd slot) are not for this */
	see_hid_sample(&h, 2, &s, 6000);
	see_hid_sample(&h, 15, &s, 6001);
	see_hid_sample(&h, 4000000000u, &s, 6002);
	CHECK(got.pushed == 1 && h.gyro_events == 0, "other slots are let go of");
	/* a gyroscope sample that is absurd does not replace good rates */
	{
		struct see_sample good = triple(0.1f, 0.1f, 0.1f), awful = triple(1e9f, 0, 0);

		see_hid_sample(&h, 1, &good, 7000);
		see_hid_sample(&h, 1, &awful, 7001);
		CHECK(h.rate[0] == 100 && h.rejected == 7, "the rates kept: %d, %u refused", h.rate[0], h.rejected);
	}
}

/* any bits at all: nothing outside what it promises, whatever the DSP says */
static void
fuzz(void)
{
	struct see_hid h;
	uint32_t seed = 12345;

	fresh(&h, 20, 0);
	for (unsigned i = 0; i < 200000; i++) {
		struct see_sample s;

		memset(&s, 0, sizeof(s));
		seed = seed * 1664525u + 1013904223u;
		s.count = seed >> 29;
		for (unsigned k = 0; k < SEE_FLOATS_MAX; k++) {
			seed = seed * 1664525u + 1013904223u;
			s.bits[k] = seed;
		}
		see_hid_sample(&h, (seed >> 7) & 3, &s, (uint64_t)i * 20000);
		if (got.published != 0) {
			for (unsigned k = 0; k < 3; k++) {
				CHECK(abs(got.mg[k]) <= SEE_HID_LIMIT && abs(got.rate[k]) <= SEE_HID_LIMIT, "in bounds: %d %d", got.mg[k], got.rate[k]);
			}
		}
		if (failures) {
			return;
		}
	}
	CHECK(h.accel_events + h.gyro_events > 0 && got.pushed > 0, "something got through");
}

/* the light, proximity and magnetic sensors (see_env): what they say, and what is put out */
static struct { unsigned als, prox, mag, near, first; uint32_t mlx; int32_t nt[3]; } env_got;

static void env_als_take(__unused void *c, uint32_t mlx) { env_got.als++; env_got.mlx = mlx; }
static void env_prox_take(__unused void *c, bool near, bool first) { env_got.prox++; env_got.near = near; env_got.first = first; }
static void env_mag_take(__unused void *c, const int32_t nt[3]) { env_got.mag++; memcpy(env_got.nt, nt, sizeof(env_got.nt)); }

static struct see_sample
single(float v)
{
	struct see_sample s;

	memset(&s, 0, sizeof(s));
	s.bits[0] = bits_of(v);
	s.count = 1;
	s.status = -1;
	s.enum1 = -1;
	return s;
}

static void
environment(void)
{
	struct see_env e;
	struct see_sample s;
	uint8_t pb[4] = { 0x08, 0x01, 0x10, 0x2a };
	uint8_t message[128];

	memset(&env_got, 0, sizeof(env_got));
	see_env_init(&e, SEE_ENV_ALS | SEE_ENV_PROX | SEE_ENV_MAG, 100, 0, env_als_take, env_prox_take, env_mag_take, NULL);
	s = single(123.456f);
	see_env_sample(&e, 3, &s, 0);
	CHECK(env_got.als == 1 && env_got.mlx == 123456, "light in thousandths of a lux: %u", env_got.mlx);
	s = single(-3.0f);
	see_env_sample(&e, 3, &s, 0);
	CHECK(env_got.mlx == 0, "a negative light is 0: %u", env_got.mlx);
	s.bits[0] = 0x7fc00000u;
	see_env_sample(&e, 3, &s, 0);
	CHECK(env_got.als == 2 && e.rejected == 1, "a NaN is refused");
	/* proximity, 1025 style (floats), then 769 style (a varint) */
	s = single(1.0f);
	see_env_sample(&e, 4, &s, 0);
	CHECK(env_got.prox == 1 && env_got.near && env_got.first, "first reading near");
	see_env_sample(&e, 4, &s, 0);
	CHECK(env_got.prox == 1, "the same reading again is not a change");
	s = single(0.0f);
	see_env_sample(&e, 4, &s, 0);
	CHECK(env_got.prox == 2 && !env_got.near && !env_got.first, "far");
	CHECK(see_parse_sample(pb, 4, &s) && s.enum1 == 1 && s.status == 42 && s.count == 0, "769: near as a varint, the reading");
	see_env_sample(&e, 4, &s, 0);
	CHECK(env_got.prox == 3 && env_got.near, "769 near: %u", env_got.prox);
	/* the magnetometer: the field is not gravity's reaction, so the axes are the phone's with no sign turned */
	{
		struct see_sample m = triple(20.5f, -10.0f, 40.25f);

		see_env_sample(&e, 2, &m, 1000000);
		CHECK(env_got.mag == 1 && env_got.nt[0] == 20500 && env_got.nt[1] == -10000 && env_got.nt[2] == 40250, "nT: %d %d %d",
		    env_got.nt[0], env_got.nt[1], env_got.nt[2]);
		see_env_sample(&e, 2, &m, 1050000);
		CHECK(env_got.mag == 1, "thinned to one in 100 ms");
		see_env_sample(&e, 2, &m, 1100000);
		CHECK(env_got.mag == 2, "the next one after 100 ms");
		m = triple(5000.0f, 0, 0);
		see_env_sample(&e, 2, &m, 9000000);
		CHECK(env_got.mag == 2 && e.rejected == 2, "past 4000 uT is refused");
	}
	/* the calibrated magnetometer (slot 16) takes over from the raw one once it speaks */
	see_env_init(&e, SEE_ENV_MAG, 100, 0, env_als_take, env_prox_take, env_mag_take, NULL);
	e.prefer_cal = true;
	env_got.mag = 0;
	{
		struct see_sample m = triple(1.0f, 2.0f, 3.0f), c = triple(10.0f, 20.0f, 30.0f);

		see_env_sample(&e, 2, &m, 1000000);
		CHECK(env_got.mag == 1 && env_got.nt[0] == 1000, "raw until the calibrated one speaks");
		see_env_sample(&e, 16, &c, 2000000);
		CHECK(env_got.mag == 2 && env_got.nt[0] == 10000, "then the calibrated");
		see_env_sample(&e, 2, &m, 3000000);
		CHECK(env_got.mag == 2, "and the raw is left out");
	}
	/* a mask that leaves a sensor out */
	see_env_init(&e, SEE_ENV_MAG, 100, 0, env_als_take, env_prox_take, env_mag_take, NULL);
	s = single(1.0f);
	see_env_sample(&e, 3, &s, 0);
	see_env_sample(&e, 4, &s, 0);
	CHECK(env_got.als == 2 && env_got.prox == 3, "light and proximity not wanted: let go of");
	/* the on-change start: a QMI request for message 514 with an empty request */
	CHECK(see_build_onchange_request(message, sizeof(message), 7, 0x1122334455667788ull, 0x99aabbccddeeff00ull) > 12, "514 is built");
	{
		struct see_qmi q;
		const uint8_t *v;
		uint16_t size;

		CHECK(see_qmi_parse(message, see_build_onchange_request(message, sizeof(message), 7, 1, 2), &q) && q.transaction == 7 &&
		    q.message == SEE_QMI_CLIENT_MSG && see_qmi_tlv(&q, 0x01, &v, &size) && size > 2, "a client message");
		/* the message id 514 is a fixed32 (field 2) inside the payload: 15 02 02 00 00 */
		CHECK(size > 2 && memmem(v + 2, size - 2, "\x15\x02\x02\x00\x00", 5) != NULL, "message id 514 in the request");
	}
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} scenarios[] = {
		{ "frame", frame }, { "turning", turning }, { "gyro", gyro }, { "thinning", thinning }, { "pairing", pairing },
		{ "flipping", flipping }, { "environment", environment }, { "not_a_reading", not_a_reading }, { "fuzz", fuzz },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
