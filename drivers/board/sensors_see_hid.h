/*
 * The DSP's sensor events (board/sensors_see.h) turned into what Darwin's motion state wants (board/imu.c, hw.sensors.*), apart
 * from any link or lock, so that the host test (workbench/sensors_see_hid_test.c) runs the same code the kernel does:
 * the frame, the units, the pairing of the gyroscope's rates with the accelerometer's samples, and how many samples are put out.
 *
 * What the DSP says, and what Darwin wants:
 *
 *   SEE's accelerometer (sns_std_sensor_event, 3 floats) is in m/s^2 on Android's axes of the phone: +x out of the right edge, +y
 *     out of the top, +z out of the screen, and what it measures is the reaction to gravity, so a phone face up on a table reads
 *     (0, 0, +9.81). The DSP has already turned the chip's own axes onto the phone's: the board's sensor configuration
 *     (firmware/davinci/dsp/vendor/etc/sensors/config/sm6150_icm4x6xx_0.json, ".orient": x +x, y -y, z -z -- the chip sits
 *     flipped on the board) is applied inside the ICM-4x6xx driver, which is why a phone face up reads +z at all (the first
 *     run's log: 0.0 0.0 +9.8, logs/235405-run.log).
 *   Darwin's (CoreMotion's acceleration and the HID accelerometer event's x, y and z, in g) are on the same axes of the phone
 *     but are gravity itself, not its reaction: a phone face up on a table reads (0, 0, -1), upright (portrait) (0, -1, 0),
 *     on its right edge (landscape right: home button on the left) (+1, 0, 0). (board/orientation_core.h has the table.)
 *   So the accelerometer's mount is the identity with every sign turned: Darwin = -SEE, in milli-g (1 m/s^2 = 101.97162 milli-g).
 *   The gyroscope is a rate, not a force: SEE's (rad/s, right-handed about the same axes) and Darwin's (CoreMotion's
 *     rotationRate, the HID gyro event: rad/s, counter-clockwise about an axis seen from its + end is positive) are the same
 *     numbers, so its mount is the accelerometer's with the signs turned back (sensor_axes_core.h: sensor_gyro_mount(), which
 *     also checks the accelerometer's mount is a mirror, as a right-handed chip's is) -- the identity -- and the unit is
 *     milli-rad/s (what hw.sensors.sample and hid_gyro.h say).
 *
 * adsp_see_hid_flip=MASK (a bit each for x, y and z) turns a sign of the accelerometer's mount back, for a first run
 * on a phone whose x or y sign is found the wrong way round (the config says it is applied; a tilt on the phone proves it). With
 * a mask that makes the accelerometer's mount no longer a mirror, the gyroscope is not given (its signs could not be told).
 *
 * How many samples are put out: the DSP streams 50 a second, which is more than Darwin's side takes -- backboardd's library looks
 * at the kernel's latest sample every MOTION_LOOK_MS (50 ms) and sends each new one, and the whole round trip through
 * hw.sensors.sample, a sysctl read, costs on each look. Every sample feeds the orientation detector (its low-pass is made for
 * 50 a second); one in every `interval' microseconds (adsp_see_hid_ms, default 100) is put out as well, with the
 * gyroscope's latest rates if they are not older than SEE_HID_RATE_FRESH_US. Counting, and never waiting.
 */
#ifndef HAKIOS_SENSORS_SEE_HID_H
#define HAKIOS_SENSORS_SEE_HID_H

#include "sensors_see.h"
#include "sensor_axes_core.h"

#define SEE_HID_MS_DEFAULT      100u            /* between two samples put out: 10 a second, what imu.c's chip gives too */
#define SEE_HID_MS_MIN          20u             /* ... never closer than 50 a second */
#define SEE_HID_MS_MAX          1000u
#define SEE_HID_RATE_FRESH_US   250000u         /* a gyroscope sample older than this is not attached to an accelerometer sample */
#define SEE_HID_LIMIT           200000          /* a reading past 200 g, or 200 rad/s, is a corrupt one (an ICM-4x6xx: +-16 g, +-35 rad/s) */

struct see_hid {
	struct sensor_mount accel_mount;        /* SEE's phone frame, m/s^2 reaction, -> Darwin's axes, gravity (milli-g) */
	struct sensor_mount gyro_mount;         /* ... the gyroscope's */
	bool gyro_ok;                           /* the gyroscope's mount could be told from the accelerometer's */
	uint32_t interval_us;
	bool published;                         /* a sample has been put out ... */
	uint64_t published_us;                  /* ... at this time */
	bool have_rate;
	int32_t rate[3];                        /* the latest gyroscope sample's rates, milli-rad/s, on Darwin's axes ... */
	uint64_t rate_us;                       /* ... taken at this time */
	uint32_t accel_events, gyro_events, put_out, rejected, rates_attached;
	/* the way into the motion state: SAMPLE is mg (+ rate, or NULL) on Darwin's axes; PUBLISH says put it out, not only detect */
	void (*push)(void *context, const int32_t mg[3], const int32_t *rate, bool publish);
	void *context;
};

