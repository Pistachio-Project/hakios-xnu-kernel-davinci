/*
 * The proximity sensor and the magnetometer, given to Darwin the way an iPhone's sensor processor gives them: as HID services of
 * their own beside the accelerometer's and the gyroscope's (hid_motion.h, hid_gyro.h).
 *
 * The kernel has them from the sensor DSP (drivers/board/adsp.c, adsp_see_env) and says them in sysctls of hw.sensors:
 *   hw.sensors.prox      "NUMBER TIME NEAR"   the latest change of the proximity sensor (1 near, 0 far); hw.sensors.prox_hid is 1 while
 *                        the sensor is on
 *   hw.sensors.mag       "NUMBER TIME X Y Z"  the latest magnetometer sample, nano-tesla on Darwin's axes; hw.sensors.mag_hid likewise
 * (TIME is mach_absolute_time). The light sensor has no service: the kernel gives it to the backlight itself.
 *
 * The numbers, read out of the iOS 27 binaries of this image (llvm-objdump of rootfs/usr/libexec/backboardd and locationd):
 *   proximity  usage page 0xff00 (Apple's), usage 8: backboardd's BKHIDUISensorServiceMatchingWrapper matches the dictionary
 *              {DeviceUsagePage 65280, DeviceUsage 8} and its block logs "discrete prox" (backboardd, function at 0x1000392a4 and the block
 *              at 0x10003964c). Its events are type 14 (kIOHIDEventTypeProximity); BKHIDProximityEventProcessor reads field 0xe0000 (the
 *              detection mask: not 0 is "within proximity") with IOHIDEventGetIntegerValue. So near is a mask of 1 and far 0.
 *   compass    usage page 0xff0c, usage 4: locationd's code that logs "Setting compass update interval to %f" / "Compass for AOP started"
 *              adds a CLIoHidInterface device with the usage pair {0xff0c, 4} (locationd 0x100161ba4: mov w8,#0xff0c; w22=4). The events
 *              are type 21 (compass): locationd reads x, y, z as floats from the fields 0x150000, 0x150001, 0x150002 (0x10015a270). The unit
 *              is micro-tesla (what the DSP says and CoreMotion's magnetic field has), the axes the phone's: +x right, +y up, +z out of
 *              the screen.
 * That a given event is taken as made here (IOHIDEventCreateProximtyEvent for the first; the generic IOHIDEventCreate and
 * IOHIDEventSetFloatValue for the second, whose own maker is not known) is not yet seen on a phone.
 * With adsp_see_mag_fit=1 the compass gives no heading until its hard-iron offset is found by a sphere fit (the calibration block
 * below); without it the raw samples go out as before. The DSP's magnetometer axes are taken as the phone's (the DSP config's
 * .orient for the AK991x: UNCONFIRMED until a phone is turned north).
 *
 * Included after hid_gyro.h, whose service, feed and kernel-number helpers it uses; compiled with the input part by the workbench tests.
 */
#ifndef HAKIOS_HID_SENSORS_H
#define HAKIOS_HID_SENSORS_H

#define HID_USAGE_PROXIMITY             0x08
#define HID_PAGE_APPLE_MOTION           0xff0c
#define HID_USAGE_COMPASS               0x04
#define HID_EVENT_PROXIMITY             14      /* kIOHIDEventTypeProximity */
#define HID_EVENT_COMPASS               21
#define HID_FIELD_PROXIMITY_MASK        0xe0000
#define HID_FIELD_PROXIMITY_LEVEL       0xe0001
#define HID_FIELD_COMPASS_X             0x150000

typedef IOHIDEventRef (*prox_event_fn)(CFAllocatorRef allocator, uint64_t time, uint32_t mask, uint32_t level, uint32_t options);
typedef IOHIDEventRef (*generic_event_fn)(CFAllocatorRef allocator, int type, uint64_t time, uint32_t options);
typedef void (*float_set_fn)(IOHIDEventRef event, uint32_t field, double value);

