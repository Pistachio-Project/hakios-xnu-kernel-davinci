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

	pthread_setname_np("hakios compass");
	mach_timebase_info(&base);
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
			IOHIDEventRef event = generic(NULL, HID_EVENT_COMPASS, time, 0);

			if (event != NULL) {
				for (unsigned i = 0; i < 3; i++) {
					set_float(event, HID_FIELD_COMPASS_X + i, nt[i] / 1000.0);      /* nT -> uT */
				}
				IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
				IOHIDVirtualServiceClientDispatchEvent(service, event);
				CFRelease(event);
				if (sent++ == 0) {
					say("hakios: compass: the first sample sent: %lld %lld %lld nT\n", nt[0], nt[1], nt[2]);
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
