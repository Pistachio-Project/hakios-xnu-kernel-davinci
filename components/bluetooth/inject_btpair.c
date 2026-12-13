/*
 * libhakios-btpair.dylib: Settings > Bluetooth, pairing with a phone, given back the pairing alert.
 *
 * BluetoothSettings.bundle's BTSDevicesController keeps at most one alert of its own in the ivar _alert, a BTAlert (a
 * wrapper of a UIAlertController: -[BTAlert showAlertWithResult:] fills it in and has the controller present it with
 * -[BTSDevicesController showAlert:], i.e. presentViewController:animated:completion:; its buttons end in
 * -[BTSDevicesController alertSheetDismissed:], the one place that sets _alert back to nil). One is made when
 * bluetoothd says that a connection failed (BluetoothDeviceConnectFailedNotification, -deviceConnectedHandler:) or a pairing
 * failed (-devicePairedHandler:). And -authenticationRequestHandler: (the Secure Simple Pairing numeric
 * comparison / confirmation / passkey, the PIN) begins with "if _sspAlert or _alert or _syncContactsCarplayAlert is
 * there, ignore this request" ("Ignoring authentication request as there's something pending user interaction").
 *
 * Tapping a phone that is not paired (an Android phone) does exactly that here: bluetoothd's SDP finds none of the services
 * an iPhone connects to (a phone offers no A2DP/HFP sink), it reports "device connected ... result 305" at the very moment
 * it asks for the link key, Settings makes the "unable to connect" BTAlert, and a second later the numeric comparison
 * arrives and is ignored because of it; the alert was never seen (nothing in logs/200935-run.log.live shows it was
 * presented or dismissed), so _alert stays for ever, bluetoothd's pairing times out after 20 s ("No pairing callbacks
 * registered ... rejecting pairing request", result 161) and Settings says "pairing unsuccessful".
 *
 * This library, in Settings (etc/inject.conf), replaces -[BTSDevicesController authenticationRequestHandler:]: when _alert
 * holds a BTAlert at that moment, the alert is dismissed (its UIAlertController, if it is up) and _alert cleared, so that the
 * request is handled and the pairing alert is shown, and says so in one line:
 *
 *   hakios: bt-pair: dropped the pending BTAlert <...> (visible 0/1, ...) so that the pairing request is not ignored
 *
 * and, after the request, where the pairing alert (_sspAlert) stands, and for each -showAlert: where its alert went
 * (to find out why a controller is not seen if it is not):
 *
 *   hakios: bt-pair: showAlert: <class> presented=<0/1> window=<0/1> ...
 *   hakios: bt-pair: after the request: _sspAlert=<...> _alert=<...>
 *
 * The cause of that alert is not a failure worth reporting: a phone has none of the services an iPhone connects to, so
 * bluetoothd answers the tap with result 305 ("no profile") a few milliseconds before it starts the pairing. A stock
 * iPhone shows a paired phone like that as "Not Connected", with no alert. So -[BTAlert showAlertWithResult:] is replaced
 * as well, for the result 305 (the NSNumber of BluetoothErrorKey) only:
 *
 *   - the device is paired: no alert at all, the BTAlert is dropped from _alert;
 *   - the device is not paired yet: the alert is held for 3 s. Meanwhile the pairing request drops the held BTAlert as
 *     above (the pairing alert is the one that shows); once 3 s have passed, if that BTAlert is still the controller's
 *     _alert (no request, no pairing completed) it is shown as before, so a real failure is still reported, and if the
 *     device has become paired by then it is dropped. The check is of the identity of _alert, so a held alert and a later
 *     pairing alert cannot both end up in it.
 *
 *   hakios: bt-pair: connect-failed alert (result 305) for a paired device: not shown
 *   hakios: bt-pair: connect-failed alert (result 305) for an unpaired device: held for 3 s ...
 *   hakios: bt-pair: held alert <...>: shown / dropped (...)
 *
 * Nothing else is touched. A class or a method that is not there, or whose types are not the expected ones, is left alone
 * and said so on standard error. The bundle is loaded when Settings opens the pane: the class is looked for again once an
 * image is loaded, on the main queue (the Objective-C runtime tells of a new image with its own lock held, and looking a
 * class up takes it).
 *
 * Boot-arg bt_pair: 1 (default) drops a pending _alert whether it is on the screen or not (a failure alert on top of the
 * pairing request would leave no room for it); 2 only one that is not on the screen; 0 leaves everything alone.
 */
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern void objc_release(id);
extern id objc_retain(id);