/* "NUMBER TIME a b c ..." of a kernel string: the COUNT numbers after the first two. False if it is not that. */
static bool
sensors_kernel_text(const char *name, uint32_t *number, uint64_t *time, long long *values, int count)
{
	char text[128];
	size_t size = sizeof(text) - 1;
	unsigned long long when;
	int n;

	if (sysctlbyname(name, text, &size, NULL, 0) != 0) {
		return false;
	}
	text[size < sizeof(text) ? size : sizeof(text) - 1] = '\0';
	n = sscanf(text, "%u %llu %lld %lld %lld", number, &when, &values[0], &values[1], &values[2]);
	if (n != 2 + count) {
		return false;
	}
	*time = when;
	return true;
}

static bool
sensors_flag(const char *name)
{
	return orientation_kernel_number(name) == 1;
}

/* ---- the proximity sensor ---------------------------------------------------------------------------- */

static void *
prox_thread(void *client)
{
	prox_event_fn make = (prox_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateProximtyEvent");
	generic_event_fn generic = (generic_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreate");
	IOHIDServiceClientRef service;
	uint32_t number = 0, seen = 0, sent = 0, wait_seen = 0;
	uint64_t time;
	long long near;
	int waited = 0;

	pthread_setname_np("hakios prox");
	while (!sensors_flag("hw.sensors.prox_hid")) {
		if (++waited > ORIENTATION_WAIT_S) {
			say("hakios: prox: the kernel has no proximity sensor for Darwin (hw.sensors.prox_hid; adsp_see_env bit 1): no proximity "
			    "service\n");
			return NULL;
		}
		sleep(1);
	}
	if (make == NULL && generic == NULL) {
		say("hakios: prox: this Darwin's IOKit has no IOHIDEventCreateProximtyEvent: no proximity service\n");
		return NULL;
	}
	service = make_service((IOHIDEventSystemClientRef)client, "HakiOS proximity", HID_PAGE_APPLE_VENDOR, HID_USAGE_PROXIMITY, false);
	say("hakios: prox: service %p (page %#x, usage %#x)\n", (void *)service, HID_PAGE_APPLE_VENDOR, HID_USAGE_PROXIMITY);
	if (service == NULL) {
		return NULL;
	}
	while (sensors_flag("hw.sensors.prox_hid")) {
		if (sensors_kernel_text("hw.sensors.prox", &number, &time, &near, 1) && number != 0 && number != seen) {
			IOHIDEventRef event;
			uint64_t stamp = time;

			seen = number;
			event = make != NULL ? make(NULL, stamp, near ? 1 : 0, near ? 1 : 0, 0) : generic(NULL, HID_EVENT_PROXIMITY, stamp, 0);
			if (event == NULL) {
				say("hakios: prox: no event could be made\n");
			} else {
				if (make == NULL) {
					IOHIDEventSetIntegerValue(event, HID_FIELD_PROXIMITY_MASK, near ? 1 : 0);
					IOHIDEventSetIntegerValue(event, HID_FIELD_PROXIMITY_LEVEL, near ? 1 : 0);
				}
				IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
				IOHIDVirtualServiceClientDispatchEvent(service, event);
				CFRelease(event);
				say("hakios: prox: %s sent (change %u, %u so far)\n", near ? "NEAR" : "FAR", number, ++sent);
			}
		}
		sensors_wait(HAKIOS_SENSE_PROX, &wait_seen, MOTION_LOOK_MS);
	}
	say("hakios: prox: the kernel no longer has the proximity sensor (%u sent): the service falls silent\n", sent);
	return NULL;
}

/* ---- magnetometer calibration (begin) --------------------------------------------------------------- */

/*
 * Removes the raw magnetometer's hard-iron offset with one sphere fit. Ported from telegdyd/hakios-xnu-kernel fd67270
 * (userland/userland/src/inject.c, mag_cal_*; telegdyd's Kasa sphere fit). The davinci's raw field reads about 207 uT
 * (logs/200740-run.log: -4893 19499 -206151 nT, where Earth's is 25 to 65 uT): the DSP's factory bias is 0 in its config
 * (firmware/davinci/dsp/vendor/etc/sensors/config/sm6150_ak991x_0.json, .mag.fac_cal.bias), so the offset is all there is.
 * Points are taken when they are 12 uT or more from each of the last 12; a fit runs on each. It is kept only if the points lie
 * on a sphere of 35 to 60 uT with rms 3.5 uT or less, span 40 uT or more on every axis, and 10 uT rms or more in every direction
 * (a turn about one diagonal axis passes the span test with the points in a plane, and the offset along its normal is then
 * unseen). Nothing is given before it locks: a heading from an unknown offset is a wrong one. Not kept over a reboot (no store
 * in this tree: the phone is turned once per boot).
 * shortcut: the 35-60 uT window leaves out the field near the equator (about 25-35 uT), so no lock there; widen it on a phone
 * tested there.
 */
#define MAG_CAL_MAX             24              /* points a fit is made of: the last taken */
#define MAG_CAL_FAR             144.0           /* squared uT: a point this far from each of the last 12 is taken */

static struct {
	double pts[MAG_CAL_MAX][3];             /* raw points, uT */
	int count, next;
	bool locked;
	double bias[3];                         /* the raw offset: the field is raw minus this, uT */
	double radius, rms;                     /* the fitted sphere, uT */
} mag_cal;

static bool
mag_cal_solve_4x4(double a[4][5], double out[4])
{
	for (int col = 0; col < 4; col++) {
		int pivot = col;
		double best = fabs(a[col][col]);

		for (int row = col + 1; row < 4; row++) {
			double v = fabs(a[row][col]);

			if (v > best) {
				best = v;
				pivot = row;
			}
		}
		if (best < 1e-6) {
			return false;
		}
		if (pivot != col) {
			for (int k = col; k < 5; k++) {
				double tmp = a[col][k];

				a[col][k] = a[pivot][k];
				a[pivot][k] = tmp;
			}
		}
		for (int row = 0; row < 4; row++) {
			if (row != col) {
				double f = a[row][col] / a[col][col];

				for (int k = col; k < 5; k++) {
					a[row][k] -= f * a[col][k];
				}
			}
		}
	}
	for (int i = 0; i < 4; i++) {
		out[i] = a[i][4] / a[i][i];
	}
	return true;
}

/* The fit of the points taken: true if they lock. span, radius and rms are what it found, as far as it got. */
static bool
mag_cal_fit(double *span, double *radius, double *rms)
{
	double lo[3], hi[3], mean[3] = { 0, 0, 0 }, cov[3][3] = { { 0 } }, ata[4][5] = { { 0 } }, sol[4], bx, by, bz, r2, r, err2 = 0;
	double d2, d3;

	for (int j = 0; j < 3; j++) {
		lo[j] = hi[j] = mag_cal.pts[0][j];
	}
	for (int i = 0; i < mag_cal.count; i++) {
		for (int j = 0; j < 3; j++) {
			if (mag_cal.pts[i][j] < lo[j]) {
				lo[j] = mag_cal.pts[i][j];
			}
			if (mag_cal.pts[i][j] > hi[j]) {
				hi[j] = mag_cal.pts[i][j];
			}
			mean[j] += mag_cal.pts[i][j];
		}
	}
	*span = fmin(hi[0] - lo[0], fmin(hi[1] - lo[1], hi[2] - lo[2]));
	if (*span < 40.0) {
		return false;
	}
	for (int j = 0; j < 3; j++) {
		mean[j] /= mag_cal.count;
	}
	/* the covariance less 100 uT^2 on its diagonal must be positive definite: all three leading minors above 0 */
	for (int i = 0; i < mag_cal.count; i++) {
		for (int p = 0; p < 3; p++) {
			for (int q = 0; q < 3; q++) {
				cov[p][q] += (mag_cal.pts[i][p] - mean[p]) * (mag_cal.pts[i][q] - mean[q]) / mag_cal.count;
			}
		}
	}
	for (int p = 0; p < 3; p++) {
		cov[p][p] -= 100.0;
	}
	d2 = cov[0][0] * cov[1][1] - cov[0][1] * cov[0][1];
	d3 = cov[0][0] * (cov[1][1] * cov[2][2] - cov[1][2] * cov[1][2]) - cov[0][1] * (cov[0][1] * cov[2][2] - cov[1][2] * cov[0][2]) +
	    cov[0][2] * (cov[0][1] * cov[1][2] - cov[1][1] * cov[0][2]);
	if (cov[0][0] <= 0 || d2 <= 0 || d3 <= 0) {
		return false;
	}
	/* |p - c|^2 = r^2 is linear in c and k = r^2 - |c|^2 about the mean: 2 p.c + k = |p|^2 */
	for (int i = 0; i < mag_cal.count; i++) {
		double px = mag_cal.pts[i][0] - mean[0];
		double py = mag_cal.pts[i][1] - mean[1];
		double pz = mag_cal.pts[i][2] - mean[2];
		double row[4] = { 2.0 * px, 2.0 * py, 2.0 * pz, 1.0 };
		double rhs = px * px + py * py + pz * pz;

		for (int p = 0; p < 4; p++) {
			for (int q = 0; q < 4; q++) {
				ata[p][q] += row[p] * row[q];
			}
			ata[p][4] += row[p] * rhs;
		}
	}
	if (!mag_cal_solve_4x4(ata, sol)) {
		return false;
	}
	bx = sol[0];
	by = sol[1];
	bz = sol[2];
	r2 = sol[3] + bx * bx + by * by + bz * bz;
	if (r2 <= 0) {
		return false;
	}
	r = sqrt(r2);
	*radius = r;
	if (r < 35.0 || r > 60.0) {
		return false;
	}
	for (int i = 0; i < mag_cal.count; i++) {
		double dx = (mag_cal.pts[i][0] - mean[0]) - bx;
		double dy = (mag_cal.pts[i][1] - mean[1]) - by;
		double dz = (mag_cal.pts[i][2] - mean[2]) - bz;
		double err = sqrt(dx * dx + dy * dy + dz * dz) - r;

		err2 += err * err;
	}
	*rms = sqrt(err2 / mag_cal.count);
	if (*rms > 3.5) {
		return false;
	}
	mag_cal.bias[0] = mean[0] + bx;
	mag_cal.bias[1] = mean[1] + by;
	mag_cal.bias[2] = mean[2] + bz;
	return true;
}

static void
mag_cal_try_lock(void)
{
	double span = 0, radius = 0, rms = 0;

	if (mag_cal.count < 16) {
		return;
	}
	if (!mag_cal_fit(&span, &radius, &rms)) {
		if (mag_cal.count == 16) {
			say("hakios: compass: no hard-iron offset from the first 16 points (span %.1f uT, radius %.1f uT, rms %.1f uT): "
			    "turn the phone more\n", span, radius, rms);
		}
		return;
	}
	mag_cal.radius = radius;
	mag_cal.rms = rms;
	mag_cal.locked = true;
	say("hakios: compass: hard-iron offset locked (%.1f, %.1f, %.1f) uT, field %.1f uT (rms %.1f, %d points)\n",
	    mag_cal.bias[0], mag_cal.bias[1], mag_cal.bias[2], radius, rms, mag_cal.count);
}

/* One raw sample in uT, turned in place to the field. False: give no heading from it (the offset is not known yet, or it is far off). */
static bool
mag_cal_apply(double v[3])
{
	bool far = true;

	if (!isfinite(v[0]) || !isfinite(v[1]) || !isfinite(v[2])) {
		return false;
	}
	if (!mag_cal.locked) {
		int check = mag_cal.count < 12 ? mag_cal.count : 12;

		for (int k = 1; k <= check; k++) {
			int idx = (mag_cal.next - k + MAG_CAL_MAX) % MAG_CAL_MAX;
			double dx = v[0] - mag_cal.pts[idx][0];
			double dy = v[1] - mag_cal.pts[idx][1];
			double dz = v[2] - mag_cal.pts[idx][2];

			if (dx * dx + dy * dy + dz * dz < MAG_CAL_FAR) {
				far = false;
				break;
			}
		}
		if (far) {
			for (int j = 0; j < 3; j++) {
				mag_cal.pts[mag_cal.next][j] = v[j];
			}
			mag_cal.next = (mag_cal.next + 1) % MAG_CAL_MAX;
			if (mag_cal.count < MAG_CAL_MAX) {
				mag_cal.count++;
			}
			mag_cal_try_lock();
		}
		if (!mag_cal.locked) {
			return false;
		}
	}
	for (int j = 0; j < 3; j++) {
		v[j] -= mag_cal.bias[j];
	}
	return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) <= 120.0;     /* past this: a magnet or steel near the phone */
}

/* ---- magnetometer calibration (end) ----------------------------------------------------------------- */

/* ---- the magnetometer ------------------------------------------------------------------------------- */

static void *
compass_thread(void *client)
{
	generic_event_fn generic = (generic_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreate");
	float_set_fn set_float = (float_set_fn)dlsym(RTLD_DEFAULT, "IOHIDEventSetFloatValue");
	static mach_timebase_info_data_t base;
	struct motion_feed feed = { 0 };
	struct service *kept = NULL;
	IOHIDServiceClientRef service;
	long long said = -2, nt[3];
	uint32_t number;
	uint64_t time;
	unsigned sent = 0;
	int waited = 0;
	uint32_t wait_seen = 0;
	bool fit;

	pthread_setname_np("hakios compass");
	mach_timebase_info(&base);
	fit = orientation_kernel_number("hw.sensors.mag_fit") == 1;
	while (!sensors_flag("hw.sensors.mag_hid")) {
		if (++waited > ORIENTATION_WAIT_S) {
			say("hakios: compass: the kernel has no magnetometer for Darwin (hw.sensors.mag_hid; adsp_see_env bit 2): no compass "
			    "service\n");
			return NULL;
		}
		sleep(1);
	}
	if (generic == NULL || set_float == NULL) {
		say("hakios: compass: this Darwin's IOKit has no IOHIDEventCreate or IOHIDEventSetFloatValue: no compass service\n");
		return NULL;
	}
	service = make_service_kept((IOHIDEventSystemClientRef)client, "HakiOS magnetometer", HID_PAGE_APPLE_MOTION, HID_USAGE_COMPASS,
	    false, &kept);
	say("hakios: compass: service %p (page %#x, usage %#x)\n", (void *)service, HID_PAGE_APPLE_MOTION, HID_USAGE_COMPASS);
	if (service == NULL) {
		return NULL;
	}
	while (sensors_flag("hw.sensors.mag_hid")) {
		long long asked = kept->report_interval;

		if (asked != said) {
			say("hakios: compass: asked for samples every %lld us (%s)\n", asked, motion_interval(asked) == 0 ? "none" :
			    motion_interval(asked) < 0 ? "not configured: every sample" : "at most that often");
			said = asked;
		}
		if (motion_interval(asked) != 0 && sensors_kernel_text("hw.sensors.mag", &number, &time, nt, 3) && number != 0 &&
		    motion_feed_take(&feed, number, time * base.numer / base.denom / 1000, asked)) {
			double uT[3] = { nt[0] / 1000.0, nt[1] / 1000.0, nt[2] / 1000.0 };
			IOHIDEventRef event = (!fit || mag_cal_apply(uT)) ? generic(NULL, HID_EVENT_COMPASS, time, 0) : NULL;

			if (event != NULL) {
				for (unsigned i = 0; i < 3; i++) {
					set_float(event, HID_FIELD_COMPASS_X + i, uT[i]);
				}
				IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
				IOHIDVirtualServiceClientDispatchEvent(service, event);
				CFRelease(event);
				if (sent++ == 0) {
					say("hakios: compass: the first sample sent: %.1f %.1f %.1f uT\n", uT[0], uT[1], uT[2]);
				}
			}
		}
		sensors_wait(HAKIOS_SENSE_MAG, &wait_seen, MOTION_LOOK_MS);
	}
	say("hakios: compass: the kernel no longer has the magnetometer (%u sent): the service falls silent\n", sent);
	return NULL;
}

/* From the input thread, beside gyro_start(): the two threads, if this kernel can say anything to them. */
static void
sensors_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (orientation_kernel_number("hw.sensors.prox_hid") >= 0 && pthread_create(&thread, NULL, prox_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
	if (orientation_kernel_number("hw.sensors.mag_hid") >= 0 && pthread_create(&thread, NULL, compass_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
}

#endif /* HAKIOS_HID_SENSORS_H */