static inline void
see_hid_init(struct see_hid *h, uint32_t interval_ms, uint32_t flip_mask,
    void (*push)(void *, const int32_t[3], const int32_t *, bool), void *context)
{
	bzero(h, sizeof(*h));
	for (unsigned i = 0; i < 3; i++) {
		h->accel_mount.axis[i] = (uint8_t)i;
		h->accel_mount.sign[i] = (flip_mask >> i & 1) != 0 ? 1 : -1;     /* (Darwin = -SEE; a flipped bit: +SEE) */
	}
	h->gyro_ok = sensor_gyro_mount(&h->accel_mount, &h->gyro_mount);
	interval_ms = interval_ms < SEE_HID_MS_MIN ? SEE_HID_MS_MIN : interval_ms > SEE_HID_MS_MAX ? SEE_HID_MS_MAX : interval_ms;
	h->interval_us = interval_ms * 1000u;
	h->push = push;
	h->context = context;
}

/* The three floats of a sample (bits) as integers in a unit: SCALE_Q16 is see_f32_scaled()'s. False if one is missing, not a number or absurd. */
static inline bool
see_hid_triple(const struct see_sample *s, uint32_t scale_q16, struct sensor_sample *out)
{
	if (s->count < 3) {
		return false;
	}
	for (unsigned i = 0; i < 3; i++) {
		int32_t v = see_f32_scaled(s->bits[i], scale_q16);

		/* (a NaN or an infinity is refused: see_f32_scaled() would make a NaN a plausible 0) */
		if ((s->bits[i] >> 23 & 0xff) == 0xff || v > SEE_HID_LIMIT || v < -SEE_HID_LIMIT) {
			return false;
		}
		out->v[i] = v;
	}
	return true;
}

/*
 * One sensor event: SLOT is the see_client's (0 accelerometer, 1 gyroscope; others are not for this), NOW_US the caller's clock in
 * microseconds. The accelerometer's goes into the motion state (and out, if it is time); the gyroscope's is kept for the next.
 */
static inline void
see_hid_sample(struct see_hid *h, unsigned slot, const struct see_sample *s, uint64_t now_us)
{
	struct sensor_sample raw, darwin;
	static const struct sensor_scale unit = { 1, 1 };

	if (slot == 0) {
		bool put;
		int32_t mg[3];

		h->accel_events++;
		if (!see_hid_triple(s, SEE_MG_PER_MS2_Q16, &raw)) {
			h->rejected++;
			return;
		}
		darwin = sensor_to_darwin(&h->accel_mount, &unit, raw);
		for (unsigned i = 0; i < 3; i++) {
			mg[i] = darwin.v[i];
		}
		put = !h->published || now_us - h->published_us >= h->interval_us;
		if (put) {
			bool rated = h->gyro_ok && h->have_rate && now_us - h->rate_us <= SEE_HID_RATE_FRESH_US;

			h->published = true;
			h->published_us = now_us;
			h->put_out++;
			h->rates_attached += rated;
			h->push(h->context, mg, rated ? h->rate : NULL, true);
		} else {
			h->push(h->context, mg, NULL, false);
		}
	} else if (slot == 1) {
		h->gyro_events++;
		if (!h->gyro_ok) {
			return;
		}
		if (!see_hid_triple(s, SEE_MILLI_Q16, &raw)) {
			h->rejected++;
			return;
		}
		darwin = sensor_to_darwin(&h->gyro_mount, &unit, raw);
		for (unsigned i = 0; i < 3; i++) {
			h->rate[i] = darwin.v[i];
		}
		h->rate_us = now_us;
		h->have_rate = true;
	}
}

/*
 * The other three sensors, on change or slow: the light sensor (SEE "ambient_light", slot 3), the proximity sensor (slot 4) and the
 * magnetometer (slot 2). What they say, and what is made of it:
 *
 *   light      sns_std_sensor_event, the first float the illuminance in lux: put out as thousandths of a lux, never below 0, for
 *              backlight.c's hakios_als_report(), which turns it into the panel's level when bl_auto is on
 *   proximity  an event of the on-change stream: 1025 (the floats, the first 1.0 near and 0.0 far) or 769 {1 near (1) or far (0),
 *              2 the raw reading}; put out when it differs from the last (the first one always)
 *   magnetic   three floats, micro-tesla, on the phone's axes -- x out of the right edge, y out of the top, z out of the screen
 *              -- which are Darwin's too (a field is a field: not gravity's reaction, so no sign to turn), through the same
 *              mount as the gyroscope's (the accelerometer's with its signs turned back; adsp_see_hid_flip applies); in
 *              nano-tesla, one in every `interval' microseconds. A reading past 4000 uT, or not a number, is refused.
 */
#define SEE_ENV_ALS             1u
#define SEE_ENV_PROX            2u
#define SEE_ENV_MAG             4u
#define SEE_ENV_MAG_LIMIT       4000000         /* nano-tesla: past this a reading is corrupt (a chip's range is +-2000 uT) */

