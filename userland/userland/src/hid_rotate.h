/*
 * The phone's orientation, handed straight to backboardd's own orientation manager (the kernel's hw.sensors.direct).
 *
 * On Darwin 27 backboardd does not take the device orientation from a HID service at all: BKOrientationManager has it from
 * CoreMotion (CMDeviceOrientationManager, "Updating device orientation from CoreMotion to: ..."), and CoreMotion has it from
 * locationd, whose accelerometer and gyroscope are the always-on processor's own (AppleSPUHIDDevice, the "cma" service of
 * the AOP driver, IOCFPlugIn user clients) -- none of which a virtual HID service of ours (hid_orientation.h, hid_motion.h,
 * hid_gyro.h) can stand in for. Those services still reach what matches page 0xff00 usage 3 (BKAccelerometerManager: UIKit's
 * shake and the BKSAccelerometer clients), but not the screen's rotation.
 *
 * So, where the kernel says so (hw.sensors.direct 1: adsp_see_hid=2, see drivers/board/imu.c), this does what the CoreMotion
 * handler in backboardd does with an orientation: calls, in this very process,
 *
 *   [[BKOrientationManager sharedInstance] updateDeviceOrientation:O changeSource:1]
 *
 * with O the UIDeviceOrientation (1 portrait, 2 portrait upside down, 3 landscape left, 4 landscape right) of the
 * kernel's hw.sensors.orientation, once for each change. Face up and face down (5, 6) are not sent: the screen keeps the
 * way it was, as on a phone laid down. The class, the selector and the objc runtime's calls are looked up by name (dlsym,
 * objc_getClass, class_respondsToSelector, also for +sharedInstance): a Darwin without them gets a line that says so and no rotation, not a backboardd
 * that crashes. It is a private call, found by disassembling backboardd of iOS 27 (BKOrientationManager's CoreMotion handler,
 * -[BKOrientationManager updateDeviceOrientation:changeSource:], which runs the change on the manager's own queue), so
 * a different Darwin may name it differently: that is what the lookup is for.
 *
 * Included from hid_orientation.h; what it is given of Darwin and of the kernel is the library's and the test's.
 */
#ifndef HAKIOS_HID_ROTATE_H
#define HAKIOS_HID_ROTATE_H

#define ROTATE_SOURCE   1       /* changeSource: what CoreMotion's handler passes */

struct rotate_feed {
	int sent;               /* the orientation (1..4) given last; 0: none yet */
};

/*
 * What to give the manager now that the kernel's orientation is NOW (-1: it could not be read), DIRECT the kernel's
 * hw.sensors.direct: the orientation (1..4), or 0 for nothing. Only a change is given; face up, face down and "not known"
 * leave the screen as it is, and do not count as a change (portrait, face up, portrait gives nothing the second time).
 */
static inline int
rotate_feed_next(struct rotate_feed *f, int now, int direct)
{
	if (direct != 1 || now < 1 || now > 4 || now == f->sent) {
		return 0;
	}
	f->sent = now;
	return now;
}

typedef void *(*rotate_get_class_fn)(const char *name);
typedef void *(*rotate_class_of_fn)(void *object);
typedef void *(*rotate_selector_fn)(const char *name);
typedef bool (*rotate_responds_fn)(void *cls, void *selector);
typedef void *(*rotate_shared_fn)(void *cls, void *selector);
typedef void (*rotate_update_fn)(void *object, void *selector, long orientation, long source);

struct rotate_manager {
	void *object;           /* [BKOrientationManager sharedInstance] */
	void *selector;         /* updateDeviceOrientation:changeSource: */
	void *send;             /* objc_msgSend */
};

/* The manager of this process, or false (said once by the caller) when this Darwin does not have it as expected. */
static bool
rotate_manager_find(struct rotate_manager *m, const char **why)
{
	rotate_get_class_fn get_class = (rotate_get_class_fn)dlsym(RTLD_DEFAULT, "objc_getClass");
	rotate_selector_fn selector = (rotate_selector_fn)dlsym(RTLD_DEFAULT, "sel_registerName");
	rotate_responds_fn responds = (rotate_responds_fn)dlsym(RTLD_DEFAULT, "class_respondsToSelector");
	rotate_class_of_fn class_of = (rotate_class_of_fn)dlsym(RTLD_DEFAULT, "object_getClass");
	void *send = dlsym(RTLD_DEFAULT, "objc_msgSend");
	void *cls, *shared, *update;

	if (get_class == NULL || selector == NULL || responds == NULL || class_of == NULL || send == NULL) {
		*why = "no objc runtime";
		return false;
	}
	if ((cls = get_class("BKOrientationManager")) == NULL) {
		*why = "no BKOrientationManager (this is not backboardd of Darwin 27?)";
		return false;
	}
	shared = selector("sharedInstance");
	update = selector("updateDeviceOrientation:changeSource:");
	if (!responds(cls, update)) {
		*why = "BKOrientationManager has no updateDeviceOrientation:changeSource:";
		return false;
	}
	/* (+sharedInstance is the metaclass's: a message it does not answer would raise in backboardd, not return nil) */
	if (!responds(class_of(cls), shared)) {
		*why = "BKOrientationManager has no +sharedInstance";
		return false;
	}
	/* (a class method: asked of the class, which is the receiver of +sharedInstance) */
	if ((m->object = ((rotate_shared_fn)send)(cls, shared)) == NULL) {
		*why = "BKOrientationManager has no shared instance (yet)";
		return false;
	}
	m->selector = update;
	m->send = send;
	return true;
}

static void
rotate_manager_give(const struct rotate_manager *m, int orientation)
{
	((rotate_update_fn)m->send)(m->object, m->selector, orientation, ROTATE_SOURCE);
}

/*
 * One look: the kernel's orientation and hw.sensors.direct read, and a change given to the manager (found on the first
 * use; looked for again at most every ROTATE_RETRY looks while it is not there, then given up with a line).
 */
#define ROTATE_RETRY    50

struct rotate_state {
	struct rotate_feed feed;
	struct rotate_manager manager;
	bool found;
	unsigned misses;
	bool given_up;
	bool said;
};

static void
rotate_look(struct rotate_state *r, int orientation, int direct)
{
	static const char *const names[] = { "not known", "portrait", "portrait upside down", "landscape left", "landscape right" };
	struct rotate_feed before = r->feed;
	const char *why = "";
	int now;

	if (r->given_up || (now = rotate_feed_next(&r->feed, orientation, direct)) == 0) {
		return;
	}
	if (!r->found) {
		if (!rotate_manager_find(&r->manager, &why)) {
			r->feed = before;               /* (not given: the change is still to give) */
			if (++r->misses >= ROTATE_RETRY) {
				r->given_up = true;
				say("hakios: rotate: given up: %s\n", why);
			} else if (!r->said) {
				r->said = true;
				say("hakios: rotate: not yet: %s\n", why);
			}
			return;
		}
		r->found = true;
		say("hakios: rotate: backboardd's orientation manager %p found\n", r->manager.object);
	}
	rotate_manager_give(&r->manager, now);
	say("hakios: rotate: %s given to backboardd's orientation manager (changeSource %d)\n", names[now], ROTATE_SOURCE);
}

#endif /* HAKIOS_HID_ROTATE_H */
