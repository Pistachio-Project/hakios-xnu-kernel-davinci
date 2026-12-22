/*
 * Host tests of the magnetometer's hard-iron calibration (userland/userland/src/hid_sensors.h, between its
 * "magnetometer calibration (begin)" and "(end)" lines): workbench/run.sh cuts that block out unchanged into mag_cal.h,
 * so what is tested is what the service compiles. A synthetic field on a sphere, with an offset and noise, is fed one
 * sample at a time as the compass thread does.
 */
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int log_lines;
static void
say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	log_lines++;
}

#include "mag_cal.h"

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;

static double
rnd(void)                       /* [0, 1) */
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return (double)(rng_state >> 11) / 9007199254740992.0;
}

static void
unit(double u[3])               /* a random direction */
{
	double n = 0;

	do {
		for (int i = 0; i < 3; i++) {
			u[i] = 2.0 * rnd() - 1.0;
		}
		n = sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
	} while (n < 0.1 || n > 1.0);
	for (int i = 0; i < 3; i++) {
		u[i] /= n;
	}
}

static double
noise(double amplitude)         /* uniform, +-amplitude */
{
	return (2.0 * rnd() - 1.0) * amplitude;
}

/* A raw reading: the offset, plus the field (length r) in direction u, plus noise. */
static void
raw_sample(double v[3], const double offset[3], const double u[3], double r, double amplitude)
{
	for (int i = 0; i < 3; i++) {
		v[i] = offset[i] + r * u[i] + noise(amplitude);
	}
}

/* The davinci's first raw reading (logs/200740-run.log, -4893 19499 -206151 nT) is the offset's scale, in uT. */
static const double davinci_offset[3] = { -4.893, 19.499, -206.151 };

#define PI_RAD 3.14159265358979323846

/*
 * A turn about the diagonal (1,1,1): the field stays at half_angle from that axis, wobbling by wobble degrees. At 90 degrees the
 * points lie nearly in a plane, so the offset along its normal is unseen: a lock there would be a wrong offset. Passes if it does
 * not lock, or locks within 3 uT.
 */
static void
test_a_turn_about_a_diagonal_axis_does_not_lock_on_a_wrong_offset(double half_angle_deg, double wobble_deg)
{
	static const double a[3] = { 0.5773502692, 0.5773502692, 0.5773502692 };
	static const double e1[3] = { 0.7071067812, -0.7071067812, 0.0 };
	static const double e2[3] = { 0.4082482905, 0.4082482905, -0.8164965809 };      /* a x e1 */
	double v[3], u[3], worst = 0;
	int n;

	memset(&mag_cal, 0, sizeof(mag_cal));
	for (n = 0; n < 3000 && !mag_cal.locked; n++) {
		double phi = 2.0 * PI_RAD * rnd(), t = (half_angle_deg + noise(wobble_deg)) * PI_RAD / 180.0;

		for (int i = 0; i < 3; i++) {
			u[i] = cos(t) * a[i] + sin(t) * (cos(phi) * e1[i] + sin(phi) * e2[i]);
		}
		raw_sample(v, davinci_offset, u, 45.0, 0.3);
		mag_cal_apply(v);
	}
	for (int i = 0; i < 3 && mag_cal.locked; i++) {
		if (fabs(mag_cal.bias[i] - davinci_offset[i]) > worst) {
			worst = fabs(mag_cal.bias[i] - davinci_offset[i]);
		}
	}
	CHECK(!mag_cal.locked || worst < 3.0, "a turn of %.0f deg about (1,1,1) (wobble %.0f): locked after %d samples, %.1f uT off",
	    half_angle_deg, wobble_deg, n, worst);
	printf("  diagonal turn %.0f deg (wobble %.0f): %s after %d samples, worst offset error %.2f uT\n", half_angle_deg, wobble_deg,
	    mag_cal.locked ? "locked" : "no lock", n, worst);
}

static void
test_a_sphere_with_an_offset_and_noise_locks_on_the_offset(void)
{
	double v[3], u[3];
	int given_before_lock = 0, given_after_lock = 0, n = 0;
	double worst_norm_error = 0;

	memset(&mag_cal, 0, sizeof(mag_cal));
	for (n = 0; n < 2000 && !mag_cal.locked; n++) {
		unit(u);
		raw_sample(v, davinci_offset, u, 45.0, 0.3);
		if (mag_cal_apply(v) && !mag_cal.locked) {      /* given while the offset is still unknown */
			given_before_lock++;
		}
	}
	CHECK(mag_cal.locked, "a 45 uT sphere with noise locks within 2000 samples (took %d)", n);
	CHECK(given_before_lock == 0, "nothing is given before the lock: %d given", given_before_lock);
	for (int i = 0; i < 3; i++) {
		CHECK(fabs(mag_cal.bias[i] - davinci_offset[i]) < 0.5, "offset axis %d: %.3f, true %.3f", i, mag_cal.bias[i],
		    davinci_offset[i]);
	}
	CHECK(fabs(mag_cal.radius - 45.0) < 1.0, "field %.2f uT, true 45", mag_cal.radius);
	CHECK(mag_cal.rms < 1.0, "rms %.2f uT of a noise of 0.3", mag_cal.rms);
	for (int i = 0; i < 500; i++) {
		unit(u);
		raw_sample(v, davinci_offset, u, 45.0, 0.3);
		if (mag_cal_apply(v)) {
			double norm = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

			given_after_lock++;
			if (fabs(norm - 45.0) > worst_norm_error) {
				worst_norm_error = fabs(norm - 45.0);
			}
		}
	}
	CHECK(given_after_lock == 500, "every clean sample is given after the lock: %d of 500", given_after_lock);
	CHECK(worst_norm_error < 1.5, "corrected field magnitude is 45 uT within 1.5: worst off by %.2f", worst_norm_error);
	printf("  lock after %d samples, bias (%.2f %.2f %.2f) uT, radius %.2f, rms %.2f\n", n, mag_cal.bias[0],
	    mag_cal.bias[1], mag_cal.bias[2], mag_cal.radius, mag_cal.rms);
}