struct see_env {
	uint32_t mask;                          /* SEE_ENV_* wanted */
	struct sensor_mount mount;              /* the magnetometer's (gyroscope's rule) */
	uint32_t interval_us;                   /* between two magnetometer samples put out */
	bool mag_published, prox_known, prox_near;
	bool prefer_cal;                        /* after see_env_init(): the calibrated magnetometer (slot 16) is used once it speaks, the raw one (2) until then */
	bool cal_seen;
	uint64_t mag_us;
	uint32_t als_events, prox_events, prox_changes, mag_events, mag_put_out, rejected;
	void (*als)(void *context, uint32_t millilux);
	void (*prox)(void *context, bool near, bool first);
	void (*mag)(void *context, const int32_t nano_tesla[3]);
	void *context;
};

static inline void
see_env_init(struct see_env *e, uint32_t mask, uint32_t interval_ms, uint32_t flip_mask,
    void (*als)(void *, uint32_t), void (*prox)(void *, bool, bool), void (*mag)(void *, const int32_t[3]), void *context)
{
	struct sensor_mount accel;

	bzero(e, sizeof(*e));
	for (unsigned i = 0; i < 3; i++) {
		accel.axis[i] = (uint8_t)i;
		accel.sign[i] = (flip_mask >> i & 1) != 0 ? 1 : -1;
		e->mount.axis[i] = (uint8_t)i;
		e->mount.sign[i] = 1;
	}
	if (!sensor_gyro_mount(&accel, &e->mount)) {
		for (unsigned i = 0; i < 3; i++) {
			e->mount.axis[i] = (uint8_t)i;
			e->mount.sign[i] = 1;
		}
	}
	interval_ms = interval_ms < SEE_HID_MS_MIN ? SEE_HID_MS_MIN : interval_ms > SEE_HID_MS_MAX ? SEE_HID_MS_MAX : interval_ms;
	e->interval_us = interval_ms * 1000u;
	e->mask = mask;
	e->als = als;
	e->prox = prox;
	e->mag = mag;
	e->context = context;
}

/* True if the float's bits are a number a sensor could have said (not a NaN or an infinity). */
static inline bool
see_env_finite(uint32_t bits)
{
	return (bits >> 23 & 0xff) != 0xff;
}

/* One event of slot 2, 3 or 4 (the see_client's; others are not for this). NOW_US the caller's clock, microseconds. */
static inline void
see_env_sample(struct see_env *e, unsigned slot, const struct see_sample *s, uint64_t now_us)
{
	if ((slot == 3 || slot == 17) && (e->mask & SEE_ENV_ALS) != 0) {
		int32_t mlx;

		e->als_events++;
		if (s->count < 1 || !see_env_finite(s->bits[0])) {
			e->rejected++;
			return;
		}
		mlx = see_f32_scaled(s->bits[0], SEE_MILLI_Q16);
		e->als(e->context, mlx < 0 ? 0 : (uint32_t)mlx);
	} else if (slot == 4 && (e->mask & SEE_ENV_PROX) != 0) {
		bool near, first = !e->prox_known;

		e->prox_events++;
		if (s->enum1 >= 0) {                    /* 769: {1 near (1) or far (0)} */
			near = s->enum1 == 1;
		} else if (s->count >= 1 && see_env_finite(s->bits[0])) {       /* 1025: the first float, 1.0 near, 0.0 far */
			near = see_f32_scaled(s->bits[0], SEE_MILLI_Q16) >= 500;
		} else {
			e->rejected++;
			return;
		}
		if (first || near != e->prox_near) {
			e->prox_known = true;
			e->prox_near = near;
			e->prox_changes++;
			e->prox(e->context, near, first);
		}
	} else if ((slot == 2 || slot == 16) && (e->mask & SEE_ENV_MAG) != 0) {
		struct sensor_sample raw, darwin;
		static const struct sensor_scale unit = { 1, 1 };
		int32_t nt[3];

		if (slot == 16) {
			e->cal_seen = true;
		} else if (e->prefer_cal && e->cal_seen) {
			return;         /* (the calibrated one speaks: the raw is left out) */
		}
		e->mag_events++;
		if (s->count < 3) {
			e->rejected++;
			return;
		}
		for (unsigned i = 0; i < 3; i++) {
			int32_t v = see_f32_scaled(s->bits[i], SEE_MILLI_Q16);      /* uT -> nT */

			if (!see_env_finite(s->bits[i]) || v > SEE_ENV_MAG_LIMIT || v < -SEE_ENV_MAG_LIMIT) {
				e->rejected++;
				return;
			}
			raw.v[i] = v;
		}
		if (e->mag_published && now_us - e->mag_us < e->interval_us) {
			return;
		}
		darwin = sensor_to_darwin(&e->mount, &unit, raw);
		for (unsigned i = 0; i < 3; i++) {
			nt[i] = darwin.v[i];
		}
		e->mag_published = true;
		e->mag_us = now_us;
		e->mag_put_out++;
		e->mag(e->context, nt);
	}
}

#endif /* HAKIOS_SENSORS_SEE_HID_H */