typedef void (*handler_fn)(id, SEL, id);

extern id objc_loadWeakRetained(id *);

static handler_fn original_auth, original_show, original_result;
static Ivar delegate_ivar;
static int mode = 1;
static Ivar alert_ivar, ssp_ivar;
static Class uialert_class;

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

#define SEND(type, object, name, ...) ((type)objc_msgSend)((object), sel_registerName(name), ##__VA_ARGS__)

static const char *
class_of(id object)
{
	return object ? class_getName(object_getClass(object)) : "nil";
}

static id *
slot(id self, Ivar ivar)
{
	return ivar ? (id *)((char *)self + ivar_getOffset(ivar)) : NULL;
}

/* the UIAlertController inside a BTAlert: the instance variable that is one (the name is not relied on) */
static id
controller_of(id alert)
{
	for (Class cls = object_getClass(alert); cls != NULL; cls = class_getSuperclass(cls)) {
		unsigned count = 0;
		Ivar *list = class_copyIvarList(cls, &count);

		for (unsigned i = 0; i < count; i++) {
			const char *type = ivar_getTypeEncoding(list[i]);

			if (type != NULL && type[0] == '@') {
				id value = object_getIvar(alert, list[i]);

				if (value != NULL && uialert_class != NULL && SEND(bool (*)(id, SEL, Class), value, "isKindOfClass:", uialert_class)) {
					free(list);
					return value;
				}
			}
		}
		free(list);
	}
	return NULL;
}

/* is the controller on the screen: presented by something, its view loaded and in a window */
static bool
on_screen(id controller, bool *presented, bool *window)
{
	*presented = *window = false;
	if (controller == NULL) {
		return false;
	}
	*presented = SEND(id (*)(id, SEL), controller, "presentingViewController") != NULL;
	if (SEND(bool (*)(id, SEL), controller, "isViewLoaded")) {
		id view = SEND(id (*)(id, SEL), controller, "view");

		*window = view != NULL && SEND(id (*)(id, SEL), view, "window") != NULL;
	}
	return *presented && *window;
}

static void
authentication_request(id self, SEL cmd, id notification)
{
	id *alert_slot = slot(self, alert_ivar);
	id alert = alert_slot ? *alert_slot : NULL;

	if (mode != 0 && alert != NULL) {
		id controller = controller_of(alert);
		bool presented, window;
		bool visible = on_screen(controller, &presented, &window);
		char line[320];

		snprintf(line, sizeof(line), "hakios: bt-pair: dropped the pending %s %p (alert controller %s %p: presented %d, in a window %d, visible %d) "
		    "so that the pairing request is not ignored\n", class_of(alert), (void *)alert, class_of(controller),
		    (void *)controller, presented, window, visible);
		if (!(visible && mode == 2)) {
			say(line);
			if (controller != NULL && presented) {
				SEND(void (*)(id, SEL, bool, id), controller, "dismissViewControllerAnimated:completion:", false, NULL);
			}
			*alert_slot = NULL;     /* (the ivar is strong: its reference is ours to give back) */
			objc_release(alert);
		}
	}
	original_auth(self, cmd, notification);
	if (mode != 0) {
		id *ssp_slot = slot(self, ssp_ivar);
		char line[200];

		alert_slot = slot(self, alert_ivar);
		snprintf(line, sizeof(line), "hakios: bt-pair: after the request: _sspAlert=%s %p _alert=%s %p\n",
		    class_of(ssp_slot ? *ssp_slot : NULL), ssp_slot ? (void *)*ssp_slot : NULL,
		    class_of(alert_slot ? *alert_slot : NULL), alert_slot ? (void *)*alert_slot : NULL);
		say(line);
	}
}