static void
test_too_little_rotation_never_locks(void)
{
	double v[3], base[3];

	memset(&mag_cal, 0, sizeof(mag_cal));
	unit(base);
	for (int i = 0; i < 400; i++) {
		double w[3];

		for (int k = 0; k < 3; k++) {
			w[k] = base[k] + noise(0.02);           /* a phone held nearly still: a cone of about 1 degree */
		}
		raw_sample(v, davinci_offset, w, 45.0, 0.3);
		CHECK(!mag_cal_apply(v), "sample %d of a still phone is not given", i);
	}
	CHECK(!mag_cal.locked, "a still phone does not lock");
}

static void
test_bad_samples_do_not_move_the_lock(void)
{
	double v[3], u[3];
	int count_before;

	memset(&mag_cal, 0, sizeof(mag_cal));
	v[0] = NAN; v[1] = 1; v[2] = 2;
	CHECK(!mag_cal_apply(v), "a NaN is not given");
	v[0] = 1; v[1] = INFINITY; v[2] = 2;
	CHECK(!mag_cal_apply(v), "an infinity is not given");
	CHECK(mag_cal.count == 0, "a bad sample is not taken as a point: %d", mag_cal.count);
	for (int i = 0; i < 2000 && !mag_cal.locked; i++) {
		unit(u);
		if (i % 40 == 3) {                              /* a spike far off the sphere, one in 40 */
			v[0] = 5000.0 * u[0]; v[1] = 5000.0 * u[1]; v[2] = 5000.0 * u[2];
		} else {
			raw_sample(v, davinci_offset, u, 45.0, 0.3);
		}
		mag_cal_apply(v);
	}
	CHECK(mag_cal.locked, "clean points among spikes still lock");
	for (int i = 0; i < 3; i++) {
		CHECK(fabs(mag_cal.bias[i] - davinci_offset[i]) < 1.0, "spikes do not move the offset: axis %d %.3f", i, mag_cal.bias[i]);
	}
	count_before = mag_cal.count;
	v[0] = davinci_offset[0] + 200.0; v[1] = davinci_offset[1]; v[2] = davinci_offset[2];
	CHECK(!mag_cal_apply(v), "after the lock, a reading 200 uT off the field (a magnet) is not given");
	CHECK(mag_cal.count == count_before, "after the lock no points are taken");
}

static void
test_a_repeated_point_is_not_taken_twice(void)
{
	double v[3] = { 10, 20, 30 };

	memset(&mag_cal, 0, sizeof(mag_cal));
	for (int i = 0; i < 50; i++) {
		mag_cal_apply(v);
	}
	CHECK(mag_cal.count == 1, "the same point 50 times is taken once: %d", mag_cal.count);
}

static void
test_a_weak_field_is_not_an_earth_field(void)
{
	double v[3], u[3];

	memset(&mag_cal, 0, sizeof(mag_cal));
	for (int i = 0; i < 1000; i++) {
		unit(u);
		raw_sample(v, davinci_offset, u, 10.0, 0.2);     /* a 10 uT sphere: a magnet or a fault, not Earth */
		mag_cal_apply(v);
	}
	CHECK(!mag_cal.locked, "a 10 uT sphere does not lock");
}

int
main(void)
{
	test_a_sphere_with_an_offset_and_noise_locks_on_the_offset();
	test_a_turn_about_a_diagonal_axis_does_not_lock_on_a_wrong_offset(90.0, 0.0);
	test_a_turn_about_a_diagonal_axis_does_not_lock_on_a_wrong_offset(90.0, 5.0);
	test_a_turn_about_a_diagonal_axis_does_not_lock_on_a_wrong_offset(60.0, 5.0);
	test_too_little_rotation_never_locks();
	test_bad_samples_do_not_move_the_lock();
	test_a_repeated_point_is_not_taken_twice();
	test_a_weak_field_is_not_an_earth_field();
	printf("compass_cal_test: %d checks, %d failures (%d lock lines)\n", checks, failures, log_lines);
	return failures != 0;
}