static void
show_alert(id self, SEL cmd, id controller)
{
	original_show(self, cmd, controller);
	if (mode != 0) {
		bool presented, window;
		id above = SEND(id (*)(id, SEL), self, "presentedViewController");
		char line[260];

		on_screen(controller, &presented, &window);
		snprintf(line, sizeof(line), "hakios: bt-pair: showAlert: %s %p presented=%d window=%d (self presents %s, self in a window %d)\n",
		    class_of(controller), (void *)controller, presented, window, class_of(above),
		    SEND(bool (*)(id, SEL), self, "isViewLoaded") && SEND(id (*)(id, SEL), SEND(id (*)(id, SEL), self, "view"), "window") != NULL);
		say(line);
	}
}

/* the object in an ivar of BTAlert that answers -paired: the device */
static id
device_of(id alert)
{
	for (Class cls = object_getClass(alert); cls != NULL; cls = class_getSuperclass(cls)) {
		unsigned count = 0;
		Ivar *list = class_copyIvarList(cls, &count);

		for (unsigned i = 0; i < count; i++) {
			const char *type = ivar_getTypeEncoding(list[i]);

			if (type != NULL && type[0] == '@') {
				id value = object_getIvar(alert, list[i]);

				if (value != NULL && SEND(bool (*)(id, SEL, SEL), value, "respondsToSelector:", sel_registerName("paired"))) {
					free(list);
					return value;
				}
			}
		}
		free(list);
	}
	return NULL;
}

/* the BTSDevicesController of a BTAlert (a weak reference: +1 on the result), and its _alert slot */
static id
owner_of(id alert)
{
	id *weak = delegate_ivar ? slot(alert, delegate_ivar) : (id *)((char *)alert + 8);

	return objc_loadWeakRetained(weak);
}

#define HOLD_SECONDS 3

struct held {
	id alert, result;
};

/* the held alert's turn (main queue): shown if nothing has dealt with it, dropped if something has */
static void
held_due(void *context)
{
	struct held *held = context;
	id owner = owner_of(held->alert);
	id *alert_slot = owner ? slot(owner, alert_ivar) : NULL;
	id device = device_of(held->alert);
	bool paired = device != NULL && SEND(bool (*)(id, SEL), device, "paired");
	char line[200];

	if (alert_slot != NULL && *alert_slot == held->alert) {
		if (paired) {
			snprintf(line, sizeof(line), "hakios: bt-pair: held alert %p: the device is paired now: dropped, not shown\n", (void *)held->alert);
			say(line);
			*alert_slot = NULL;
			objc_release(held->alert);      /* (the controller's reference; ours is given back below) */
		} else {
			snprintf(line, sizeof(line), "hakios: bt-pair: held alert %p: no pairing in %d s: shown\n", (void *)held->alert, HOLD_SECONDS);
			say(line);
			original_result(held->alert, sel_registerName("showAlertWithResult:"), held->result);
		}
	} else {
		snprintf(line, sizeof(line), "hakios: bt-pair: held alert %p: no longer the controller's _alert (the pairing request took it): dropped\n",
		    (void *)held->alert);
		say(line);
	}
	if (owner != NULL) {
		objc_release(owner);
	}
	objc_release(held->alert);
	objc_release(held->result);
	free(held);
}

static void
show_alert_with_result(id self, SEL cmd, id result)
{
	bool number = result != NULL && uialert_class != NULL &&
	    SEND(bool (*)(id, SEL, SEL), result, "respondsToSelector:", sel_registerName("unsignedIntValue"));
	unsigned code = number ? SEND(unsigned (*)(id, SEL), result, "unsignedIntValue") : 0;
	id device = number ? device_of(self) : NULL;
	bool paired = device != NULL && SEND(bool (*)(id, SEL), device, "paired");
	char line[200];

	if (mode == 0 || !number || code != 305 || device == NULL) {
		if (mode != 0) {
			snprintf(line, sizeof(line), "hakios: bt-pair: connect alert result %u (%s): shown as before\n", code,
			    !number ? "not a number" : device == NULL ? "no device" : "not 305");
			say(line);
		}
		original_result(self, cmd, result);
		return;
	}
	if (paired) {
		id owner = owner_of(self);
		id *alert_slot = owner ? slot(owner, alert_ivar) : NULL;

		say("hakios: bt-pair: connect-failed alert (result 305) for a paired device: not shown\n");
		if (alert_slot != NULL && *alert_slot == self) {
			*alert_slot = NULL;
			objc_release(self);
		}
		if (owner != NULL) {
			objc_release(owner);
		}
		return;
	}
	{
		struct held *held = malloc(sizeof(*held));

		if (held == NULL) {
			original_result(self, cmd, result);
			return;
		}
		held->alert = objc_retain(self);
		held->result = objc_retain(result);
		snprintf(line, sizeof(line), "hakios: bt-pair: connect-failed alert (result 305) for an unpaired device: held for %d s (%p)\n",
		    HOLD_SECONDS, (void *)self);
		say(line);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, HOLD_SECONDS * NSEC_PER_SEC), dispatch_get_main_queue(), held, held_due);
	}
}

static bool
hook_one(Class cls, const char *class_name, const char *selector, const char *types, IMP ours, handler_fn *original)
{
	Method method = class_getInstanceMethod(cls, sel_registerName(selector));
	const char *found = method ? method_getTypeEncoding(method) : NULL;
	char line[200];
	char stripped[32] = "";
	size_t n = 0;

	/* (the types without the frame offsets: v24@0:8@16 is v@:@) */
	for (const char *t = found ? found : ""; *t != '\0' && n + 1 < sizeof(stripped); t++) {
		if (*t < '0' || *t > '9') {
			stripped[n++] = *t;
		}
	}
	stripped[n] = '\0';
	if (method == NULL || strcmp(stripped, types) != 0) {
		snprintf(line, sizeof(line), "hakios: bt-pair: -[%s %s]: %s (%s): LEFT ALONE\n", class_name, selector,
		    method ? "other types" : "not there", found ? found : "-");
		say(line);
		return false;
	}
	*original = (handler_fn)method_getImplementation(method);
	method_setImplementation(method, ours);
	snprintf(line, sizeof(line), "hakios: bt-pair: -[%s %s] replaced (mode %d)\n", class_name, selector, mode);
	say(line);
	return true;
}

static bool looked;                     /* written on the main queue, or in the constructor before anything else runs */

static void
hook(void)
{
	Class cls = __atomic_load_n(&looked, __ATOMIC_ACQUIRE) ? NULL : objc_getClass("BTSDevicesController");

	if (cls == NULL) {
		return;                 /* (not loaded yet: the Bluetooth pane has not been opened) */
	}
	__atomic_store_n(&looked, true, __ATOMIC_RELEASE);
	uialert_class = objc_getClass("UIAlertController");
	alert_ivar = class_getInstanceVariable(cls, "_alert");
	ssp_ivar = class_getInstanceVariable(cls, "_sspAlert");
	if (alert_ivar == NULL || uialert_class == NULL) {
		say("hakios: bt-pair: BTSDevicesController has no _alert (or no UIAlertController): LEFT ALONE\n");
		return;
	}
	hook_one(cls, "BTSDevicesController", "authenticationRequestHandler:", "v@:@", (IMP)authentication_request, &original_auth);
	hook_one(cls, "BTSDevicesController", "showAlert:", "v@:@", (IMP)show_alert, &original_show);
	{
		Class btalert = objc_getClass("BTAlert");

		delegate_ivar = btalert ? class_getInstanceVariable(btalert, "_delegate") : NULL;
		if (btalert != NULL) {
			hook_one(btalert, "BTAlert", "showAlertWithResult:", "v@:@", (IMP)show_alert_with_result, &original_result);
		}
	}
}

static bool hook_queued;                /* a look on the main queue is asked for and has not begun */

static void
hook_late(void *context __attribute__((unused)))
{
	__atomic_store_n(&hook_queued, false, __ATOMIC_SEQ_CST);
	hook();
}

/* (called with the runtime's lock held: only a flag is looked at here, the looking is done on the main queue) */
static void
image_loaded(const struct mach_header *header __attribute__((unused)))
{
	if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE) && !__atomic_exchange_n(&hook_queued, true, __ATOMIC_SEQ_CST)) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, hook_late);
	}
}

__attribute__((constructor)) static void
btpair_init(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments);
	const char *value;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		value = strstr(arguments, "bt_pair=");
		if (value != NULL && (value == arguments || value[-1] == ' ')) {
			mode = value[8] == '0' ? 0 : value[8] == '2' ? 2 : 1;
		}
	}
	if (mode == 0) {
		say("hakios: bt-pair: off (boot-arg bt_pair=0)\n");
		return;
	}
	hook();
	objc_addLoadImageFunc(image_loaded);
}
