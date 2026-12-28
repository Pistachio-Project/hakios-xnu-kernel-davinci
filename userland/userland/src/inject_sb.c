/*
 * libhakios-sb.dylib: code of ours inside SpringBoard (see inject.c for how it gets there).
 *
 *   - The phone is "activated". SpringBoard asks mobileactivationd, which is not running (and
 *     could not talk to Apple anyway); without an answer it treats the device as bricked and
 *     shows the first-boot setup ("hello") instead of the lock screen.
 *   - The setup assistant is never needed, whatever the reason: nobody is going to go through
 *     it here.
 *   - SpringBoard starts a few seconds late where the kernel's boot-args say so (sb_delay=N;
 *     "xl run" does for the phone). /private/var is empty at every boot, so the applications
 *     are registered anew each time, one after another; one that is registered after
 *     SpringBoard has laid out the home screen ends up on a later page, and which one that is
 *     differs from boot to boot. On the phone that happens; under QEMU, where everything takes
 *     five times as long, it does not -- and there the delay is harmful: for a reason not yet
 *     found the window server then never takes our touch screen service for its own.
 *     (A wrapper program in the launchd job would be the obvious way to wait; launchd panics
 *     the system when a system job runs anything that is not Apple's.)
 *   - The picture SpringBoard keeps of an application that leaves the screen (for the application
 *     switcher and the next launch) is saved as JPEG or PNG, not as an ASTC texture: see
 *     snapshot_output_format().
 *   - Where CoreAnimation draws with its software renderer (QEMU; the phone without gpu=1) the
 *     "vibrant" views draw their content as it is: see plain_vibrancy().
 *   - A press of the side button that is long over is not taken for a long press (Siri) because
 *     SpringBoard was busy waking the display: see lock_long_press().
 *   - A long press on the lock screen's wallpaper does not open the poster switcher, which the
 *     window server here shows as a black screen (16.5; iOS 27 opens it): see poster_switcher_allowed().
 *   - A notification authorization request ("Wallet would like to send you notifications") is answered
 *     "Allow" without the alert (iOS 27; boot-arg notif_ask=1 shows it again): see request_authorization().
 *   - A notification on a locked phone lights the kernel's notification light (led=3): see post_notification().
 *   - Darwin notifications as a remote control, for scripts (rwtouch notify NAME):
 *       com.hakios.unlock      what the lock screen does after "swipe up to open"
 *       com.hakios.layers      write down the layers SpringBoard has on the screen: see layers()
 *       com.hakios.switcher    open the switcher of running applications: see switcher()
 *     In any other program given this library (INJECT in build.sh) only the last of them is
 *     answered, with that program's layers.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGAffineTransform.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* where what is said goes: the standard error, which is the console's for SpringBoard (an application's is nowhere) */
static int say_fd = 2;

static void
say(const char *format, ...)
{
	char line[1280];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_fd, line, (size_t)n);
}

/*
 * Boot-arg touch_lat=1: a line for every turn of SpringBoard's main run loop -- when it woke up (a
 * touch, a timer, the display link ...), when CoreAnimation's commit of what that turn changed
 * began and when it was done (our observers just before and after its own, of order 2000000), in
 * microseconds of mach_absolute_time, as the other "tl:" lines (tools/latency.py, tools/frames.py):
 *   tl: a WOKE COMMIT DONE
 * (a commit with nothing in it takes some microseconds; one that sends changes, a good deal more)
 */
#define CA_COMMIT_ORDER 2000000
static uint64_t main_woke, commit_began;
static mach_timebase_info_data_t timebase;

static uint64_t
now_us(void)
{
	return mach_absolute_time() * timebase.numer / timebase.denom / 1000;
}

static void
main_loop_turn(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		main_woke = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && info == NULL) {
		commit_began = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && main_woke != 0) {
		say("tl: a %llu %llu %llu\n", main_woke, commit_began, now_us());
		main_woke = 0;
	}
}

static void
watch_main_loop(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *arg;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (arg = strstr(args, "touch_lat=1")) == NULL ||
	    (arg != args && arg[-1] != ' ')) {
		return;
	}
	mach_timebase_info(&timebase);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, CA_COMMIT_ORDER - 1,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	{
		CFRunLoopObserverContext after = { .info = (void *)1 };

		CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
		    CA_COMMIT_ORDER + 1, main_loop_turn, &after), kCFRunLoopCommonModes);
	}
}

/* ---- methods of SpringBoard's classes, replaced --------------------------------------------------- */

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the build's verified unslid address `expected` (what a replacement does depends on what the
 * original did). The original goes into *original_out (when that is not NULL) before the replacement is
 * set, because another thread can call the replacement at once; returns whether it was replaced.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static bool
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement,
    IMP *original_out)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != expected + slide) {
		say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    original ? (uintptr_t)original - slide : 0, expected);
		return false;
	}
	if (original_out != NULL) {
		*original_out = original;
	}
	method_setImplementation(method, replacement);
	return true;
}

static bool
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement, IMP *original_out)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement, original_out);
}

/* UIKitCore 24B119 (iOS 27.2); the values below are unslid IMPs from its dyld shared cache. */
#if defined(HAKIOS_IOS27)
#define UIDeviceBatteryLevelIMP             0x1855c6becUL
#define UIDeviceBatteryStateIMP             0x184c6c448UL
#define UIBatteryViewShowsPercentageIMP     0x184dd3838UL
#define UIBatteryViewSetShowsPercentageIMP  0x1847a8908UL
#define UIBatteryViewShouldShowBoltIMP      0x184d8deacUL
#define UIBatteryViewChargePercentIMP       0x184a90bbcUL
#define UIBatteryViewSetChargePercentIMP    0x184e58184UL
#else
#define UIDeviceBatteryLevelIMP             0x1897021b0UL
#define UIDeviceBatteryStateIMP             0x189209794UL
#define UIBatteryViewShowsPercentageIMP     0x189a9370cUL
#define UIBatteryViewSetShowsPercentageIMP  0x18926e150UL
#define UIBatteryViewShouldShowBoltIMP      0x189203e28UL
#define UIBatteryViewChargePercentIMP       0x189a935d8UL
#define UIBatteryViewSetChargePercentIMP    0x18928d310UL
#endif

/*
 * -[SBLockdownManager _setupActivationState] asks MobileActivation and keeps the answer in the
 * int at +8: 2 = activated, 1 = not, 3 = unknown; it stays 0 when there is no answer.
 */
#define LOCKDOWN_STATE(manager)         (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED              2

static void
setup_activation_state(id self, __unused SEL selector)
{
	LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
}

/* -[SBSetupManager _setSetupRequiredReason:]: 0 = no need for the setup assistant */
static void (*original_set_setup_required_reason)(id self, SEL selector, long reason);

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("hakios: SpringBoard wants the setup assistant (reason %ld); not here\n", reason);
	}
	original_set_setup_required_reason(self, selector, 0);
}

/*
 * +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] chooses the file format of the picture
 * SpringBoard takes of an application that leaves the screen: 0 = PNG, 1 and 2 = ATX (an ASTC texture),
 * 3 = JPEG. A device with a wide colour display that can decode ASTC gets ATX, and Darwin compresses it on
 * the processor: fast with the vector code of Apple's cores, but here it takes one core more than ten
 * seconds per picture (under QEMU; seconds on the phone) -- and all that time the application waits for
 * the answer, until the watchdog for scene updates (10 s, there is no setting to scale it) kills it:
 * no application survived going to the background. JPEG takes a fraction of a second; it has no
 * transparency, so a picture that needs it becomes a PNG (which is what Darwin itself does on a device
 * without ASTC).
 */
#define SNAPSHOT_FORMAT_PNG             0
#define SNAPSHOT_FORMAT_JPEG            3

static long
snapshot_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaque) != NULL &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return SNAPSHOT_FORMAT_JPEG;
	}
	return SNAPSHOT_FORMAT_PNG;
}

/* ---- battery state from the Qualcomm charger stack --------------------------------------------------- */

/*
 * Darwin reads battery level through UIDevice.batteryLevel and UIDevice.batteryState; SpringBoard's
 * status bar reads it the same way via SBBatteryController. Where the battery has no power source
 * of its own in the kernel (battery=1, the loader's way through Qualcomm's UEFI charger protocols),
 * we hook the UIDevice accessors to return what XNU publishes as kern.redwood.battery_soc (0..100)
 * and kern.redwood.battery_charging.
 * When the sysctl is missing (battery=1 not in boot-args, or the driver never started) we hand
 * back the value the real implementation computed; the status bar then shows whatever Darwin last
 * knew, which is better than crashing.
 * With adsp=1 the battery is a power source (the service HakiosBattery, an IOPMPowerSource:
 * iokit/Kernel/BoardBattery.cpp), which powerd reads like an iPhone's own, and from it Darwin knows
 * everything by itself; once that service is there, the hooks hand everything to Darwin's own code.
 */
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_shows_percentage)(id self, SEL sel);
static void   (*original_battery_view_set_shows_percentage)(id self, SEL sel, BOOL shows);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static double (*original_battery_view_charge_percent)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	sysctlbyname(name, &value, &size, NULL, 0);
	return value;
}

/* Is the battery a power source that Darwin reads by itself (see above)? Once it is, it stays one. */
static bool
battery_power_source(void)
{
	static bool found;
	io_service_t service;

	if (!found && (service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosBattery"))) != 0) {
		IOObjectRelease(service);
		found = true;
	}
	return found;
}

/* UIDevice.batteryLevel: 0.0..1.0; -1.0 if monitoring not enabled */
static float
battery_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_level ? original_battery_level(self, sel) : -1.0f;
	}
	return (float)soc / 100.0f;
}

/* UIDevice.batteryState: 0=unknown 1=unplugged 2=charging 3=full */
static long
battery_state(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (charging == -1 || present == -1 || plugged == -1 || soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_state ? original_battery_state(self, sel) : 0;
	}
	if (!present) return 0;
	if (plugged && soc >= 100) return 3;
	return charging ? 2 : 1;
}

/*
 * UIKitCore's status-bar view has its own presentation policy, separate from UIDevice. With the power
 * source it is Darwin's own again: the switch Battery Percentage in Settings > Battery, which the image
 * turns on (SBShowBatteryPercentage in userland/var/mobile/Library/Preferences/com.apple.springboard.plist).
 */
static BOOL
battery_view_shows_percentage(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return YES;
	return original_battery_view_shows_percentage ? original_battery_view_shows_percentage(self, sel) : NO;
}

static void
battery_view_set_shows_percentage(id self, SEL sel, BOOL shows)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_shows_percentage(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? YES : shows);
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");

	if (charging != -1 && present != -1 && plugged != -1 && !battery_power_source()) return charging && present && plugged;
	return original_battery_view_should_show_bolt ? original_battery_view_should_show_bolt(self, sel) : NO;
}

/*
 * The actual number the status bar draws. _UIBatteryView keeps the fill fraction (0.0..1.0) in
 * chargePercent; it is set through setChargePercent: and read back for layout. Darwin feeds it from
 * BatteryCenter / IOPowerSources, which is empty on this phone, so without us it sits near zero
 * (the "1%" the user saw). We override both sides: setChargePercent: so the stored value is ours
 * no matter who writes it, and the getter so any layout path that reads it agrees.
 */
static double
battery_view_charge_percent(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_battery_view_charge_percent ? original_battery_view_charge_percent(self, sel) : 0.0;
}

static void
battery_view_set_charge_percent(id self, SEL sel, double p)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_charge_percent(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? (double)soc / 100.0 : p);
}

/* The big charging ring on the lock screen (CoverSheet) reads its fill level the same way. */
static double
ring_charging_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_ring_charging_level ? original_ring_charging_level(self, sel) : 0.0;
}

/* Keep SpringBoard's normal battery observers awake while the XNU cache changes. */
static void
battery_post_notifications(void)
{
	Class uidev = objc_getClass("UIDevice");
	Class notification_center = objc_getClass("NSNotificationCenter");
	id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
	id center = notification_center ? ((id (*)(Class, SEL))objc_msgSend)(notification_center,
	    sel_registerName("defaultCenter")) : nil;

	if (center != nil && !battery_power_source()) {
		SEL post = sel_registerName("postNotificationName:object:");
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), device);
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), device);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		battery_post_notifications();
	});
}

/* ---- the lock screen's clock without a GPU ------------------------------------------------------- */

#define HAKIOS_GL "/hakios/lib/libhakios-gl.dylib"

/* Does the window server draw with OpenGL ES? The same question, asked the same way, as opengl_es() in inject.c. */
static bool
gpu_draws(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;

	if (access(HAKIOS_GL, R_OK) != 0) {
		return false;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				return argument[3] != '0';
			}
		}
	}
	gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
	if (gpu != 0) {
		IOObjectRelease(gpu);
	}
	return gpu != 0;
}

/*
 * The clock of the lock screen is a "vibrant" view (BSUIVibrancyEffectView in BaseBoardUI): its
 * digits are not drawn, they are a mask -- a copy of them through a colour matrix that keeps red
 * as alpha -- through which the filter vibrantColorMatrix lets the wallpaper behind come out
 * lighter; and a gradient over the whole screen, red at the top, tones the wallpaper down the
 * same way. On the GPU that is what is seen (eagl.c draws the two filters). CoreAnimation's
 * software renderer shows neither: the digits come out red, and the top of the wallpaper as it
 * was. Why was not found out; that renderer is in QuartzCore, not here.
 * Such views have a switch, the user default BSUIVibrancyEffectViewDisabled: with it they show
 * their content as it is drawn, the clock in plain white. It is set for this run of SpringBoard
 * alone (nothing is written), and only where the software renderer draws.
 *
 * gpu_draws() asks about OpenGL ES (libhakios-gl), not about the Metal device the window server has on the phone, so
 * there it says no and the clock was plain. Boot-arg clock_vibrancy=1 leaves the views as iOS has them (the vibrant
 * clock and the toned-down wallpaper, drawn by the window server's Metal); with metal=1 that is the default (clock_vibrancy=0:
 * plain white, as before).
 */
static bool boot_arg_is_set(const char *word);

static void
plain_vibrancy(void)
{
	/* the window server draws with Metal (boot-arg metal=1, the davinci default): the vibrant clock is drawn right
	 * there (run 190310, 2026-12-15), so it is left as iOS has it unless clock_vibrancy=0 asks for the plain one */
	if (boot_arg_is_set("clock_vibrancy=1") || (boot_arg_is_set("metal=1") && !boot_arg_is_set("clock_vibrancy=0"))) {
		/* the key an earlier boot set is in the restored /private/var (var_store), so take it out, not only leave it */
		CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), NULL, kCFPreferencesCurrentApplication);
		CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
		say("hakios: SpringBoard: vibrant views left as iOS draws them (Metal or clock_vibrancy=1; the saved switch removed)\n");
		return;
	}
	if (gpu_draws()) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
	say("hakios: SpringBoard: no GPU draws, vibrant views are plain (the lock screen's clock is white)\n");
}

/* ---- the lock screen's clock, traced ----------------------------------------------------------- */

/*
 * boot-arg clock_trace=1 says, every 10 s for two minutes, which views make the lock screen's clock and how they stand. A diagnostic, off by default (run 213100: the poster's date and quick actions are drawn, the time is not). Every 10 s
 * for two minutes it walks the windows and, under each view whose class name holds "Prominent" (CSProminentDisplayView,
 * CSProminentTimeView ...), says for the view and its subviews up to 8 deep: class, hidden, alpha, frame, the layer's
 * class, opacity, compositing filter, filters, background filters and mask, and where the class answers them the
 * text, the font, usesGlassMaterial and the style the poster gave; under each view, the layers that back no view
 * (SwiftUI's and RenderBox's, "[layer]": class, hidden, opacity, place, contents or not, filters, mask). That tells which
 * view draws the digits and whether it is there, visible and through which filter. Nothing is changed. Getters are
 * called only where the class has them with an object (or BOOL) return type, so an NSInteger "style" is not read as one.
 */
/* the answer of NAME when OBJECT's class implements it with the return type TYPE ('@' an object, 'B' a BOOL), else 0:
 * a getter of another type (an NSInteger "style", say) is never called as one returning an object */
static bool
ct_has(id object, const char *name, char type)
{
	Method method = object != nil ? class_getInstanceMethod(object_getClass(object), sel_registerName(name)) : NULL;
	const char *types = method != NULL ? method_getTypeEncoding(method) : NULL;

	if (types == NULL) {
		return false;
	}
	while (*types == 'r' || *types == 'n' || *types == 'N' || *types == 'o' || *types == 'O' || *types == 'R' || *types == 'V') {
		types++;
	}
	return *types == type || (type == 'B' && *types == 'c');
}

static id
ct_get(id object, const char *name)
{
	return ct_has(object, name, '@') ? ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(name)) : nil;
}

static void
ct_text(id object, char *out, size_t size)
{
	id description = ct_get(object, "description");
	const char *utf8 = description != nil ? ((const char *(*)(id, SEL))objc_msgSend)(description, sel_registerName("UTF8String")) : NULL;

	snprintf(out, size, "%s", utf8 != NULL ? utf8 : "-");
	for (char *at = out; *at != '\0'; at++) {
		if (*at == '\n' || *at == '\r') {
			*at = ' ';   /* one console line each */
		}
	}
}

/* the layers under LAYER that back no view (SwiftUI's and RenderBox's, where the digits are drawn), up to 6 deep */
static void
ct_layers(id layer, int depth, int indent, int *budget)
{
	Class view_class = objc_getClass("UIView");
	id sublayers = ct_get(layer, "sublayers");
	unsigned long count = sublayers != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	for (unsigned long i = 0; depth < 6 && i < count && *budget > 0; i++) {
		id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		id delegate = ct_get(sub, "delegate");
		char a[200], b[200], c[200], d[200];

		if (delegate != nil && view_class != Nil &&
		    ((BOOL (*)(id, SEL, Class))objc_msgSend)(delegate, sel_registerName("isKindOfClass:"), view_class)) {
			continue;   /* a view's layer: said with its view */
		}
		(*budget)--;
		CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		CGPoint position = ((CGPoint (*)(id, SEL))objc_msgSend)(sub, sel_registerName("position"));
		ct_text(ct_get(sub, "compositingFilter"), a, sizeof(a));
		ct_text(ct_get(sub, "filters"), b, sizeof(b));
		ct_text(ct_get(sub, "backgroundFilters"), c, sizeof(c));
		ct_text(ct_get(sub, "mask"), d, sizeof(d));
		say("hakios: clock_trace: %*s[layer] %s hidden=%d opacity=%.2f at=%.0f,%.0f %.0fx%.0f contents=%s comp=%s filters=%s bgfilters=%s mask=%s\n",
		    indent * 2, "", object_getClassName(sub), ((BOOL (*)(id, SEL))objc_msgSend)(sub, sel_registerName("isHidden")),
		    (double)((float (*)(id, SEL))objc_msgSend)(sub, sel_registerName("opacity")), position.x, position.y, bounds.size.width,
		    bounds.size.height, ct_get(sub, "contents") != nil ? "yes" : "no", a, b, c, d);
		ct_layers(sub, depth + 1, indent + 1, budget);
	}
}

static void
ct_view(id view, int depth, int *budget)
{
	char a[200], b[200], c[200], d[200];

	if (*budget <= 0) {
		return;
	}
	(*budget)--;

	id layer = ct_get(view, "layer");
	CGRect frame = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("frame"));
	BOOL hidden = ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_registerName("isHidden"));
	double alpha = ((double (*)(id, SEL))objc_msgSend)(view, sel_registerName("alpha"));
	id subviews = ct_get(view, "subviews");
	unsigned long count = subviews != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(subviews, sel_registerName("count")) : 0;

	ct_text(ct_get(layer, "compositingFilter"), a, sizeof(a));
	ct_text(ct_get(layer, "filters"), b, sizeof(b));
	ct_text(ct_get(layer, "backgroundFilters"), c, sizeof(c));
	ct_text(ct_get(layer, "mask"), d, sizeof(d));
	say("hakios: clock_trace: %*s%s hidden=%d alpha=%.2f frame=%.0f,%.0f %.0fx%.0f layer=%s opacity=%.2f comp=%s filters=%s bgfilters=%s mask=%s\n",
	    depth * 2, "", object_getClassName(view), hidden, alpha, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height,
	    layer != nil ? object_getClassName(layer) : "-", layer != nil ? (double)((float (*)(id, SEL))objc_msgSend)(layer, sel_registerName("opacity")) : 0.0,
	    a, b, c, d);
	if (ct_get(view, "text") != nil || ct_get(view, "font") != nil) {
		ct_text(ct_get(view, "text"), a, sizeof(a));
		ct_text(ct_get(view, "font"), b, sizeof(b));
		say("hakios: clock_trace: %*s  text=%s font=%s\n", depth * 2, "", a, b);
	}
	if (ct_has(view, "usesGlassMaterial", 'B')) {
		say("hakios: clock_trace: %*s  usesGlassMaterial=%d\n", depth * 2, "",
		    ((BOOL (*)(id, SEL))objc_msgSend)(view, sel_registerName("usesGlassMaterial")));
	}
	static const char *const styles[] = { "titleStyleConfiguration", "titleContentStyle", "contentStyle", "style", "timeStyle", "titleStyle" };
	for (unsigned i = 0; depth <= 1 && i < sizeof(styles) / sizeof(styles[0]); i++) {
		id style = ct_get(view, styles[i]);
		if (style != nil) {
			ct_text(style, a, sizeof(a));
			say("hakios: clock_trace: %*s  %s=%s\n", depth * 2, "", styles[i], a);
		}
	}
	ct_layers(layer, 0, depth + 1, budget);
	if (depth < 8) {
		for (unsigned long i = 0; i < count; i++) {
			ct_view(((id (*)(id, SEL, unsigned long))objc_msgSend)(subviews, sel_registerName("objectAtIndex:"), i), depth + 1, budget);
		}
	}
}

static void
ct_find(id view, int depth, int *found)
{
	if (strstr(object_getClassName(view), "Prominent") != NULL) {
		int budget = 200;

		(*found)++;
		ct_view(view, 0, &budget);
		return;
	}
	id subviews = ct_get(view, "subviews");
	unsigned long count = subviews != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(subviews, sel_registerName("count")) : 0;

	for (unsigned long i = 0; depth < 40 && i < count; i++) {
		ct_find(((id (*)(id, SEL, unsigned long))objc_msgSend)(subviews, sel_registerName("objectAtIndex:"), i), depth + 1, found);
	}
}

static void
clock_trace(int round)
{
	Class window_class = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window_class != Nil && class_getClassMethod(window_class, all) != NULL ?
	    ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window_class, all, YES, NO) : nil;
	unsigned long count = windows != nil ? ((unsigned long (*)(id, SEL))objc_msgSend)(windows, sel_registerName("count")) : 0;
	int found = 0;

	say("hakios: clock_trace: round %d, %lu windows\n", round, count);
	for (unsigned long i = 0; i < count; i++) {
		ct_find(((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i), 0, &found);
	}
	say("hakios: clock_trace: round %d, %d prominent views\n", round, found);
	if (round < 12) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			clock_trace(round + 1);
		});
	}
}

static void
clock_trace_install(void)
{
	if (!boot_arg_is_set("clock_trace=1")) {
		return;
	}
	say("hakios: SpringBoard: clock_trace=1 (the lock screen's prominent views said every 10 s, 12 times, from 30 s on)\n");
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		clock_trace(1);
	});
}

/* ---- the side button's long press ---------------------------------------------------------------- */

/*
 * -[SBLockHardwareButton longPress:] is what the side button's long press recognizer calls: Siri
 * (here, its "turn on Siri" sheet, nobody having turned it on). The recognizer is a timer of
 * SpringBoard's own: started when the main thread sees the press, stopped when it sees the release
 * -- and a release it has not got round to is no release. A press of the side button with the
 * display off wakes the display from inside the handling of that very press, which on an iPhone
 * takes no time. Here it takes as long as the software renderer needs for the first picture of the
 * lock screen: a tenth of a second on the phone, a second under QEMU. That is longer than a long
 * press, so there every wake by the button (and by a tap, which is a press of that button made in
 * inject.c) ended with Siri's sheet over the lock screen, however short the press had been.
 * Where the button's events come from -- inject.c, in backboardd -- it is known whether the button
 * is still held; a long press of a button that is not is dropped here.
 */
#define GESTURE_BEGAN                   1       /* UIGestureRecognizerState */
#define GESTURE_ENDED                   3       /* and cancelled, failed after it */

static void (*original_lock_long_press)(id self, SEL selector, id recognizer);

static bool
lock_button_held(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return true;
	}
	/* 1 = released; held, or not known: as SpringBoard has it */
	return notify_get_state(token, &state) != NOTIFY_STATUS_OK || state != 1;
}

static void
lock_long_press(id self, SEL selector, id recognizer)
{
	static bool dropping;
	SEL state_selector = sel_registerName("state");
	long state = recognizer != NULL && class_getInstanceMethod(object_getClass(recognizer), state_selector) != NULL ?
	    ((long (*)(id, SEL))objc_msgSend)(recognizer, state_selector) : 0;

	if (state == GESTURE_BEGAN) {
		dropping = !lock_button_held();
		if (dropping) {
			say("hakios: SpringBoard: a long press of the side button, which was released long ago: dropped\n");
		}
	}
	if (dropping) {
		if (state >= GESTURE_ENDED) {
			dropping = false;
		}
		return;
	}
	original_lock_long_press(self, selector, recognizer);
}

/* ---- remote control ------------------------------------------------------------------------------ */

#define UNLOCK_SOURCE_COVER_SHEET       24      /* what the lock screen itself passes */

static void
unlock(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	SEL unlock_ui = sel_registerName("unlockUIFromSource:withOptions:");
	id manager;

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL ||
	    class_getInstanceMethod(cls, unlock_ui) == NULL) {
		say("hakios: unlock: SBLockScreenManager is not what it was\n");
		return;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	if (manager == NULL) {
		say("hakios: unlock: no lock screen manager yet\n");
	} else if (!((BOOL (*)(id, SEL))objc_msgSend)(manager, locked)) {
		say("hakios: unlock: not locked\n");
	} else {
		BOOL done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, UNLOCK_SOURCE_COVER_SHEET, NULL);

		say("hakios: unlock: asked, answer %d\n", done);
	}
}

/*
 * The poster switcher: on Darwin 16 a long press on the lock screen's wallpaper shrinks it into a
 * row of posters to choose from or customize. The row is PosterBoard's, an application scene of
 * that process which the lock screen hosts (CSPosterSwitcherViewController, a CALayerHost of the
 * context of PosterBoard's window over an opaque black layer). PosterBoard does lay it out -- its
 * window has the posters, "Customize" and "+", the hosted context is that window's, the scene is
 * in the foreground -- but the window server draws nothing of that context, with either
 * renderer, so what is left is the black layer under it, until a swipe up takes the switcher
 * away. Why is not known: the display is not in secure mode, SpringBoard counts the user as
 * authenticated, the same nesting of hosted contexts works for the wallpaper itself.
 * Until it is, the switcher is not offered, the way SpringBoard itself withholds it where it has
 * none (an iPad, Guided Access): its policy says the capability is not there, and the long press
 * does nothing.
 *
 * iOS 27 (HAKIOS_POSTER_SWITCHER=1, darwin/userland/inj26.sh): offered as iOS offers it. There the long
 * press restarted SpringBoard ("process was nil" in -[SBApplicationSceneUpdateTransaction
 * _notifyObserversOfClientConnection:]) as long as PosterBoard ran as a system daemon, a process
 * FrontBoard did not know; it is a launch angel again (darwin/tools/mkimage26.py), started in the user's
 * domain as on an iPhone, and the switcher opens: the row of posters with "Customize" and "+", and a
 * swipe up takes it away. Boot-arg poster_switcher=0 withholds it, poster_switcher=1 offers it.
 */
#ifndef HAKIOS_POSTER_SWITCHER
#define HAKIOS_POSTER_SWITCHER  0
#endif
static BOOL (*original_poster_switcher_allowed)(id self, SEL selector, id *explanation);

static BOOL
poster_switcher_allowed(id self, SEL selector, id *explanation)
{
	static int wanted = -1;         /* offered as iOS offers it: HAKIOS_POSTER_SWITCHER, or boot-arg poster_switcher=0/1 */

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at = NULL;

		wanted = HAKIOS_POSTER_SWITCHER;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			for (at = strstr(args, "poster_switcher="); at != NULL && at != args && at[-1] != ' ';
			    at = strstr(at + 1, "poster_switcher=")) {
			}
		}
		if (at != NULL && (at[16] == '0' || at[16] == '1')) {
			wanted = at[16] == '1';
		}
	}
	if (wanted && original_poster_switcher_allowed != NULL) {
		return original_poster_switcher_allowed(self, selector, explanation);
	}
	if (explanation != NULL) {
		*explanation = (id)CFSTR("the poster switcher is not shown here (see inject_sb.c)");
	}
	return NO;
}

/*
 * What SpringBoard has put on the screen, as CoreAnimation has it: every layer of every window, a
 * line each -- class and name, place, opacity, what it shows (an image, a colour, another
 * process's layers), and what is done to it: its filters by type with their inputs, in order,
 * the compositing filter, the mask. That is where a picture that comes out wrong on one renderer
 * and right on another is described: the same description goes to both.
 */
#define SEND(type, object, name)        ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_registerName(name))
#define SEND1(type, object, name, argument_type, argument) \
	((type (*)(id, SEL, argument_type))objc_msgSend)((id)(object), sel_registerName(name), argument)

static const char *layers_of = "";               /* in another program than SpringBoard: " of" and its name */

static const char *
text_of(id object)
{
	id text = object ? SEND(id, object, "description") : NULL;

	return text ? SEND(const char *, text, "UTF8String") : "-";
}

/*
 * The switcher of running applications lays a wash of wallpaper over every card behind the front
 * one, above the dimming: -[SBAppSwitcherPageView _createOrDestroyWallpaperOverlayView] makes it,
 * PaperBoardUI fills it from the image provider of the wallpaper, and the result is drawn at about
 * fifteen per cent (the layer tree: SBWallpaperEffectView at opacity 0.1497 -> PBUIFakeBlurView ->
 * PBUIWallpaperView -> PBUISnapshotReplicaView -> a UIImageView).
 *
 * Here there is no picture of the wallpaper to put in it. The wallpaper itself is drawn live by
 * PosterBoard, in another process, and hosted into SpringBoard's layer tree; SpringBoard has no
 * bitmap of it, and nothing ever bakes one -- after three and a half minutes of an idle phone
 * /var/mobile/Library holds sixty directories and not one of them is PaperBoard, PosterBoard or
 * Wallpaper. So the provider hands over a placeholder: 846 x 1827 pixels of one colour,
 * (179, 77, 179), which CoreAnimation compresses to ASTC and draws over the two cards on the left
 * at 14.9 per cent. That is what made them purple instead of merely dimmed.
 *
 * The dimming itself is right and stays: two draws of a flat black at 11.4 per cent, which is the
 * shadow one expects to see. Only the wash is left out, because a wash of a colour that is not the
 * wallpaper's is worse than no wash at all. When something here can give PaperBoardUI a real
 * picture of the wallpaper, this hook is what should go -- and until then switcher_wallpaper=1
 * among the boot-args puts it back as Darwin asks for it, so that whoever works on the wallpaper can
 * see at once whether their picture arrives, without rebuilding an image to find out.
 */
static void (*original_switcher_wallpaper_overlay)(id self, SEL selector);

static void
switcher_wallpaper_overlay(id self, SEL selector)
{
	static int wanted = -1;         /* boot-arg switcher_wallpaper=1: have it back, placeholder and all */
	static unsigned told;

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "switcher_wallpaper=1")) != NULL && (at == args || at[-1] == ' ');
	}
	if (told++ == 0) {
		say("hakios: the switcher's wash of wallpaper is %s\n", wanted ?
		    "drawn as Darwin asks (switcher_wallpaper=1)" : "left out: there is no picture of the wallpaper for it");
	}
	if (wanted) {
		original_switcher_wallpaper_overlay(self, selector);
	}
}

/*
 * SIRI'S ORB, which is where SpringBoard dies on this port.
 *
 * -[SpringBoard applicationDidFinishLaunching:] builds the banner manager, which builds
 * SBAssistantController, which builds Siri's presentation controller, whose -prewarmOrbViewShaders
 * makes a SUICOrbView whose -_updateMetalTextureRasterSize: asks Metal for something Metal will not
 * give: _MTLReportFailure, then abort. 48 times in the boot of 21 October, every 8.3 seconds, with
 * backboardd alive throughout for the first time.
 *
 * The message Metal reported is in none of our logs -- SpringBoard's own os_log output never
 * reaches them, where backboardd's did -- so this stands one frame above the fall and says what the
 * process has to work with: whether MTLCreateSystemDefaultDevice() answers in SpringBoard at all,
 * and with which class. That one line separates two very different diseases: our device never
 * reaching this process, and our device reaching it and refusing something.
 *
 * With siri_orb=0 among the boot-args the prewarm is skipped. That fixes nothing and is not meant
 * to: it asks what SpringBoard does NEXT, which is the only way to see the wall behind this one
 * while this one still stands.
 */
static void (*original_prewarm_orb_view_shaders)(id self, SEL selector);

static bool
boot_arg_is_set(const char *word)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
	    (at = strstr(args, word)) != NULL && (at == args || at[-1] == ' ');
}

static void
prewarm_orb_view_shaders(id self, SEL selector)
{
	static int skip = -1;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id device = create ? create() : nil;

	if (skip < 0) {
		skip = boot_arg_is_set("siri_orb=0");
	}
	if (create == NULL) {
		say("hakios: Siri's orb: MTLCreateSystemDefaultDevice is not even a symbol here\n");
	} else {
		say("hakios: Siri's orb prewarms its shaders; MTLCreateSystemDefaultDevice() = %s\n",
		    device ? object_getClassName(device) : "nil");
	}
	if (skip) {
		say("hakios: Siri's orb: the prewarm is skipped (siri_orb=0), so what follows is the next wall\n");
		return;
	}
	original_prewarm_orb_view_shaders(self, selector);
	say("hakios: Siri's orb: the prewarm RETURNED -- it did not abort this time\n");
}

/*
 * The "Wallet Would Like to Send You Notifications" alert, which every boot shows over the home screen
 * (/private/var holds the answer, but the alert came back after "Don't Allow" all the same), is
 * SpringBoard's own: SpringBoard.framework links UserNotificationsServer, where the alert controllers
 * are (usernotificationsd links only UserNotificationsServices, so it is not the daemon's).
 * Every request goes through -[UNSAuthorizationAlertController
 * requestAuthorizationForBundleIdentifier:displayName:usageDescription:withResult:], which
 * the notification, critical-alert and delivery controllers inherit; it shows the alert (a
 * CFUserNotification) and answers `withResult`, a void (^)(NSInteger), when a button is pressed:
 * __UNSAuthorizationAlertResponseHandler maps CFUserNotification's response 1 ("Don't Allow") to 0,
 * 2 ("Allow") to 1 and anything else (dismissed) to -1, and -_queue_sendResponse:forBundleIdentifier:
 * hands that on to the blocks. So the replacement answers 1 at once, without an alert, as a tap on
 * "Allow" would, and the service records "authorized". One line per request: "notif: BUNDLE allowed".
 * Boot-arg notif_ask=1 puts the alert back. (27.2, 24B119; the address is from the cache's local symbols.)
 */
#if defined(HAKIOS_IOS27)
static void (*original_request_authorization)(id self, SEL selector, id bundle_id, id name, id usage, id result);

static void
request_authorization(id self, SEL selector, id bundle_id, id name, id usage, id result)
{
	static int ask = -1;

	if (ask < 0) {
		ask = boot_arg_is_set("notif_ask=1");
	}
	if (ask || result == NULL) {
		original_request_authorization(self, selector, bundle_id, name, usage, result);
		return;
	}
	say("hakios: notif: %s allowed\n", text_of(bundle_id));
	((void (^)(long))result)(1);
}

static void
install_notification_auto_allow(void)
{
	static bool tried;

	if (tried || objc_getClass("UNSAuthorizationAlertController") == NULL) {
		return;
	}
	tried = true;
	replace_method("UNSAuthorizationAlertController",
	    "requestAuthorizationForBundleIdentifier:displayName:usageDescription:withResult:", 0x228533f0cUL,
	    (IMP)request_authorization, (IMP *)&original_request_authorization);
}
#else
static void
install_notification_auto_allow(void)
{
}
#endif

/*
 * The notification light (boot-arg led=3: the kernel's /dev/hakios-led, board/led.c; without the node nothing here
 * is changed). iOS has no notification light: a notification posted while the UI is locked is written to the
 * kernel as 1, an unlock as 0. The kernel shows it only while the display is off, so a notification that wakes the
 * display shows once that goes dark again, and stays until an unlock. Events only: no timer, nothing polled.
 * -[NCNotificationDispatcher postNotificationWithRequest:] is in 27.2's UserNotificationsKit (the cache's local
 * symbols); replaced by name, only with the type it is expected to have.
 */
static void (*original_post_notification)(id self, SEL selector, id request);
static int led_fd = -1;

static void
led_write(uint32_t notification)
{
	if (write(led_fd, &notification, sizeof(notification)) != sizeof(notification)) {
		say("hakios: led: /dev/hakios-led not written\n");
	}
}

static bool
ui_locked(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	id manager;

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL) {
		return false;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	return manager != NULL && ((BOOL (*)(id, SEL))objc_msgSend)(manager, locked);
}

static void
post_notification(id self, SEL selector, id request)
{
	original_post_notification(self, selector, request);
	/* (on the main queue: the dispatcher's own may be another, and SpringBoard's lock state is the main thread's) */
	dispatch_async(dispatch_get_main_queue(), ^{
		if (ui_locked()) {
			led_write(1);
		}
	});
}

static void
install_notification_light(void)
{
	Class cls = objc_getClass("NCNotificationDispatcher");
	Method method = cls == NULL ? NULL : class_getInstanceMethod(cls, sel_registerName("postNotificationWithRequest:"));
	const char *type = method == NULL ? NULL : method_getTypeEncoding(method);
	int token;

	if (access("/dev/hakios-led", F_OK) != 0) {
		return;
	}
	if (type == NULL || strcmp(type, "v24@0:8@16") != 0 || (led_fd = open("/dev/hakios-led", O_WRONLY)) < 0) {
		say("hakios: led: the notification light is NOT fed (method type %s)\n", type != NULL ? type : "none: not found");
		return;
	}
	/* (stored first: another thread can post at once) */
	original_post_notification = (void (*)(id, SEL, id))method_getImplementation(method);
	method_setImplementation(method, (IMP)post_notification);
	notify_register_dispatch("com.apple.springboard.lockstate", &token, dispatch_get_main_queue(), ^(int t) {
		uint64_t locked = 1;

		if (notify_get_state(t, &locked) == NOTIFY_STATUS_OK && locked == 0) {
			led_write(0);
		}
	});
	say("hakios: led: notifications on a locked phone light the notification light\n");
}

/*
 * SiriUIActivation arrives only when SpringBoard first wants Siri, which is after everything else
 * this library replaces at startup. So this waits for the class rather than for a named image: the
 * notifier runs once per image already loaded and once per image afterwards, and the first time the
 * class is there the replacement goes in.
 */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	static bool tried;      /* (once: an address that did not match the first time will not match on a later image) */

	install_notification_auto_allow();

	if (tried || objc_getClass("SiriPresentationViewController") == NULL) {
		return;
	}
	tried = true;
	replace_method("SiriPresentationViewController", "prewarmOrbViewShaders", 0x1f0144c30UL, (IMP)prewarm_orb_view_shaders,
	    (IMP *)&original_prewarm_orb_view_shaders);
	say("hakios: Siri's orb: the prewarm is %s\n",
	    original_prewarm_orb_view_shaders ? "watched" : "NOT watched (the address moved)");
}

static void
layer_filter(id filter, const char *what, int depth)
{
	static const char *const inputs[] = { "inputColorMatrix", "inputRadius", "inputAmount", "inputColor", "inputAngle",
		                              "inputPremultipliedValues", "inputNormalizeEdges", "inputReversed" };
	char line[1024];
	size_t n;

	if (!class_respondsToSelector(object_getClass(filter), sel_registerName("type"))) {
		say("hakios: layers%s: %*s  %s %s\n", layers_of, 2 * depth, "", what, text_of(filter));     /* a name alone */
		return;
	}
	n = (size_t)snprintf(line, sizeof(line), "%s %s \"%s\"%s", what, text_of(SEND(id, filter, "type")),
	    text_of(SEND(id, filter, "name")), SEND(BOOL, filter, "isEnabled") ? "" : " (disabled)");
	for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]) && n < sizeof(line); i++) {
		id key = SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, inputs[i]);
		id value = SEND1(id, filter, "valueForKey:", id, key);
		float m[20];

		if (value == NULL) {
			continue;
		}
		if (i == 0 && class_respondsToSelector(object_getClass(value), sel_registerName("CAColorMatrixValue"))) {
			SEND1(void, value, "getValue:", void *, m);
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s [%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g | "
			    "%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g]", inputs[i], m[0], m[1], m[2], m[3], m[4], m[5], m[6],
			    m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], m[16], m[17], m[18], m[19]);
		} else {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s %s", inputs[i], text_of(value));
		}
	}
	say("hakios: layers%s: %*s  %s\n", layers_of, 2 * depth, "", line);
}

/* (what snprintf says it would have written, held to the buffer: else the next size left wraps round) */
#define HELD_MORE(n) ((n) = (n) >= sizeof(more) ? sizeof(more) - 1 : (n))
/*
 * How deep layer_line() goes: each level is a frame of more than a kilobyte and a half (more, flat) on the main
 * thread's stack, which is 1 MB; a tree (or a chain of masks) deeper than this is said to be, not walked.
 */
#define LAYERS_DEPTH_MAX 128

static void
layer_line(id layer, const char *role, int depth)
{
	struct { double x, y, w, h; } frame = SEND(typeof(frame), layer, "frame");
	const char *class_name = object_getClassName(layer);
	id contents = SEND(id, layer, "contents"), filters = SEND(id, layer, "filters"), mask = SEND(id, layer, "mask");
	id compositing = SEND(id, layer, "compositingFilter"), sublayers = SEND(id, layer, "sublayers");
	id background = SEND(id, layer, "backgroundFilters");
	void *colour = SEND(void *, layer, "backgroundColor");
	char more[1024] = "";
	size_t n = 0;

	if (SEND(BOOL, layer, "isHidden")) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HIDDEN"); HELD_MORE(n);
	}
	if (contents != NULL) {
		id text = (id)CFCopyDescription((CFTypeRef)contents);
		const char *from = text_of(text);
		char flat[300];
		size_t k = 0;

		/*
		 * What a CGImage says about itself runs over several lines -- its colour space, how big
		 * it is, how its pixels are laid out -- and all of that is worth having on the one line,
		 * because the size and the colour space are the first things to look at when a picture
		 * comes out wrong. Every run of spaces and newlines becomes one space.
		 */
		while (from != NULL && *from != 0 && k + 1 < sizeof(flat)) {
			if (*from == ' ' || *from == '\n' || *from == '\t' || *from == '\r') {
				if (k > 0 && flat[k - 1] != ' ') {
					flat[k++] = ' ';
				}
				from++;
				continue;
			}
			flat[k++] = *from++;
		}
		flat[k] = 0;
		n += (size_t)snprintf(more + n, sizeof(more) - n, " contents %s", flat); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (contents != NULL && class_respondsToSelector(object_getClass(layer), sel_registerName("contentsMultiplyColor")) &&
	    SEND(void *, layer, "contentsMultiplyColor") != NULL) {
		id text = (id)CFCopyDescription(SEND(void *, layer, "contentsMultiplyColor"));
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " times %.40s", numbers ? numbers : "?"); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (colour != NULL) {
		id text = (id)CFCopyDescription(colour);
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " colour %.40s", numbers ? numbers : "?"); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (strcmp(class_name, "CAPortalLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " PORTAL of %p%s%s", (void *)SEND(id, layer, "sourceLayer"),
		    SEND(BOOL, layer, "hidesSourceLayer") ? " (hides it)" : "", SEND(BOOL, layer, "matchesOpacity") ? " (its opacity)" : ""); HELD_MORE(n);
	} else if (strcmp(class_name, "CABackdropLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " BACKDROP group \"%s\" scale %g%s", text_of(SEND(id, layer, "groupName")),
		    SEND(double, layer, "scale"), SEND(BOOL, layer, "captureOnly") ? " (capture only)" : ""); HELD_MORE(n);
	} else if (strcmp(class_name, "CAGradientLayer") == 0) {
		struct { double x, y; } from = SEND(typeof(from), layer, "startPoint"), to = SEND(typeof(to), layer, "endPoint");
		id colours = SEND(id, layer, "colors");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " GRADIENT %s from %g,%g to %g,%g at %.40s:", text_of(SEND(id, layer, "type")),
		    from.x, from.y, to.x, to.y, text_of(SEND(id, layer, "locations"))); HELD_MORE(n);
		for (long i = 0; colours != NULL && i < SEND(long, colours, "count") && n < sizeof(more); i++) {
			id text = (id)CFCopyDescription((CFTypeRef)SEND1(id, colours, "objectAtIndex:", long, i));
			const char *numbers = strstr(text_of(text), "( ");

			n += (size_t)snprintf(more + n, sizeof(more) - n, " %.30s", numbers ? numbers : "?"); HELD_MORE(n);
			CFRelease((CFTypeRef)text);
		}
	} else if (strcmp(class_name, "CAShapeLayer") == 0) {
		void *stroke = SEND(void *, layer, "strokeColor"), *fill = SEND(void *, layer, "fillColor");
		id text_stroke = stroke ? (id)CFCopyDescription(stroke) : NULL, text_fill = fill ? (id)CFCopyDescription(fill) : NULL;
		const char *ns = text_stroke ? strstr(text_of(text_stroke), "( ") : NULL, *nf = text_fill ? strstr(text_of(text_fill), "( ") : NULL;

		n += (size_t)snprintf(more + n, sizeof(more) - n, " SHAPE line %g stroke %.30s fill %.30s ends %g-%g", SEND(double, layer,
		    "lineWidth"), ns ? ns : "-", nf ? nf : "-", SEND(double, layer, "strokeStart"), SEND(double, layer, "strokeEnd")); HELD_MORE(n);
		if (text_stroke != NULL) {
			CFRelease((CFTypeRef)text_stroke);
		}
		if (text_fill != NULL) {
			CFRelease((CFTypeRef)text_fill);
		}
	} else if (strcmp(class_name, "CALayerHost") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HOST of context %#x%s%s", SEND(unsigned, layer, "contextId"),
		    SEND(BOOL, layer, "inheritsSecurity") ? " (inherits security)" : "",
		    SEND(BOOL, layer, "rendersAsynchronously") ? " (asynchronously)" : ""); HELD_MORE(n);
	}
	{
		/* the view a layer belongs to, which is the only thing that names a layer UIKit left
		   unnamed -- and the switcher's wash of wallpaper is such a layer */
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " of %s", object_getClassName(delegate)); HELD_MORE(n);
		}
	}
	{
		id keys = SEND(id, layer, "animationKeys");

		if (SEND(BOOL, layer, "shouldRasterize")) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " RASTERIZED"); HELD_MORE(n);
		}
		for (long i = 0; keys != NULL && i < SEND(long, keys, "count") && n < sizeof(more); i++) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, "%s%s", i == 0 ? " ANIMATIONS " : ",",
			    text_of(SEND1(id, keys, "objectAtIndex:", long, i))); HELD_MORE(n);
		}
	}
	say("hakios: layers%s: %*s%s%s %p \"%s\" %g,%g %gx%g opacity %g%s\n", layers_of, 2 * depth, "", role, class_name, (void *)layer,
	    text_of(SEND(id, layer, "name")), frame.x, frame.y, frame.w, frame.h, (double)SEND(float, layer, "opacity"), more);
	for (long i = 0; filters != NULL && i < SEND(long, filters, "count"); i++) {
		layer_filter(SEND1(id, filters, "objectAtIndex:", long, i), "filter", depth);
	}
	for (long i = 0; background != NULL && i < SEND(long, background, "count"); i++) {
		layer_filter(SEND1(id, background, "objectAtIndex:", long, i), "background filter", depth);
	}
	if (compositing != NULL) {
		layer_filter(compositing, "compositing filter", depth);
	}
	if (depth >= LAYERS_DEPTH_MAX && (mask != NULL || (sublayers != NULL && SEND(long, sublayers, "count") > 0))) {
		say("hakios: layers%s: %*s  (its mask and sublayers left out: deeper than %d)\n", layers_of, 2 * depth, "",
		    LAYERS_DEPTH_MAX);
		return;
	}
	if (mask != NULL) {
		layer_line(mask, "MASK ", depth + 1);
	}
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layer_line(SEND1(id, sublayers, "objectAtIndex:", long, i), "", depth + 1);
	}
}

/* Every WKWebView under a view: whether WebKit takes it for one in the background, its web process and whether that answers. */
static void
web_views(id view, int depth)
{
	Class web = objc_getClass("WKWebView");
	id subviews;
	bool is_web = false;

	if (view == NULL || depth > 40) {
		return;
	}

	for (Class c = object_getClass(view); web != NULL && c != NULL && !is_web; c = class_getSuperclass(c)) {
		is_web = c == web;
	}
	if (is_web) {
		SEL background = sel_registerName("_isBackground"), pid = sel_registerName("_webProcessIdentifier");
		SEL responsive = sel_registerName("_webProcessIsResponsive");

		say("hakios: layers%s: a WKWebView %p: in the background %s, web process %d, responsive %s, in a window %s, hidden %s\n",
		    layers_of, (void *)view, class_respondsToSelector(object_getClass(view), background) ?
		    (SEND(BOOL, view, "_isBackground") ? "YES" : "no") : "?", class_respondsToSelector(object_getClass(view), pid) ?
		    SEND(int, view, "_webProcessIdentifier") : -1, class_respondsToSelector(object_getClass(view), responsive) ?
		    (SEND(BOOL, view, "_webProcessIsResponsive") ? "yes" : "NO") : "?", SEND(id, view, "window") ? "yes" : "NO",
		    SEND(BOOL, view, "isHidden") ? "YES" : "no");
	}
	subviews = SEND(id, view, "subviews");
	for (long i = 0; subviews != NULL && i < SEND(long, subviews, "count"); i++) {
		web_views(SEND1(id, subviews, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
layers(void)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id application = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id authentication = application && class_respondsToSelector(object_getClass(application),
	    sel_registerName("authenticationController")) ? SEND(id, application, "authenticationController") : NULL;

	say("hakios: layers%s: %ld windows\n", layers_of, windows ? SEND(long, windows, "count") : 0L);
	if (authentication != NULL) {
		/* (each asked only where the controller has it: Darwin 27's has no inSecureDisplayMode, and asking it ended
		 * SpringBoard, an unrecognized selector, at every com.hakios.layers) */
		Class controller = object_getClass(authentication);
		int authenticated = class_respondsToSelector(controller, sel_registerName("isAuthenticated")) ?
		    SEND(BOOL, authentication, "isAuthenticated") : -1;
		int passcode = class_respondsToSelector(controller, sel_registerName("hasPasscodeSet")) ?
		    SEND(BOOL, authentication, "hasPasscodeSet") : -1;
		int secure = class_respondsToSelector(controller, sel_registerName("inSecureDisplayMode")) ?
		    SEND(BOOL, authentication, "inSecureDisplayMode") : -1;

		say("hakios: layers: the user is %s, %s passcode, the display %s\n",
		    authenticated < 0 ? "?" : authenticated ? "authenticated" : "NOT authenticated",
		    passcode < 0 ? "? a" : passcode ? "a" : "no", secure < 0 ? "? in secure mode" : secure ? "in secure mode" : "not in secure mode");
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		id scene = class_respondsToSelector(object_getClass(w), sel_registerName("windowScene")) ? SEND(id, w, "windowScene") : NULL;
		id context = class_respondsToSelector(object_getClass(w), sel_registerName("_boundContext")) ? SEND(id, w, "_boundContext") : NULL;

		say("hakios: layers%s: window %s level %g, context %#x (%ssecure, %u commits), scene %s (activation state %ld)\n",
		    layers_of, object_getClassName(w), SEND(double, w, "windowLevel"), context ? SEND(unsigned, context, "contextId") : 0,
		    context && SEND(BOOL, context, "isSecure") ? "" : "not ", context ? (unsigned)SEND(unsigned long long, context, "commitId") : 0,
		    scene ? text_of(SEND(id, scene, "_persistenceIdentifier")) : "none", scene ? SEND(long, scene, "activationState") : -1L);
		layer_line(SEND(id, w, "layer"), "", 1);
	}
	if (application != NULL) {
		say("hakios: layers%s: the application's state %ld (0 active, 1 inactive, 2 in the background)\n", layers_of,
		    SEND(long, application, "applicationState"));
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		web_views(SEND1(id, windows, "objectAtIndex:", long, i), 0);
	}
	say("hakios: layers%s: end\n", layers_of);
}

/*
 * The switcher of running applications, on the notification com.hakios.switcher (rwtouch notify).
 * A drag up from the bottom edge is the way to it on a phone, but the touches a script puts in do
 * not reach Darwin's system gestures -- nothing comes of such a drag, not even going home -- and two
 * presses of the home button only go home (there is no home button on a phone of this shape, and
 * what is sent as one goes home and no more). SpringBoard opens it itself for anything that is
 * not a gesture (a hardware keyboard, accessibility): SBMainSwitcherControllerCoordinator, which
 * is one for the whole program, takes "activate the main switcher not interactively, from this
 * source". The source is an analytics label; zero is "none", which is what the ones that have no
 * gesture behind them pass.
 * As it stands this is not enough: with three applications running it answers that it took the
 * request (source 0, animated and not animated alike) and the screen does not change -- the
 * application in front stays, and SpringBoard says nothing more. So the switcher still cannot be
 * reached from a script; what is left to try is the transition with a window scene
 * (_activateSwitcherValidatorWithEventLabel:animated:windowScene:), which is what its own
 * gestures use.
 */
static void
switcher(void)
{
	Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
	SEL activate = sel_registerName("activateMainSwitcherNoninteractivelyWithSource:animated:");
	/* (any program can post the notification: what this build's SpringBoard has not got is not asked of it) */
	id shared = coordinator != NULL && class_getClassMethod(coordinator, sel_registerName("sharedInstance")) != NULL ?
	    SEND(id, coordinator, "sharedInstance") : NULL;
	Method method = shared != NULL ? class_getInstanceMethod(object_getClass(shared), activate) : NULL;
	char source_type[2] = "", animated_type[2] = "";

	if (method == NULL) {
		say("hakios: the switcher: %s has no %s\n",
		    coordinator != NULL ? "SBMainSwitcherControllerCoordinator" : "nothing", sel_getName(activate));
		return;
	}
	/* the source is passed as an integer and animated as a BOOL: a method that takes anything else is left alone */
	method_getArgumentType(method, 2, source_type, sizeof(source_type));
	method_getArgumentType(method, 3, animated_type, sizeof(animated_type));
	if (method_getNumberOfArguments(method) != 4 || source_type[0] == 0 || strchr("qQlLiI", source_type[0]) == NULL ||
	    (animated_type[0] != 'B' && animated_type[0] != 'c')) {
		say("hakios: the switcher: %s takes %s here; left alone\n", sel_getName(activate),
		    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
		return;
	}
	say("hakios: the switcher: opening it (%s, %s)\n", object_getClassName(shared),
	    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
	/*
	 * It answers whether it took the request. The source is an analytics label and not every one
	 * of them is allowed from every state, so they are tried in turn until one is taken.
	 */
	/*
	 * Not animated: the animated one is taken and then nothing comes of it -- the transition it
	 * starts is the gesture's to carry, and there is no gesture here.
	 */
	for (long source = 0; source < 10; source++) {
		BOOL taken = ((BOOL (*)(id, SEL, long, BOOL))objc_msgSend)(shared, activate, source, NO);

		say("hakios: the switcher: from source %ld: %s\n", source, taken ? "taken" : "refused");
		if (taken) {
			return;
		}
	}
}

/*
 * Control Center's glyphs whole from its first frames. Its modules and their parts fade in as it
 * comes down: opacity animations, mostly springs that take up to a second to settle at 1. While a
 * layer's opacity is below 1, the window server's OpenGL ES renderer draws the vibrant glyphs in it
 * from a flattened copy that lacks the strokes composited against what is behind them, and draws them
 * whole only at full opacity: the strokes of the media controls, orientation lock, screen mirroring
 * and Focus came in only when the springs had settled, at the end of the presentation. (On an iPhone
 * they are whole all along.) So in Control Center's window an opacity animation is replaced with an
 * eased-out fade of cc_fade=MS between the same values: the modules still fade in and out, and are at
 * full opacity, glyphs whole, after a few frames. Off by default (Darwin's own animations stay as they
 * are; the real fix belongs in the drawing, not in the animations): a workaround, for checks only.
 */
#define CC_FADE_MS      0
static void (*original_add_animation_cc)(id self, SEL selector, id animation, id key);
static double cc_fade_s = CC_FADE_MS / 1000.0;
static unsigned cc_fades;

static bool
in_control_center(id layer)
{
	for (int depth = 0; layer != NULL && depth < 64; depth++) {
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL && strcmp(object_getClassName(delegate), "SBControlCenterWindow") == 0) {
			return true;
		}
		layer = SEND(id, layer, "superlayer");
	}
	return false;
}

static void
add_animation_cc(id self, SEL selector, id animation, id key)
{
	Class basic = objc_getClass("CABasicAnimation");
	id path = animation != NULL && class_respondsToSelector(object_getClass(animation), sel_registerName("keyPath")) ?
	    SEND(id, animation, "keyPath") : NULL;

	if (path != NULL && strcmp(text_of(path), "opacity") == 0 &&
	    class_respondsToSelector(object_getClass(animation), sel_registerName("fromValue")) && in_control_center(self)) {
		id fade = SEND1(id, basic, "animationWithKeyPath:", id, path);
		id ease = SEND1(id, objc_getClass("CAMediaTimingFunction"), "functionWithName:", id,
		    SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, "easeOut"));

		SEND1(void, fade, "setFromValue:", id, SEND(id, animation, "fromValue"));
		SEND1(void, fade, "setToValue:", id, SEND(id, animation, "toValue"));
		SEND1(void, fade, "setByValue:", id, SEND(id, animation, "byValue"));
		SEND1(void, fade, "setAdditive:", BOOL, SEND(BOOL, animation, "isAdditive"));
		SEND1(void, fade, "setBeginTime:", double, SEND(double, animation, "beginTime"));
		SEND1(void, fade, "setFillMode:", id, SEND(id, animation, "fillMode"));
		SEND1(void, fade, "setRemovedOnCompletion:", BOOL, SEND(BOOL, animation, "isRemovedOnCompletion"));
		SEND1(void, fade, "setDelegate:", id, SEND(id, animation, "delegate"));
		SEND1(void, fade, "setDuration:", double, cc_fade_s);
		SEND1(void, fade, "setTimingFunction:", id, ease);
		if (cc_fades++ < 3) {
			say("hakios: Control Center: an opacity animation of %.3f s (%s) made a fade of %.3f s\n",
			    SEND(double, animation, "duration"), object_getClassName(animation), cc_fade_s);
		}
		animation = fade;
	}
	original_add_animation_cc(self, selector, animation, key);
}

static void
control_center_fades(const char *arguments)
{
	const char *setting = strstr(arguments, "cc_fade=");
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (setting != NULL) {
		cc_fade_s = atof(setting + 8) / 1000.0;
	}
	if (cc_fade_s <= 0 || add == NULL) {
		return;
	}
	original_add_animation_cc = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_cc);
}

/*
 * Open the tweak loader of the package manager's prefix, when there is one. Nothing here depends on
 * it: without a prefix (or without ElleKit in it) the file is not there and this does nothing.
 * Whether its tweaks are opened is the loader's to say: not with the boot-arg notweaks=1, nor in a
 * SpringBoard started after one that did not get far past opening them (components/tweaks/inject_tweaks.c).
 */
#define HAKIOS_TWEAK_LOADER    "/hakios/lib/libhakios-tweaks.dylib"

static void
load_tweaks(void)
{
	struct stat st;

	if (stat("/var/jb/usr/lib/TweakInject", &st) != 0) {
		return;                 /* no package manager's prefix here, so no tweaks */
	}
	if (dlopen(HAKIOS_TWEAK_LOADER, RTLD_NOW | RTLD_GLOBAL) == NULL) {
		say("hakios: the tweak loader %s: %s\n", HAKIOS_TWEAK_LOADER, dlerror());
	} else {
		say("hakios: tweaks: %s opened\n", HAKIOS_TWEAK_LOADER);
	}
}

/*
 * The frame rates SpringBoard's display links ask for. After a page of the home screen settles, something of
 * SpringBoard's goes on drawing at exactly 30 a second for most of a second (its run loop and the window server's
 * frames 33.3 ms apart, tl: a and tl: g). It is UIKit's: the display link of UIViewInProcessAnimationManager, which
 * runs the animations done in the application's own process, asks for 20..30. With dl_max=1 or more (2 is the default) the rates
 * asked of that one are dropped and it runs at the panel's rate; on an iPhone with ProMotion the lower rate saves
 * power, here the panel refreshes at 120 whatever is drawn. The other display links keep what they ask (the clock's
 * 10 and 60, the motion effects' 32): run at 120 they woke SpringBoard six times as often for nothing.
 * With touch_lat=1 every display link made and every rate asked of one is said ("hakios: display link ...").
 * Also dropped (the default; dl_max=1: UIViewInProcessAnimationManager's alone) is a range that prefers less than 60 a second while it allows 60 or more: AnimationKit's spring link
 * for the home screen's pages asks 20..120 preferring 30 (AnimationKit+0x1d3b8, +0x2b21c) at a swipe's start and again as
 * the page settles, so SpringBoard drew every second panel tick for most of a second -- run 000800, 113 of the 156 late
 * frames of the second round of swipes, with the GPU idle; with it run 005007 had 52.8 fps against 48.6, swipes 56.5 and 54.4.
 * Links that allow less than 60 (the clock, motion effects) keep what they ask. dl_max=0: every rate asked is kept.
 * dl_max=3 (opt-in): also every setPreferredFramesPerSecond: under 60, from any caller, and a range with a floor of 30 or more, no
 * preferred rate and a maximum of 60 or more (30..120, 48..120), go at the default (0,0,0); in the applications too where libhakios-layers
 * is inserted (LAYERS="Preferences"). touch_lat=1 says each distinct request once, with the time of the tl: lines.
 */
typedef struct {
	float minimum, maximum, preferred;
} frame_rate_range;

static id (*original_display_link_with)(id self, SEL selector, id target, SEL action);
static void (*original_set_fps)(id self, SEL selector, long fps);
static void (*original_set_range)(id self, SEL selector, frame_rate_range range);
static bool dl_say, dl_max = true, dl_slow = true, dl_all;   /* (dl_slow: not with dl_max=1 or 0; dl_all: dl_max=3) */
static unsigned dl_said;
/*
 * touch_lat=1 says each distinct (kind, caller, rate) once, at the time of the "tl:" lines (microseconds of
 * mach_absolute_time), so that the swipes, Control Center and the applications' requests all get logged and a
 * repeating request does not fill the log: "hakios: display link P asked ... by CALLER at US". DL_SAY_MAX is the
 * number of distinct ones kept.
 */
#define DL_SAY_MAX 600
static struct { uintptr_t caller; float a, b, c; unsigned kind; } dl_seen[DL_SAY_MAX];

static uint64_t
dl_now_us(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

/* true the first time this request is seen (dl_say only; the table is racy by design: a repeat line is harmless) */
static bool
dl_first(unsigned kind, const void *caller_pc, float a, float b, float c)
{
	unsigned n = dl_said;

	for (unsigned i = 0; i < n && i < DL_SAY_MAX; i++) {
		if (dl_seen[i].kind == kind && dl_seen[i].caller == (uintptr_t)caller_pc && dl_seen[i].a == a && dl_seen[i].b == b &&
		    dl_seen[i].c == c) {
			return false;
		}
	}
	if (n >= DL_SAY_MAX) {
		return false;
	}
	dl_seen[n] = (typeof(dl_seen[0])){ (uintptr_t)caller_pc, a, b, c, kind };
	dl_said = n + 1;
	return true;
}
#define DL_FULL_FOR "UIViewInProcessAnimationManager"
static char dl_full;                    /* the key of the mark a display link made for DL_FULL_FOR carries */

/* (a mark on the link itself: UIKit makes one of these for every animation, and a list of them filled up at once) */
static bool
full_rate(id link)
{
	return dl_max && objc_getAssociatedObject(link, &dl_full) != NULL;
}

static const char *
caller(const void *address, char *buffer, size_t size)
{
	Dl_info info;
	const char *image;

	if (dladdr(address, &info) == 0 || info.dli_fname == NULL) {
		snprintf(buffer, size, "%p", address);
		return buffer;
	}
	image = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
	snprintf(buffer, size, "%s+%#lx", image, (unsigned long)((uintptr_t)address - (uintptr_t)info.dli_fbase));
	return buffer;
}

static id
display_link_with(id self, SEL selector, id target, SEL action)
{
	id link = original_display_link_with(self, selector, target, action);
	char who[256];

	if (link != NULL && target != NULL && strcmp(object_getClassName(target), DL_FULL_FOR) == 0) {
		objc_setAssociatedObject(link, &dl_full, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	}
	if (dl_say && dl_first(0, __builtin_return_address(0), 0, 0, (float)(uintptr_t)(target ? object_getClass(target) : NULL))) {
		say("hakios: display link %p made for -[%s %s] by %s at %llu\n", (void *)link, target ? object_getClassName(target) : "nil",
		    action ? sel_getName(action) : "", caller(__builtin_return_address(0), who, sizeof(who)), dl_now_us());
	}
	return link;
}

static void
set_fps(id self, SEL selector, long fps)
{
	char who[256];
	/* dl_max=3: any link asking for less than 60 a second goes at the default (0: the panel's rate), as a range preferring
	 * less is (set_range). 0 and not 60: 0 is what a link that asks for nothing has, which CA runs at the display's rate;
	 * 60 would pin a link that CA might run faster on a panel that has one. */
	const bool drop = full_rate(self) || (dl_all && fps > 0 && fps < 60);

	if (dl_say && dl_first(1, __builtin_return_address(0), (float)fps, 0, 0)) {
		say("hakios: display link %p asked for %ld a second%s by %s at %llu\n", (void *)self, fps, drop ? " (dropped)" : "",
		    caller(__builtin_return_address(0), who, sizeof(who)), dl_now_us());
	}
	original_set_fps(self, selector, drop ? 0 : fps);
}

static void
set_range(id self, SEL selector, frame_rate_range range)
{
	char who[256];

	const bool high = range.maximum == 0 || range.maximum >= 60;
	/* dl_max=3: nothing preferred, but a floor of 30 or more (30..120, 48..120): CA may run it as slowly as the floor.
	 * Rewritten to 0,0,0, the "no request" every link starts with (and the rewrite dl_max=2 proved on the spring link): CA's
	 * own choice, the panel's rate. Not to "preferred 60": that would only be right while the panel's rate is 60. */
	const bool slow = (dl_slow && range.preferred > 0 && range.preferred < 60 && high) ||
	    (dl_all && range.preferred == 0 && range.minimum >= 30 && high);

	if (dl_say && dl_first(2, __builtin_return_address(0), range.minimum, range.maximum, range.preferred)) {
		say("hakios: display link %p asked for %.0f..%.0f, %.0f a second%s by %s at %llu\n", (void *)self, range.minimum,
		    range.maximum, range.preferred, full_rate(self) || slow ? " (dropped)" : "",
		    caller(__builtin_return_address(0), who, sizeof(who)), dl_now_us());
	}
	if (full_rate(self) || slow) {
		range = (frame_rate_range){ 0, 0, 0 };
	}
	original_set_range(self, selector, range);
}

static bool
boot_arg(const char *arguments, const char *name)
{
	const char *at = strstr(arguments, name);

	return at != NULL && (at == arguments || at[-1] == ' ');
}

/*
 * The animations SpringBoard hands the window server (an application opening from its icon and closing to it, the
 * home screen coming back, folders): the window server moves them at the rate each asks for (CAAnimation's
 * preferredFrameRateRange). Through Metal (the plug-in) it keeps to that, and what asks for nothing went at 24 a
 * second -- frames exactly 41.7 ms apart with the GPU 0.3 ms busy each; through OpenGL ES it did not. With anim_max=1
 * every animation added to a layer of SpringBoard's asks for 80..120 (a copy of it: one already added is read-only,
 * and setting it raised). touch_lat=1 says the first ones and what they asked.
 */
static void (*original_add_animation)(id self, SEL selector, id animation, id key);
static unsigned anim_said;

static void
add_animation_full_rate(id self, SEL selector, id animation, id key)
{
	SEL range_of = sel_registerName("preferredFrameRateRange"), set_range_of = sel_registerName("setPreferredFrameRateRange:");

	if (animation != NULL && class_respondsToSelector(object_getClass(animation), set_range_of)) {
		frame_rate_range asked = ((frame_rate_range (*)(id, SEL))objc_msgSend)(animation, range_of);

		if (dl_say && anim_said++ < 40) {
			say("hakios: animation %s (%s) asked for %.0f..%.0f, %.0f a second\n", object_getClassName(animation),
			    key != NULL ? text_of(key) : "", asked.minimum, asked.maximum, asked.preferred);
		}
		if (asked.maximum == 0 || asked.maximum < 120 || asked.minimum < 80) {
			id copy = SEND(id, animation, "copy");

			((void (*)(id, SEL, frame_rate_range))objc_msgSend)(copy, set_range_of, (frame_rate_range){ 80, 120, 120 });
			original_add_animation(self, selector, copy, key);
			SEND(void, copy, "release");
			return;
		}
	}
	original_add_animation(self, selector, animation, key);
}

static void
animation_rates(const char *arguments)
{
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (!boot_arg(arguments, "anim_max=1") || add == NULL) {
		return;
	}
	original_add_animation = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_full_rate);
	say("hakios: SpringBoard's animations ask for 80..120 a second (anim_max=1)\n");
}

/* two type encodings alike but for the offsets and sizes in them, which are the compiler's to choose */
static bool
same_types(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (;;) {
		while (*a >= '0' && *a <= '9') a++;
		while (*b >= '0' && *b <= '9') b++;
		if (*a != *b) {
			return false;
		}
		if (*a == 0) {
			return true;
		}
		a++, b++;
	}
}

static void
display_link_rates(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class link = objc_getClass("CADisplayLink");
	Method made, fps, range;

	if (link == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	dl_say = boot_arg(arguments, "touch_lat=1");
	dl_max = !boot_arg(arguments, "dl_max=0");
	dl_slow = dl_max && !boot_arg(arguments, "dl_max=1");
	dl_all = dl_max && boot_arg(arguments, "dl_max=3");
	animation_rates(arguments);
	if (!dl_say && !dl_max) {
		return;
	}
	/* (in each, the original is kept before the replacement is set: another thread can call it at once) */
	if ((made = class_getClassMethod(link, sel_registerName("displayLinkWithTarget:selector:"))) != NULL) {
		original_display_link_with = (id (*)(id, SEL, id, SEL))method_getImplementation(made);
		method_setImplementation(made, (IMP)display_link_with);
	}
	if ((fps = class_getInstanceMethod(link, sel_registerName("setPreferredFramesPerSecond:"))) != NULL) {
		original_set_fps = (void (*)(id, SEL, long))method_getImplementation(fps);
		method_setImplementation(fps, (IMP)set_fps);
	}
	/* set_range takes the range as three floats by value: with any other argument it would pass on garbage */
	if ((range = class_getInstanceMethod(link, sel_registerName("setPreferredFrameRateRange:"))) != NULL &&
	    !same_types(method_getTypeEncoding(range), "v28@0:8{CAFrameRateRange=fff}16")) {
		say("hakios: display links: -setPreferredFrameRateRange: takes %s here, not a CAFrameRateRange; left alone\n",
		    method_getTypeEncoding(range) != NULL ? method_getTypeEncoding(range) : "?");
		range = NULL;
	}
	if (range != NULL) {
		original_set_range = (void (*)(id, SEL, frame_rate_range))method_getImplementation(range);
		method_setImplementation(range, (IMP)set_range);
	}
	say("hakios: display links: made %s, fps %s, range %s%s\n", made ? "ok" : "NO", fps ? "ok" : "NO", range ? "ok" : "NO",
	    dl_all ? "; " DL_FULL_FOR "'s, every request under 60 a second or with a floor of 30 or more and none preferred, at the panel's rate (dl_max=3)" :
	    dl_slow ? "; " DL_FULL_FOR "'s and those preferring under 60 at the panel's rate (dl_max=2)" : dl_max ? "; " DL_FULL_FOR "'s at the panel's rate (dl_max=1)" : "");
}

/*
 * The home screen's Clock icon without its sweeping seconds hand. -[SBHClockApplicationIconImageView
 * _resetDisplayLink] (SpringBoardHome) makes a CADisplayLink on the main run loop that asks for 10..120 a second,
 * preferred 10, and every tick of it moves the hand's layer: SpringBoard commits, the window server draws the whole
 * screen again, at exactly 100 ms from one to the next whether or not anything else moves (the 99-104 ms frames
 * of ui_bench with the phase fixed for the whole run). The one place that makes the link is the icon's timer set-up,
 * which does so only while -sweepsSecondHand is YES (it is NO in Low Power Mode, and the icon then keeps a 1 second
 * timer, _resetTickTimer, instead): so by default that answers NO. Nothing else of the link's is asked of
 * -sweepsSecondHand. The hand moves once a second, the way it does in Low Power Mode. sb_sweep=1 among the
 * boot-args leaves it as iOS has it (it sweeps). Hooked before the first icon view is made, so no link exists yet.
 * (run 230840: 1 tick of an idle ui_bench left instead of 95; the user agreed to the 1 s hand, 2026-12-08)
 */
static BOOL (*original_sweeps_second_hand)(id, SEL);
static bool sweep_said;

static BOOL
sweeps_second_hand_no(__unused id self, __unused SEL selector)
{
	if (!__atomic_exchange_n(&sweep_said, true, __ATOMIC_RELAXED)) {
		say("hakios: Clock icon: sweepsSecondHand answered NO for the first time (the 1 s tick, no 10 a second link; the original says %s)\n",
		    original_sweeps_second_hand != NULL && original_sweeps_second_hand(self, selector) ? "YES" : "NO");
	}
	return NO;
}

static void
clock_sweep_off(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class clock = objc_getClass("SBHClockApplicationIconImageView");
	Method m;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || boot_arg(arguments, "sb_sweep=1")) {
		return;
	}
	m = clock != NULL ? class_getInstanceMethod(clock, sel_registerName("sweepsSecondHand")) : NULL;
	if (m == NULL) {
		say("hakios: Clock icon: sweepsSecondHand left as it was (%s not found)\n",
		    clock != NULL ? "the method" : "SBHClockApplicationIconImageView");
		return;
	}
	if (!same_types(method_getTypeEncoding(m), "B16@0:8")) {
		say("hakios: Clock icon: -sweepsSecondHand takes %s here, not B16@0:8; left alone\n",
		    method_getTypeEncoding(m) != NULL ? method_getTypeEncoding(m) : "?");
		return;
	}
	original_sweeps_second_hand = (BOOL (*)(id, SEL))method_getImplementation(m);
	method_setImplementation(m, (IMP)sweeps_second_hand_no);
	say("hakios: Clock icon: sweepsSecondHand answers NO, a 1 s tick instead of the 10 a second link (sb_sweep=1: as iOS has it)\n");
}


/*
 * Boot-arg touch_lat=1 (or 2): when a touch event reaches SpringBoard's -[UIApplication sendEvent:], how long after the
 * kernel stamped it (UIEvent's timestamp is the stamp this library's input thread gave the HID event, in seconds of
 * mach_absolute_time): a line every 5 s, "touch: SpringBoard got N events, kernel stamp->SB receive avg/p90/max".
 */
static void (*original_send_event)(id, SEL, id);
static uint64_t sbl_us[4096];
static unsigned sbl_n;

static int
sbl_cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static void
sbl_flush(void)
{
	uint64_t sum = 0;
	unsigned n = sbl_n;

	if (n == 0) {
		return;
	}
	sbl_n = 0;
	qsort(sbl_us, n, sizeof(sbl_us[0]), sbl_cmp);
	for (unsigned i = 0; i < n; i++) {
		sum += sbl_us[i];
	}
	say("touch: SpringBoard got %u events, kernel stamp->SB receive avg/p90/max %llu/%llu/%llu us\n", n, sum / n,
	    sbl_us[n * 9 / 10 >= n ? n - 1 : n * 9 / 10], sbl_us[n - 1]);
}

static void
sbl_send_event(id self, SEL cmd, id event)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	if (((long (*)(id, SEL))objc_msgSend)(event, sel_registerName("type")) == 0) {      /* UIEventTypeTouches */
		double stamp = ((double (*)(id, SEL))objc_msgSend)(event, sel_registerName("timestamp"));
		double now = (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;

		if (stamp > 0 && now >= stamp && sbl_n < sizeof(sbl_us) / sizeof(sbl_us[0])) {
			sbl_us[sbl_n++] = (uint64_t)((now - stamp) * 1e6);
		}
	}
	original_send_event(self, cmd, event);
}

static void
touch_latency_in_springboard(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Method send = class_getInstanceMethod(objc_getClass("UIApplication"), sel_registerName("sendEvent:"));

	if (send == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (!boot_arg(arguments, "touch_lat=1") && !boot_arg(arguments, "touch_lat=2"))) {
		return;
	}
	original_send_event = (void (*)(id, SEL, id))method_getImplementation(send);
	method_setImplementation(send, (IMP)sbl_send_event);
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());

	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), 5 * NSEC_PER_SEC, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(timer, ^{
		sbl_flush();
	});
	dispatch_resume(timer);
	say("hakios: SpringBoard counts the touches' way from the kernel's stamp to sendEvent: (touch_lat)\n");
}

/*
 * UIKit's focus system in SpringBoard: its updates do nothing. With a hardware keyboard connected -- a Bluetooth
 * game pad in its keyboard mode is one -- UIKit moves focus with the keys, and while the home screen's pages scroll it
 * looks for the item to focus over and over (-[UIFocusSystem _updateFocusUpdateThrottle], updateFocusIfNeeded:
 * -[UIFocusUpdateContext nextFocusedItem], the deepest preferred focusable item searched through every icon): 48 % of
 * the main thread's samples in its turns of 30 ms and more, frames of 25 to 60 ms as a page swipe begins and ends, and
 * 0.6 to 1.1 s more of SpringBoard's processor time in ten swipes than with the pad off (28.11, waitstack=sbfull).
 * The keys still work in SpringBoard and in the applications, whose focus is their own; what is lost is moving
 * between the home screen's icons with the arrow keys. Boot-arg sb_focus=0: updates do nothing (default here: as it was, focus works).
 */
static void
focus_update_nothing(__unused id self, __unused SEL selector)
{
}

static void
focus_updates_off(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class focus = objc_getClass("UIFocusSystem");
	static const char *const selectors[] = { "updateFocusIfNeeded", "_updateFocusUpdateThrottle" };
	unsigned done = 0;

	/* (upstream's default was off, sb_focus=1 as it was; here the default is as it is, sb_focus=0 opts in) */
	if (focus == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || !boot_arg(arguments, "sb_focus=0")) {
		return;
	}
	for (unsigned i = 0; i < sizeof(selectors) / sizeof(selectors[0]); i++) {
		Method m = class_getInstanceMethod(focus, sel_registerName(selectors[i]));

		if (m != NULL) {
			method_setImplementation(m, (IMP)focus_update_nothing);
			done++;
		}
	}
	say("hakios: SpringBoard's focus system updates nothing (%u of 2 methods; sb_focus=0)\n", done);
}

/*
 * The home screen's pages without the work of a swipe's start and end. SpringBoardHome keeps icon views for the grid
 * cells in view and a few "prefetched" past them (-[SBIconListView setCellVisibility:visibleGridCellIndexes:
 * prefetchedGridCellIndexes:]): a page's icon views go back to a pool as it scrolls away and are made anew as it
 * comes back -- 20 to 40 ms each here, an icon's gesture recognizers, label, image and, for a widget, its controller
 * and scene -- in the update cycle's idle time while the page moves (-[SBFolderView _updateCycleIdleUntil:] ->
 * _prefetchNextIconIfPossible:) or as the cells come into view; and every icon's content visibility goes "visible
 * (transitioning)" as a swipe begins and back as it settles, and a page's out of view "hidden", each change taking a
 * widget through its appearance and its scene's settings (-[SBHWidgetStackViewController viewIsAppearing:],
 * -[CHUISWidgetHostViewController setPresentationMode:], setAnimationsPaused:, -[FBScene updateSettings...]). On the
 * phone that was a turn of 35 to 60 ms of the main thread as the pan began and frames of 25 to 60 ms through and after
 * the swipe (28.11, waitstack=sbfull waitstack_ms=6). So, for the home screen (root folder) pages:
 *   - every cell counted prefetched: icon views made once and kept;
 *   - while the folder itself is visible, a page and its icons scrolled out of view stay "visible", and no icon goes
 *     "visible (transitioning)" (an application in front still hides them, through the folder's own visibility);
 *   - no idle-time prefetching, which has nothing left to make.
 * Ten swipes there and back: frames over 20 ms 33-35 (930-993 ms in them) -> 15 (465 ms), the way back with none.
 * (Tried and left: keeping the neighbouring pages in view, -additionalPartialPagesToKeepVisible 1, which made the Today
 * view's widgets anew at each return to the first page, 400 ms; prefetching while settled, which moved the work to
 * the swipe's end; every cell counted in view, which kept the clock and widgets of the page out of view drawing.)
 * Boot-arg sb_pages=1: on (default: as it was). Alone, 2 ui_bench runs against 3 flanking controls: 54.6 vs 53.1 fps,
 * 1% low 11.3 vs 9.6 (logs/125058, 130636 vs 124449, 125709, 131604); but together with chronod at background priority
 * (mkjobs.py) 52.8/51.8 fps, 1% low 7.2/6.0, with ~6 BLOCKED 233 ms frames in the second round of home swipes
 * (logs/135524, 140631), so opt-in again.
 */
typedef struct { unsigned long location, length; } index_range;
static Class root_folder_view, icon_view_class;
static id every_cell;
static SEL icon_location;
static void (*original_set_cell_visibility)(id, SEL, long, id, id);
static void (*original_idle_until)(id, SEL, uint64_t);
static void (*original_update_visible_cells)(id, SEL, BOOL, long, id);
static void (*original_set_icon_visibility)(id, SEL, long);
static void (*original_set_list_visibility)(id, SEL, long);
static long updating_cells_visibility = -1;     /* (the folder's own visibility, inside the class method below; main thread) */

static bool
is_root_folder_view(id self)
{
	for (Class c = object_getClass(self); c != NULL && root_folder_view != NULL; c = class_getSuperclass(c)) {
		if (c == root_folder_view) {
			return true;
		}
	}
	return false;
}

static void
set_cell_visibility(id self, SEL selector, long cells, id visible, id prefetched)
{
	id location = ((id (*)(id, SEL))objc_msgSend)(self, icon_location);

	if (location != nil && CFGetTypeID((CFTypeRef)location) == CFStringGetTypeID() &&
	    CFEqual((CFStringRef)location, CFSTR("SBIconLocationRoot"))) {
		prefetched = every_cell;
	}
	original_set_cell_visibility(self, selector, cells, visible, prefetched);
}

static void
idle_until(id self, SEL selector, uint64_t deadline)
{
	if (is_root_folder_view(self)) {
		return;
	}
	original_idle_until(self, selector, deadline);
}

static void
update_visible_cells(id self, SEL selector, BOOL prefetch, long visibility, id context)
{
	long saved = updating_cells_visibility;

	updating_cells_visibility = visibility;
	original_update_visible_cells(self, selector, prefetch, visibility, context);
	updating_cells_visibility = saved;
}

/* (-[SBIconListView updateIconViewVisibility] too, which hides the icons of a page that left view as the swipe
 * settles, under the page's own visibility: while that is "visible", so are they) */
static void (*original_update_icon_view_visibility)(id, SEL);
static SEL content_visibility;

static void
update_icon_view_visibility(id self, SEL selector)
{
	long saved = updating_cells_visibility;

	updating_cells_visibility = ((long (*)(id, SEL))objc_msgSend)(self, content_visibility);
	original_update_icon_view_visibility(self, selector);
	updating_cells_visibility = saved;
}

/* (SBHContentVisibility: 0 visible, 1 obscured, 2 hidden, 3 visible while transitioning) */
static void
set_list_visibility(id self, SEL selector, long visibility)
{
	if (updating_cells_visibility == 0 && (visibility == 1 || visibility == 2)) {
		visibility = 0;
	}
	original_set_list_visibility(self, selector, visibility);
}

static void
set_icon_visibility(id self, SEL selector, long visibility)
{
	if ((updating_cells_visibility == 0 && (visibility == 1 || visibility == 2)) ||
	    (visibility == 3 && object_getClass(self) == icon_view_class)) {
		visibility = 0;
	}
	original_set_icon_visibility(self, selector, visibility);
}

/*
 * (and a widget's icon on a page out of view not taken for obscured by its being paused: -[SBIconView
 * effectiveContentVisibility] is its content visibility, one step less while -isPaused, which an icon out of view is --
 * and the widget's controller disappeared as its page left view and appeared again as it came back, at the start of
 * the swipe back: -[SBIconView updateContentVisibilityOnCurrentImageView] -> +updateAppearStateForViewController:
 * forContentVisibility: -> -[SBHWidgetStackViewController viewIsAppearing:]. An icon without such a controller -- the
 * clock's, any application's -- is left paused as it was, its animations stopped out of view.)
 */
static long (*original_effective_visibility)(id, SEL);
static SEL custom_controller;

static long
effective_visibility(id self, SEL selector)
{
	long visibility = original_effective_visibility(self, selector);

	if (visibility == 1 && object_getClass(self) == icon_view_class &&
	    ((id (*)(id, SEL))objc_msgSend)(self, custom_controller) != nil &&
	    ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("contentVisibility")) == 0) {
		visibility = 0;
	}
	return visibility;
}

/*
 * (and the App Library, the page after the last, left warm: arriving at the last page asks it to prewarm its content
 * and leaving asks it not to -- -[SBRootFolderView setShouldPrewarmContent:ofNonIconPageAtIndex:] ->
 * -[SBHLibraryViewController setShouldPrewarmContent:] -> updateIconVisibility over every pod's icons, a turn of 21 to
 * 38 ms as a swipe to the last page settled, each time (28.11). Once warm, it stays so.)
 */
static void (*original_library_prewarm)(id, SEL, BOOL);
static bool library_warm;

static void
library_prewarm(id self, SEL selector, BOOL warm)
{
	if (!warm && library_warm) {
		return;
	}
	library_warm = library_warm || warm;
	original_library_prewarm(self, selector, warm);
}

static void
home_screen_pages(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class folder = objc_getClass("SBFolderView"), list = objc_getClass("SBIconListView"), index_set = objc_getClass("NSIndexSet");
	Method cells = list ? class_getInstanceMethod(list, sel_registerName("setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:")) : NULL;
	Method idle = folder ? class_getInstanceMethod(folder, sel_registerName("_updateCycleIdleUntil:")) : NULL;
	Method update = folder ? class_getClassMethod(folder,
	    sel_registerName("updateVisibleCellsPrefetchingNextIconIfPossible:defaultContentVisibility:prefetchingContext:")) : NULL;
	Method list_visibility = list ? class_getInstanceMethod(list, sel_registerName("setContentVisibility:")) : NULL;
	Method icon_visibility;

	root_folder_view = objc_getClass("SBRootFolderView");
	icon_view_class = objc_getClass("SBIconView");
	icon_location = sel_registerName("iconLocation");
	icon_visibility = icon_view_class ? class_getInstanceMethod(icon_view_class, sel_registerName("setContentVisibility:")) : NULL;
	bool keep_widgets_paused = true;
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		if (boot_arg(arguments, "sb_pages=0")) {
			return;
		}
		if (boot_arg(arguments, "sb_pages=1")) {
			keep_widgets_paused = false;
		}
	}
	if (cells == NULL || idle == NULL || update == NULL || list_visibility == NULL || icon_visibility == NULL || index_set == NULL ||
	    root_folder_view == NULL || !class_respondsToSelector(list, icon_location)) {
		say("hakios: the home screen's pages: as they were (methods not found)\n");
		return;
	}
	every_cell = ((id (*)(Class, SEL, index_range))objc_msgSend)(index_set, sel_registerName("indexSetWithIndexesInRange:"),
	    (index_range){ 0, 64 });
	CFRetain((CFTypeRef)every_cell);
	original_set_cell_visibility = (void (*)(id, SEL, long, id, id))method_setImplementation(cells, (IMP)set_cell_visibility);
	original_idle_until = (void (*)(id, SEL, uint64_t))method_setImplementation(idle, (IMP)idle_until);
	original_update_visible_cells = (void (*)(id, SEL, BOOL, long, id))method_setImplementation(update, (IMP)update_visible_cells);
	original_set_list_visibility = (void (*)(id, SEL, long))method_setImplementation(list_visibility, (IMP)set_list_visibility);
	original_set_icon_visibility = (void (*)(id, SEL, long))method_setImplementation(icon_visibility, (IMP)set_icon_visibility);
	{
		Method m = class_getInstanceMethod(objc_getClass("SBHLibraryViewController"), sel_registerName("setShouldPrewarmContent:"));

		if (m != NULL) {
			original_library_prewarm = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)library_prewarm);
		}
	}
	content_visibility = sel_registerName("contentVisibility");
	{
		Method m = class_getInstanceMethod(list, sel_registerName("updateIconViewVisibility"));

		if (m != NULL && class_respondsToSelector(list, content_visibility)) {
			original_update_icon_view_visibility = (void (*)(id, SEL))method_setImplementation(m, (IMP)update_icon_view_visibility);
		}
	}
	custom_controller = sel_registerName("customIconImageViewController");
	if (!keep_widgets_paused) {
		Method effective = class_getInstanceMethod(icon_view_class, sel_registerName("effectiveContentVisibility"));

		if (effective != NULL && class_respondsToSelector(icon_view_class, custom_controller)) {
			original_effective_visibility = (long (*)(id, SEL))method_setImplementation(effective, (IMP)effective_visibility);
		}
	}
	if (keep_widgets_paused) {
		say("hakios: the home screen keeps its pages' icons and their visibility through swipes, widgets stay paused (sb_pages=3)\n");
	} else {
		say("hakios: the home screen keeps its pages' icons and their visibility through swipes (sb_pages=1)\n");
	}
}

/*
 * The App Library's pods left alone while the library is off screen (default on since 2026-12-11, boot-arg sb_lib_gate=0
 * off: 145 pod updates a scripted run left out, fps 55.7 vs 56.1 within the fast tests' noise; earlier: opt-in, and
 * independent of sb_pages, so it can be measured alone). The library is the page after the last icon page of the root
 * folder and out of view during nearly every swipe, yet the long turns of a swipe (50-150 ms of the main thread) have
 * -[SBHLibraryViewController enumeratePodIconListViewsUsingBlock:] in them: every pod list gets the folder's update of
 * its visible cells, -[SBIconListView setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:], which makes
 * and configures the icon views of the cells (-[SBHLibraryCategoryPodIconListView configureIconView:forIcon:]; the
 * method is SBIconListView's, v40@0:8q16@24@32 in 27.2, and the pod class, the only one of its kind, does not override
 * it). So the pod class gets a method of its own with the same selector, which calls the one it inherited (or, if a
 * later build gives the class its own, replaces that): a pod list that has been through the method once and is wholly
 * to the left or right of its window (-[UIView convertRect:toView:] with nil, against the window's bounds, on the x axis
 * only -- the pods below the fold of a library that is in view are not left out) does not run the call; the call is kept
 * (cells, the two index sets, retained) in one of 32 slots that refer to their list weakly, and the last call of each
 * list is run, in the order they were deferred, when the library gets to be on screen: -[SBRootFolderView
 * _currentPageIndexDidChangeFromPageIndex:] (v24@0:8q16, required: without it the pods are left as they were), -[SBFolderView scrollViewDidScroll:] (v24@0:8@16, every tick while a call is kept), -[SBHLibraryViewController setContentVisibility:]
 * (v24@0:8Q16) and setShouldPrewarmContent: (v20@0:8B16) run it after their own work, and a call made while the list is
 * in view (the folder updates its cells as a page scrolls in, so that is usually the first sign of the library) drops
 * the list's kept one, because it is newer. A list's first call is never deferred (nothing in it yet), and with no
 * free slot, no window or an empty bounds the call goes through as it would have. Everything here runs on the main
 * thread (UIKit's; the folder's updates are), so there is no lock. The turn that was in the swipe is in the arrival at
 * the library now (the catch-up is the original work), hence the replay is not a gain of the library's own cost, only
 * of the swipes that do not get there. The configuring of icons that the library's other callers ask for is not
 * touched. Said at most every 10 s: "N pod updates deferred, M run on arrival".
 */
typedef struct { double x, y, width, height; } gate_rect;           /* (a CGRect, as arm64 passes it) */
#define LIB_GATE_SLOTS 32
#define GATE_SAY_EVERY_US 10000000ULL

extern id objc_storeWeak(id *location, id object);
extern id objc_loadWeakRetained(id *location);

static void (*original_pod_cells)(id, SEL, long, id, id);
static SEL pod_cells_sel;
static id pod_slot_list[LIB_GATE_SLOTS], pod_slot_visible[LIB_GATE_SLOTS], pod_slot_prefetched[LIB_GATE_SLOTS];
static long pod_slot_cells[LIB_GATE_SLOTS];
static unsigned pod_slot_order[LIB_GATE_SLOTS];
static bool pod_slot_used[LIB_GATE_SLOTS];
static unsigned lib_kept;                       /* slots in use: the scroll trigger is one compare when 0 */
static bool lib_slot_keep = true;               /* sb_lib_slot=0: a deferred list is re-registered weakly on every update */
static unsigned pod_order, lib_deferred, lib_replayed, lib_said_deferred;
static uint64_t lib_next_say;
static char lib_seen_key;
static void (*original_lib_page_changed)(id, SEL, long);
static void (*original_lib_visibility)(id, SEL, unsigned long);
static void (*original_lib_prewarm_now)(id, SEL, BOOL);
static void (*original_lib_scrolled)(id, SEL, id);

static void
lib_release(id object)
{
	if (object != nil) {
		CFRelease((CFTypeRef)object);
	}
}

static id
lib_retain(id object)
{
	return object != nil ? (id)CFRetain((CFTypeRef)object) : nil;
}

static void
lib_clear_slot(int i)
{
	objc_storeWeak(&pod_slot_list[i], nil);
	if (pod_slot_used[i]) {
		pod_slot_used[i] = false;
		lib_kept--;
	}
	lib_release(pod_slot_visible[i]);
	lib_release(pod_slot_prefetched[i]);
	pod_slot_visible[i] = pod_slot_prefetched[i] = nil;
}

/* false only when the list is in a window and wholly to the left or right of it; anything unexpected is "on screen" */
static bool
lib_list_on_screen(id list)
{
	id window = ((id (*)(id, SEL))objc_msgSend)(list, sel_registerName("window"));
	gate_rect bounds, in_window, screen;

	if (window == nil) {
		return true;
	}
	bounds = ((gate_rect (*)(id, SEL))objc_msgSend)(list, sel_registerName("bounds"));
	screen = ((gate_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));
	if (bounds.width <= 0 || screen.width <= 0) {
		return true;
	}
	in_window = ((gate_rect (*)(id, SEL, gate_rect, id))objc_msgSend)(list, sel_registerName("convertRect:toView:"), bounds, nil);
	return in_window.x < screen.x + screen.width && in_window.x + in_window.width > screen.x;
}

static void
lib_say_counts(void)
{
	uint64_t now = dl_now_us();

	if (now >= lib_next_say && lib_deferred != lib_said_deferred) {
		say("hakios: sb_lib_gate: %u pod updates deferred while the library was off screen, %u run on arrival\n", lib_deferred,
		    lib_replayed);
		lib_said_deferred = lib_deferred;
		lib_next_say = now + GATE_SAY_EVERY_US;
	}
}

/* the kept call of `list`, if any, dropped (a newer one is being made) */
static void
lib_forget(id list)
{
	for (int i = 0; i < LIB_GATE_SLOTS; i++) {
		if (pod_slot_list[i] == list) {          /* (the weak slot holds the pointer while the object lives; nil after) */
			lib_clear_slot(i);
		}
	}
}

static bool
lib_defer(id list, long cells, id visible, id prefetched)
{
	int free_slot = -1;

	for (int i = 0; i < LIB_GATE_SLOTS; i++) {
		if (pod_slot_list[i] == list) {
			free_slot = i;
			break;
		}
		if (free_slot < 0 && (!pod_slot_used[i] || pod_slot_list[i] == nil)) {   /* (nil with `used`: the list died) */
			free_slot = i;
		}
	}
	if (free_slot < 0) {
		return false;
	}
	/* sb_lib_slot=0 turns this off. A list that is already in its slot (the usual case: the same pod is updated again
	 * while off screen) keeps its weak reference; the old code took it out and put it back on every update, which is
	 * a weak-table insert and remove per update, and each weak reference gives the list a side table. */
	if (lib_slot_keep && pod_slot_list[free_slot] == list) {
		lib_release(pod_slot_visible[free_slot]);
		lib_release(pod_slot_prefetched[free_slot]);
		pod_slot_visible[free_slot] = pod_slot_prefetched[free_slot] = nil;
	} else {
		lib_clear_slot(free_slot);          /* (also lets go of the index sets a dead list left in it) */
		pod_slot_used[free_slot] = true;
		lib_kept++;
		objc_storeWeak(&pod_slot_list[free_slot], list);
	}
	pod_slot_cells[free_slot] = cells;
	pod_slot_visible[free_slot] = lib_retain(visible);
	pod_slot_prefetched[free_slot] = lib_retain(prefetched);
	pod_slot_order[free_slot] = ++pod_order;
	return true;
}

/* the deferred calls of the lists that are in view now, oldest first */
static void
lib_replay(void)
{
	for (;;) {
		int pick = -1;

		for (int i = 0; i < LIB_GATE_SLOTS; i++) {
			if (!pod_slot_used[i]) {
				continue;
			}
			{
				id list = objc_loadWeakRetained(&pod_slot_list[i]);

				if (list == nil) {
					lib_clear_slot(i);      /* (the list died: its kept call and index sets go) */
				} else if ((pick < 0 || (int)(pod_slot_order[i] - pod_slot_order[pick]) < 0) && lib_list_on_screen(list)) {
					pick = i;
				}
				lib_release(list);
			}
		}
		if (pick < 0) {
			return;
		}
		{
			id list = objc_loadWeakRetained(&pod_slot_list[pick]);
			long cells = pod_slot_cells[pick];
			id visible = lib_retain(pod_slot_visible[pick]), prefetched = lib_retain(pod_slot_prefetched[pick]);

			lib_clear_slot(pick);
			if (list != nil) {
				lib_replayed++;
				original_pod_cells(list, pod_cells_sel, cells, visible, prefetched);
			}
			lib_release(list);
			lib_release(visible);
			lib_release(prefetched);
		}
	}
}

static void
pod_set_cell_visibility(id self, SEL selector, long cells, id visible, id prefetched)
{
	if (objc_getAssociatedObject(self, &lib_seen_key) != nil && !lib_list_on_screen(self) &&
	    lib_defer(self, cells, visible, prefetched)) {
		lib_deferred++;
		lib_say_counts();
		return;
	}
	lib_forget(self);
	original_pod_cells(self, selector, cells, visible, prefetched);
	objc_setAssociatedObject(self, &lib_seen_key, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
}

static void
lib_page_changed(id self, SEL selector, long from)
{
	original_lib_page_changed(self, selector, from);
	lib_replay();
}

static void
lib_content_visibility(id self, SEL selector, unsigned long visibility)
{
	original_lib_visibility(self, selector, visibility);
	lib_replay();
}

/* every scroll tick of a folder view: the library's first visible pixels come well before the page index rounds over */
static void
lib_scrolled(id self, SEL selector, id scroll_view)
{
	original_lib_scrolled(self, selector, scroll_view);
	if (lib_kept != 0) {
		lib_replay();
	}
}

static void
lib_prewarm_replay(id self, SEL selector, BOOL warm)
{
	original_lib_prewarm_now(self, selector, warm);
	lib_replay();
}

/* swizzle -[CLASS SELECTOR] when its type encoding is `types`; false (and why, said) otherwise */
static bool
gate_swizzle(const char *class_name, const char *selector, const char *types, IMP replacement, IMP *original_out)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (m == NULL || !same_types(method_getTypeEncoding(m), types)) {
		say("hakios: -[%s %s]: %s; left alone\n", class_name, selector,
		    m == NULL ? "not found" : method_getTypeEncoding(m) != NULL ? method_getTypeEncoding(m) : "no types");
		return false;
	}
	*original_out = method_setImplementation(m, replacement);
	return true;
}

static void
library_pods_gate(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class pod = objc_getClass("SBHLibraryCategoryPodIconListView"), view = objc_getClass("UIView");
	const char *rect = "{CGRect={CGPoint=dd}{CGSize=dd}}";
	Method cells, window, bounds, convert;
	char convert_types[96];
	bool page_trigger;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || boot_arg(arguments, "sb_lib_gate=0")) {
		return;
	}
	lib_slot_keep = !boot_arg(arguments, "sb_lib_slot=0");
	pod_cells_sel = sel_registerName("setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:");
	cells = pod ? class_getInstanceMethod(pod, pod_cells_sel) : NULL;
	window = view ? class_getInstanceMethod(view, sel_registerName("window")) : NULL;
	bounds = view ? class_getInstanceMethod(view, sel_registerName("bounds")) : NULL;
	convert = view ? class_getInstanceMethod(view, sel_registerName("convertRect:toView:")) : NULL;
	snprintf(convert_types, sizeof(convert_types), "%s56@0:8%s16@48", rect, rect);
	if (cells == NULL || window == NULL || bounds == NULL || convert == NULL ||
	    !same_types(method_getTypeEncoding(cells), "v40@0:8q16@24@32") || !same_types(method_getTypeEncoding(window), "@16@0:8") ||
	    !same_types(method_getTypeEncoding(bounds), "{CGRect={CGPoint=dd}{CGSize=dd}}16@0:8") ||
	    !same_types(method_getTypeEncoding(convert), convert_types)) {
		say("hakios: sb_lib_gate: the library's pods: as they were (%s)\n",
		    cells == NULL ? "no SBHLibraryCategoryPodIconListView setCellVisibility:..." :
		    method_getTypeEncoding(cells) != NULL ? method_getTypeEncoding(cells) : "types?");
		return;
	}
	/* the arrival: each leaves it as it is when it is not what 27.2 has; the pods are touched last, and only when the
	 * page change (the one that is always there when the library gets to be the page in view) is in, since a deferred
	 * call that nothing replays would leave its pod stale for good. scrollViewDidScroll: is SBFolderView's (the root
	 * folder view inherits it) and catches up from the first visible pixel of the library, not at the page rounding. */
	page_trigger = gate_swizzle("SBRootFolderView", "_currentPageIndexDidChangeFromPageIndex:", "v24@0:8q16",
	    (IMP)lib_page_changed, (IMP *)&original_lib_page_changed);
	gate_swizzle("SBFolderView", "scrollViewDidScroll:", "v24@0:8@16", (IMP)lib_scrolled, (IMP *)&original_lib_scrolled);
	gate_swizzle("SBHLibraryViewController", "setContentVisibility:", "v24@0:8Q16", (IMP)lib_content_visibility,
	    (IMP *)&original_lib_visibility);
	gate_swizzle("SBHLibraryViewController", "setShouldPrewarmContent:", "v20@0:8B16", (IMP)lib_prewarm_replay,
	    (IMP *)&original_lib_prewarm_now);
	if (!page_trigger) {
		say("hakios: sb_lib_gate: the library's pods: as they were (no page-change trigger)\n");
		return;
	}
	original_pod_cells = (void (*)(id, SEL, long, id, id))method_getImplementation(cells);
	/* (the pod class has none of its own at present: add one that goes to the inherited; if it has, replace that) */
	if (!class_addMethod(pod, pod_cells_sel, (IMP)pod_set_cell_visibility, method_getTypeEncoding(cells))) {
		Method own = class_getInstanceMethod(pod, pod_cells_sel);

		original_pod_cells = (void (*)(id, SEL, long, id, id))method_setImplementation(own, (IMP)pod_set_cell_visibility);
	}
	say("hakios: the App Library's pods are left alone while it is off screen, caught up on arrival (sb_lib_gate=0 turns it off)\n");
}

/*
 * Widget host updates that change nothing left out (default on since 2026-12-11; boot-arg sb_widget_idem=0 off. 231 of
 * 522 updates in a scripted run were no-ops, fps 55.6 vs 56.1 within noise, swipes smoother by hand; mode 1 only, every
 * call still made synchronously, none of them made later or merged). A swipe makes SpringBoard re-appear the widget host
 * controllers of the home screen's pages (-[SBHWidgetStackViewController viewIsAppearing:] ->
 * -[CHUISWidgetHostViewController setPresentationMode:], setAnimationsPaused:, setContentPaused:, setVisibility:), each
 * of which can end in -[FBScene updateSettings...], a synchronous mach message to chronod's widget renderer. Here the
 * four setters are given the check "is that already the value?": the getter of the same object (presentationMode,
 * areAnimationsPaused, isContentPaused, visibility; all of ChronoUIServices 27.2, types Q16@0:8, B16@0:8, B16@0:8, Q16@0:8)
 * is read and the call is not made when the new value is what it answers. Read from the code (27.2 shared cache, the
 * setters' own first instructions, not run on the phone): setPresentationMode:, setAnimationsPaused: and setContentPaused:
 * already compare with the instance variable their getter reads and leave at once when equal, and -_setVisibilitySettings:
 * does a -isEqual: with its stored settings before it writes them or tells the scene -- so for a controller whose state is
 * current nothing reaches the scene from a repeated value, and what this saves is the setter's own work (a settings copy
 * and block for setVisibility:) and its log. It is there to count, not to promise: the line it says -- "N of M widget host
 * updates were no-ops" -- is how many of the calls the filter held back (a call the setters would have turned away
 * themselves). setVisibility: is only held back for 1, 2 or 3 (what the getter answers: 1 hidden or no settings, 2
 * visible, 3 visible while transitioning) with the settings object -_visibilitySettings present, because with none a
 * "1" makes them and the getter's 1 does not tell the difference; 0 and the rest go through. The setters of a controller
 * not yet through its init, or of anything that is not a CHUISWidgetHostViewController, are not reached (the class is
 * looked up by name, subclasses inherit the methods). The counts are of the main thread (UIKit's; the setters assert
 * it) and are said at most every 10 s.
 */
static void (*original_widget_set_mode)(id, SEL, unsigned long);
static void (*original_widget_set_anim_paused)(id, SEL, BOOL);
static void (*original_widget_set_content_paused)(id, SEL, BOOL);
static void (*original_widget_set_visibility)(id, SEL, unsigned long);
static SEL widget_mode_sel, widget_anim_paused_sel, widget_content_paused_sel, widget_visibility_sel, widget_settings_sel;
static unsigned widget_calls, widget_noops, widget_said_calls;
static uint64_t widget_next_say;

static void
widget_say_counts(void)
{
	uint64_t now = dl_now_us();

	if (now >= widget_next_say && widget_calls != widget_said_calls) {
		say("hakios: sb_widget_idem: %u of %u widget host updates were no-ops\n", widget_noops, widget_calls);
		widget_said_calls = widget_calls;
		widget_next_say = now + GATE_SAY_EVERY_US;
	}
}

static void
widget_set_mode(id self, SEL selector, unsigned long mode)
{
	widget_calls++;
	if (((unsigned long (*)(id, SEL))objc_msgSend)(self, widget_mode_sel) == mode) {
		widget_noops++;
		widget_say_counts();
		return;
	}
	original_widget_set_mode(self, selector, mode);
	widget_say_counts();
}

static void
widget_set_anim_paused(id self, SEL selector, BOOL paused)
{
	widget_calls++;
	if (((BOOL (*)(id, SEL))objc_msgSend)(self, widget_anim_paused_sel) == paused) {
		widget_noops++;
		widget_say_counts();
		return;
	}
	original_widget_set_anim_paused(self, selector, paused);
	widget_say_counts();
}

static void
widget_set_content_paused(id self, SEL selector, BOOL paused)
{
	widget_calls++;
	if (((BOOL (*)(id, SEL))objc_msgSend)(self, widget_content_paused_sel) == paused) {
		widget_noops++;
		widget_say_counts();
		return;
	}
	original_widget_set_content_paused(self, selector, paused);
	widget_say_counts();
}

static void
widget_set_visibility(id self, SEL selector, unsigned long visibility)
{
	widget_calls++;
	if (visibility >= 1 && visibility <= 3 && ((id (*)(id, SEL))objc_msgSend)(self, widget_settings_sel) != nil &&
	    ((unsigned long (*)(id, SEL))objc_msgSend)(self, widget_visibility_sel) == visibility) {
		widget_noops++;
		widget_say_counts();
		return;
	}
	original_widget_set_visibility(self, selector, visibility);
	widget_say_counts();
}

static void
widget_host_idempotent(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class host = objc_getClass("CHUISWidgetHostViewController");
	unsigned done = 0;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || boot_arg(arguments, "sb_widget_idem=0")) {
		return;
	}
	if (host == NULL) {
		say("hakios: sb_widget_idem: no CHUISWidgetHostViewController; left alone\n");
		return;
	}
	widget_mode_sel = sel_registerName("presentationMode");
	widget_anim_paused_sel = sel_registerName("areAnimationsPaused");
	widget_content_paused_sel = sel_registerName("isContentPaused");
	widget_visibility_sel = sel_registerName("visibility");
	widget_settings_sel = sel_registerName("_visibilitySettings");
	/* each setter only together with the getter it is compared with, both by name and type */
	{
		Method g = class_getInstanceMethod(host, widget_mode_sel);

		if (g != NULL && same_types(method_getTypeEncoding(g), "Q16@0:8") &&
		    gate_swizzle("CHUISWidgetHostViewController", "setPresentationMode:", "v24@0:8Q16", (IMP)widget_set_mode,
		    (IMP *)&original_widget_set_mode)) {
			done++;
		}
		g = class_getInstanceMethod(host, widget_anim_paused_sel);
		if (g != NULL && same_types(method_getTypeEncoding(g), "B16@0:8") &&
		    gate_swizzle("CHUISWidgetHostViewController", "setAnimationsPaused:", "v20@0:8B16", (IMP)widget_set_anim_paused,
		    (IMP *)&original_widget_set_anim_paused)) {
			done++;
		}
		g = class_getInstanceMethod(host, widget_content_paused_sel);
		if (g != NULL && same_types(method_getTypeEncoding(g), "B16@0:8") &&
		    gate_swizzle("CHUISWidgetHostViewController", "setContentPaused:", "v20@0:8B16", (IMP)widget_set_content_paused,
		    (IMP *)&original_widget_set_content_paused)) {
			done++;
		}
		g = class_getInstanceMethod(host, widget_visibility_sel);
		if (g != NULL && same_types(method_getTypeEncoding(g), "Q16@0:8") &&
		    same_types(method_getTypeEncoding(class_getInstanceMethod(host, widget_settings_sel)), "@16@0:8") &&
		    gate_swizzle("CHUISWidgetHostViewController", "setVisibility:", "v24@0:8Q16", (IMP)widget_set_visibility,
		    (IMP *)&original_widget_set_visibility)) {
			done++;
		}
	}
	say("hakios: widget host updates that change nothing are left out (%u of 4 setters; sb_widget_idem=0 turns it off)\n", done);
}


/*
 * The home screen's content kept visible under Control Center (boot-arg sb_keepvis; default on, sb_keepvis=0 off).
 * When Control Center finishes presenting, -[SBHomeScreenController _controlCenterDidPresent:] (27.2: 0x227a1c248) does,
 * once the notification's window scene is its own and the presenting view occludesUnderlyingContent:
 *   [self addIconOcclusionReason:4 updateVisibleIcons:YES]; [[self iconManager] setEditing:NO]; [[self iconManager] cancelAllDrags]
 * and -[SBHomeScreenController _controlCenterWillDismiss:] (0x227a1c324) is its inverse (removeIconOcclusionReason:4
 * updateVisibleIcons:YES). The reason (an option mask, 4 = Control Center) reaches -[SBHIconManager setContentVisibility:], which
 * runs the per-icon -[SBIconView setContentVisibility:] loop (~50 ms) and, for widgets, a synchronous snapshot round trip to the
 * render server (~80 ms) -- and the dismiss and the next swipe's restore run the loop back (~71 ms). setContentVisibility: returns
 * at once when the value is unchanged (its first three instructions), so with the reason never added neither the hide nor the
 * restore does anything. The two handlers do nothing else needing the occlusion, so they are kept (editing off, drags
 * cancelled); only the add and the remove of reason 4 made from inside them are dropped. Others' reasons (and any other caller's
 * reason 4) go through, so an application in front still hides the home screen.
 */
static void (*original_cc_did_present)(id, SEL, id);
static void (*original_cc_will_dismiss)(id, SEL, id);
static void (*original_add_occlusion)(id, SEL, unsigned long, BOOL);
static void (*original_remove_occlusion)(id, SEL, unsigned long, BOOL);
static int cc_handler_depth;
static unsigned keepvis_skipped;

#define KEEPVIS_CC_REASON 4UL
#define KEEPVIS_SAY_EVERY 10

static bool
keepvis_skip(const char *what, unsigned long reasons)
{
	if (cc_handler_depth <= 0 || reasons != KEEPVIS_CC_REASON) {
		return false;
	}
	if (++keepvis_skipped % KEEPVIS_SAY_EVERY == 1) {
		say("hakios: sb_keepvis: %s of Control Center's occlusion skipped (%u so far)\n", what, keepvis_skipped);
	}
	return true;
}

static void
keepvis_add_occlusion(id self, SEL selector, unsigned long reasons, BOOL update)
{
	if (!keepvis_skip("add", reasons)) {
		original_add_occlusion(self, selector, reasons, update);
	}
}

static void
keepvis_remove_occlusion(id self, SEL selector, unsigned long reasons, BOOL update)
{
	if (!keepvis_skip("remove", reasons)) {
		original_remove_occlusion(self, selector, reasons, update);
	}
}

static void
keepvis_did_present(id self, SEL selector, id notification)
{
	cc_handler_depth++;
	original_cc_did_present(self, selector, notification);
	cc_handler_depth--;
}

static void
keepvis_will_dismiss(id self, SEL selector, id notification)
{
	cc_handler_depth++;
	original_cc_will_dismiss(self, selector, notification);
	cc_handler_depth--;
}

static void
home_screen_keep_visible(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class cls = objc_getClass("SBHomeScreenController");
	Method present, dismiss, add, remove;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && boot_arg(arguments, "sb_keepvis=0")) {
		return;
	}
	present = cls ? class_getInstanceMethod(cls, sel_registerName("_controlCenterDidPresent:")) : NULL;
	dismiss = cls ? class_getInstanceMethod(cls, sel_registerName("_controlCenterWillDismiss:")) : NULL;
	add = cls ? class_getInstanceMethod(cls, sel_registerName("addIconOcclusionReason:updateVisibleIcons:")) : NULL;
	remove = cls ? class_getInstanceMethod(cls, sel_registerName("removeIconOcclusionReason:updateVisibleIcons:")) : NULL;
	if (present == NULL || dismiss == NULL || add == NULL || remove == NULL) {
		say("hakios: the home screen not kept visible under Control Center (sb_keepvis): %s not found\n",
		    cls == NULL ? "SBHomeScreenController" : present == NULL ? "_controlCenterDidPresent:" :
		    dismiss == NULL ? "_controlCenterWillDismiss:" : add == NULL ? "addIconOcclusionReason:updateVisibleIcons:" :
		    "removeIconOcclusionReason:updateVisibleIcons:");
		return;
	}
	/* (the occlusion hooks first: they act only inside the handlers, which are hooked last) */
	original_add_occlusion = (void (*)(id, SEL, unsigned long, BOOL))method_setImplementation(add, (IMP)keepvis_add_occlusion);
	original_remove_occlusion = (void (*)(id, SEL, unsigned long, BOOL))method_setImplementation(remove, (IMP)keepvis_remove_occlusion);
	original_cc_did_present = (void (*)(id, SEL, id))method_setImplementation(present, (IMP)keepvis_did_present);
	original_cc_will_dismiss = (void (*)(id, SEL, id))method_setImplementation(dismiss, (IMP)keepvis_will_dismiss);
	say("hakios: home screen kept visible under Control Center (sb_keepvis)\n");
}


/*
 * Control Center's material rebuilt only when it must be (boot-arg sb_ccbg=1 log, =2 skip, =3 skip with printed-trait equality; default 3; sb_ccbg=0 off).
 * Each warm open of Control Center runs a trait pass whose registry block calls -[UIView _invalidateBackground] (UIKitCore
 * 0x184804170): 31 samples (105-110 ms) of material and glass rebuild in a 256-275 ms turn (run 212247, steps 16/18), 18-22
 * of them a forced layoutBelowIfNeeded under it. The one caller that may be skipped is known by its return address: the
 * trait registry's block (0x1847f45b0, after its objc_msgSend), which calls only because a trait the background registered
 * for changed. A view in Control Center's window whose whole trait collection equals the one its material was last built
 * for is skipped; one in a hidden or detached window (the dismiss) is skipped without comparing and without storing, so the
 * next visible call compares with the collection of the last build -- but only while the settings traits (dark mode,
 * contrast, bold text, Dynamic Type) are the stored ones: such a change made while Control Center is closed rebuilds at
 * once. The first call per view, and every other caller, run the original -- among them
 * _invalidateBackgroundForVisibilityChange's Swift tail call (0x184804148): it invalidates for a subtree's visibility, an
 * input the trait collection does not hold (seen at the cold open), and the background setter (0x1847a781c, in an unnamed
 * Swift function at 0x1847a75e8 that calls it or _updateBackground). The collection is stored (retained by an associated
 * object of the view) after every original call made for a view in Control Center, hidden or not, so it is always the one
 * of the last build; a view that moved to another window loses it. No tail call: the hook's frame stays in sbstack.
 * =3 also counts as equal two collections that isEqual: tells apart but that print alike (address left out) unless the
 * traits that differ (-changedTraitsFromTraitCollection:) name the glass elevation; the first 20 such skips are said.
 * Every mode counts the calls of each burst (calls less than CCBG_BURST_GAP s apart) and says them every 10 calls and when
 * the next burst starts, at rwtouch's uptime, so a burst maps to its ui_bench step.
 * sb_ccbg=1 runs every call and keeps the store as =3 would, saying for the first CCBG_LOG_CALLS calls -- then for up to
 * CCBG_LOG_INTERESTING more at the registry site or stored and unequal -- what =3 would do (skip=), the trait names that
 * differ from the last build (changed=), and the printed traits only in the current collection (now=) or the stored (was=).
 */
#define CCBG_SITE_REGISTRY 0x1847f45b0UL
#define CCBG_SITE_VISIBILITY 0x184804148UL
#define CCBG_LOG_CALLS 60
#define CCBG_LOG_INTERESTING 200
#define CCBG_SAY_EVERY 50
#define CCBG_BURST_GAP 0.5
#define CCBG_DESC 4096

static void (*original_invalidate_background)(id, SEL);
static int ccbg_mode;
static char ccbg_key;
static Class ccbg_window_class;
static unsigned ccbg_skipped, ccbg_ran, ccbg_registry, ccbg_visibility, ccbg_other, ccbg_logged, ccbg_calls;
static unsigned ccbg_logged_interesting, ccbg_soft;
/* (resolved once in cc_background_skip: the hook runs for every background invalidation, and sel_registerName on each call
 * interns the string again) */
static SEL ccbg_sel_window, ccbg_sel_is_kind, ccbg_sel_hidden, ccbg_sel_traits, ccbg_sel_equal;
/* (mode 3: the calls of one burst -- the ones less than CCBG_BURST_GAP s apart -- counted, to tell the steps apart) */
static unsigned ccbg_bursts, ccbg_b_calls, ccbg_b_skipped, ccbg_b_registry, ccbg_b_visibility, ccbg_b_other, ccbg_b_hidden,
    ccbg_b_soft;
static double ccbg_b_start, ccbg_b_last;

static void
ccbg_desc(id object, char *buffer, size_t length)
{
	id description = object ? ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("description")) : NULL;
	const char *utf8 = description ? ((const char *(*)(id, SEL))objc_msgSend)(description, sel_registerName("UTF8String")) : NULL;

	snprintf(buffer, length, "%s", utf8 ? utf8 : "(nil)");
}

/* the items of description `a` (split at ',' ';' '<' '>') that are not items of `b`, joined by '|' into out */
static void
ccbg_diff(const char *a, const char *b, char *out, size_t length)
{
	size_t used = 0;

	out[0] = 0;
	for (const char *p = a; *p != 0;) {
		const char *end;
		size_t n;
		bool found = false;

		while (*p == ' ' || *p == ',' || *p == ';' || *p == '<' || *p == '>') p++;
		for (end = p; *end != 0 && *end != ',' && *end != ';' && *end != '<' && *end != '>'; end++) {
		}
		n = (size_t)(end - p);
		while (n > 0 && p[n - 1] == ' ') n--;
		if (n == 0) {
			p = end;
			continue;
		}
		for (const char *q = b; *q != 0 && !found;) {
			const char *qend;
			size_t m;

			while (*q == ' ' || *q == ',' || *q == ';' || *q == '<' || *q == '>') q++;
			for (qend = q; *qend != 0 && *qend != ',' && *qend != ';' && *qend != '<' && *qend != '>'; qend++) {
			}
			m = (size_t)(qend - q);
			while (m > 0 && q[m - 1] == ' ') m--;
			found = m == n && memcmp(p, q, n) == 0;
			q = qend;
		}
		if (!found && used + n + 2 < length) {
			if (used != 0) out[used++] = '|';
			memcpy(out + used, p, n);
			used += n;
			out[used] = 0;
		}
		p = end;
	}
}

/* the description of a trait collection without its object address; NULL when the buffer was too small to hold it all */
static const char *
ccbg_printed(id object, char *buffer, size_t length)
{
	const char *p;

	ccbg_desc(object, buffer, length);
	if (strlen(buffer) + 1 >= length || (p = strstr(buffer, "0x")) == NULL) {
		return NULL;
	}
	for (p += 2; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) {
	}
	return p;
}

/* (rwtouch's clock for its "ui_bench: step N ... at uptime" lines (rwtouch.c uptime()): CLOCK_MONOTONIC, which on Darwin
 * runs on through sleep, where mach_absolute_time stops -- so a burst maps to a step even after the phone slept) */
static double
ccbg_uptime(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* the names of the traits that differ between two collections (-changedTraitsFromTraitCollection:, iOS 18 on): the ones the
 * description leaves out as well */
static void
ccbg_changed(id now, id was, char *buffer, size_t length)
{
	SEL changed = sel_registerName("changedTraitsFromTraitCollection:");

	if (now == NULL || was == NULL ||
	    !((BOOL (*)(id, SEL, SEL))objc_msgSend)(now, sel_registerName("respondsToSelector:"), changed)) {
		snprintf(buffer, length, "(unknown)");
		return;
	}
	ccbg_desc(((id (*)(id, SEL, id))objc_msgSend)(now, changed, was), buffer, length);
	for (char *p = buffer; *p != 0; p++) {
		if (*p == '\n') *p = ' ';
	}
}

/* the traits a user changes in Settings (dark mode, Increase Contrast, Bold Text, Dynamic Type) equal in both: a hidden-window
 * skip is safe only for those, since no later call is known to come for a view whose material registered only for them */
static bool
ccbg_settings_equal(id now, id was)
{
	static const char *const integers[] = { "userInterfaceStyle", "accessibilityContrast", "legibilityWeight" };
	id a, b;

	if (now == NULL || was == NULL) {
		return false;
	}
	for (size_t i = 0; i < sizeof(integers) / sizeof(integers[0]); i++) {
		SEL get = sel_registerName(integers[i]);

		if (((long (*)(id, SEL))objc_msgSend)(now, get) != ((long (*)(id, SEL))objc_msgSend)(was, get)) {
			return false;
		}
	}
	a = ((id (*)(id, SEL))objc_msgSend)(now, sel_registerName("preferredContentSizeCategory"));
	b = ((id (*)(id, SEL))objc_msgSend)(was, sel_registerName("preferredContentSizeCategory"));
	return a == b || (a != NULL && b != NULL && ((BOOL (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("isEqual:"), b));
}

static void
ccbg_say_burst(const char *what)
{
	say("hakios: sb_ccbg: burst %u %s at uptime %.3f-%.3f s: %u calls, %u %s (%u of them equal only as printed), %u ran; "
	    "registry %u, visibility %u, other %u; %u in a hidden window\n", ccbg_bursts, what, ccbg_b_start, ccbg_b_last,
	    ccbg_b_calls, ccbg_b_skipped, ccbg_mode == 1 ? "=3 would skip" : "skipped", ccbg_b_soft,
	    ccbg_mode == 1 ? ccbg_b_calls : ccbg_b_calls - ccbg_b_skipped, ccbg_b_registry, ccbg_b_visibility, ccbg_b_other,
	    ccbg_b_hidden);
}

static void
ccbg_say_counts(void)
{
	say("hakios: sb_ccbg: skipped %u (%u equal only as printed), ran %u (registry %u, visibility %u, other %u)\n",
	    ccbg_skipped, ccbg_soft, ccbg_ran, ccbg_registry, ccbg_visibility, ccbg_other);
}

static void
ccbg_invalidate_background(id self, SEL selector)
{
	uintptr_t site;
	id window, stored, tc;
	bool hidden, strict = false, equal = false, skip, soft = false, settled;
	static char changed[512];

	/* (UIKit's state is the main thread's: any other caller is let through untouched) */
	if (!pthread_main_np()) {
		original_invalidate_background(self, selector);
		return;
	}
	site = ((uintptr_t)__builtin_return_address(0) & 0x7fffffffffUL) - slide;
	window = ((id (*)(id, SEL))objc_msgSend)(self, ccbg_sel_window);
	stored = objc_getAssociatedObject(self, &ccbg_key);
	if (window != NULL && !((BOOL (*)(id, SEL, Class))objc_msgSend)(window, ccbg_sel_is_kind, ccbg_window_class)) {
		/* (not Control Center's: a view that was in it built its material for another window now; it starts afresh) */
		original_invalidate_background(self, selector);
		if (stored != NULL) {
			objc_setAssociatedObject(self, &ccbg_key, NULL, OBJC_ASSOCIATION_RETAIN);
		}
		return;
	}
	if (window == NULL && stored == NULL) {
		original_invalidate_background(self, selector);
		return;
	}
	hidden = window == NULL || ((BOOL (*)(id, SEL))objc_msgSend)(window, ccbg_sel_hidden);
	/* (held across the original call: the store is made after it, and the view's collection may be replaced meanwhile) */
	tc = ((id (*)(id, SEL))objc_msgSend)(self, ccbg_sel_traits);
	if (tc != NULL) {
		CFRetain((CFTypeRef)tc);
	}
	changed[0] = 0;
	if (tc != NULL && stored != NULL) {
		strict = equal = ((BOOL (*)(id, SEL, id))objc_msgSend)(tc, ccbg_sel_equal, stored);
		if (!strict && ccbg_mode != 2 && site == CCBG_SITE_REGISTRY) {
			/* (=3, and =1 to tell what =3 would do: isEqual: is false for collections that print alike -- run 220249 calls 7
			 * and 56 -- through a trait the description omits. Equal as printed counts, except when the omitted trait is
			 * the glass elevation, which the material reads (-[UITraitCollection _glassElevationLevel] under
			 * _invalidateBackground in run 212247's dismiss turn L25761). Unproven that nothing else omitted is read: the
			 * soft skips are counted and the first named, to look for a stale material on the phone) */
			static char printed_now[CCBG_DESC], printed_was[CCBG_DESC];
			const char *a = ccbg_printed(tc, printed_now, sizeof(printed_now));
			const char *b = ccbg_printed(stored, printed_was, sizeof(printed_was));

			if (a != NULL && b != NULL && strcmp(a, b) == 0) {
				ccbg_changed(tc, stored, changed, sizeof(changed));
				soft = equal = strstr(changed, "GlassElevation") == NULL && strstr(changed, "glassElevation") == NULL;
			}
		}
	}
	/* (a hidden or detached window's call is skipped unstored only while the user's settings traits are the stored ones: a
	 * dark mode or Dynamic Type change made while Control Center is closed rebuilds there and then, since no call at the next
	 * open is known to come for every view that registered for it) */
	settled = hidden && stored != NULL && ccbg_settings_equal(tc, stored);
	skip = site == CCBG_SITE_REGISTRY && stored != NULL && (settled || equal);
	ccbg_calls++;
	{
		double now_s = ccbg_uptime();

		if (ccbg_b_calls != 0 && now_s - ccbg_b_last > CCBG_BURST_GAP) {
			ccbg_say_burst("ended");
			ccbg_b_calls = ccbg_b_skipped = ccbg_b_registry = ccbg_b_visibility = ccbg_b_other = ccbg_b_hidden = ccbg_b_soft = 0;
		}
		if (ccbg_b_calls == 0) {
			ccbg_bursts++;
			ccbg_b_start = now_s;
		}
		ccbg_b_last = now_s;
		ccbg_b_calls++;
		ccbg_b_hidden += hidden;
		ccbg_b_registry += site == CCBG_SITE_REGISTRY;
		ccbg_b_visibility += site == CCBG_SITE_VISIBILITY;
		ccbg_b_other += site != CCBG_SITE_REGISTRY && site != CCBG_SITE_VISIBILITY;
		if (skip) {
			ccbg_b_skipped++;
			ccbg_b_soft += soft;
			ccbg_soft += soft;
		}
		if (ccbg_b_calls % 10 == 0) {
			ccbg_say_burst("so far");
		}
	}
	if (site == CCBG_SITE_REGISTRY) {
		ccbg_registry++;
	} else if (site == CCBG_SITE_VISIBILITY) {
		ccbg_visibility++;
	} else {
		ccbg_other++;
	}
	if (ccbg_mode == 1 && (ccbg_logged < CCBG_LOG_CALLS ||
	    ((site == CCBG_SITE_REGISTRY || (stored != NULL && !strict)) && ccbg_logged_interesting < CCBG_LOG_INTERESTING))) {
		static char now[2048], before[2048], only_now[360], only_before[360];

		if (ccbg_logged++ >= CCBG_LOG_CALLS) {
			ccbg_logged_interesting++;
		}
		ccbg_desc(tc, now, sizeof(now));
		if (stored != NULL) {
			ccbg_desc(stored, before, sizeof(before));
			ccbg_diff(now, before, only_now, sizeof(only_now));
			ccbg_diff(before, now, only_before, sizeof(only_before));
			if (!strict && changed[0] == 0) {
				ccbg_changed(tc, stored, changed, sizeof(changed));
			}
		} else {
			snprintf(only_now, sizeof(only_now), "%.300s", now);
			snprintf(only_before, sizeof(only_before), "(none)");
		}
		say("hakios: sb_ccbg: call %u at uptime %.3f site=%#lx class=%s hidden=%d key=%d stored=%d equal=%d soft=%d settled=%d "
		    "skip=%d changed=%.300s now=%s was=%s\n", ccbg_calls, ccbg_b_last, (unsigned long)site,
		    class_getName(object_getClass(self)), hidden,
		    window ? (int)((BOOL (*)(id, SEL))objc_msgSend)(window, sel_registerName("isKeyWindow")) : -1, stored != NULL,
		    strict, soft, settled, skip, changed[0] != 0 ? changed : "-", only_now, only_before);
	}
	if (ccbg_mode >= 2 && skip) {
		ccbg_skipped++;
		if (soft && ccbg_soft <= 20) {
			say("hakios: sb_ccbg: soft skip %u (%s, uptime %.3f): isEqual: false, printed alike; changed %.300s\n", ccbg_soft,
			    class_getName(object_getClass(self)), ccbg_b_last, changed);
		}
		if (ccbg_skipped == 1 || ccbg_calls % CCBG_SAY_EVERY == 1) {
			ccbg_say_counts();
		}
		if (tc != NULL) {
			CFRelease((CFTypeRef)tc);
		}
		return;
	}
	ccbg_ran++;
	original_invalidate_background(self, selector);
	/* (what =2/=3 ran, its material was built for: kept, hidden or not; =1's calls that =3 would skip leave it as =3 would) */
	if (tc != NULL) {
		if (!skip) {
			objc_setAssociatedObject(self, &ccbg_key, tc, OBJC_ASSOCIATION_RETAIN);
		}
		CFRelease((CFTypeRef)tc);
	} else if (!skip && stored != NULL) {
		objc_setAssociatedObject(self, &ccbg_key, NULL, OBJC_ASSOCIATION_RETAIN);
	}
	if (ccbg_mode >= 2 && ccbg_calls % CCBG_SAY_EVERY == 1) {
		ccbg_say_counts();
	}
}

static void
cc_background_skip(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *at;

	/* default 3 (12-16 A/B, 3+2 runs: SpringBoard CPU about a third lower, GPU and fps alike); sb_ccbg=0 turns it off */
	ccbg_mode = 3;
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && (at = strstr(arguments, "sb_ccbg=")) != NULL &&
	    (at == arguments || at[-1] == ' ')) {
		ccbg_mode = at[strlen("sb_ccbg=")] - '0';
	}
	if (ccbg_mode < 1 || ccbg_mode > 3) {
		return;
	}
	ccbg_window_class = objc_getClass("SBControlCenterWindow");
	if (ccbg_window_class == NULL) {
		say("hakios: sb_ccbg: SBControlCenterWindow not found; left alone\n");
		return;
	}
	ccbg_sel_window = sel_registerName("window");
	ccbg_sel_is_kind = sel_registerName("isKindOfClass:");
	ccbg_sel_hidden = sel_registerName("isHidden");
	ccbg_sel_traits = sel_registerName("traitCollection");
	ccbg_sel_equal = sel_registerName("isEqual:");
#if defined(HAKIOS_IOS27)
	if (replace_method("UIView", "_invalidateBackground", 0x184804170UL, (IMP)ccbg_invalidate_background,
	    (IMP *)&original_invalidate_background)) {
		say("hakios: sb_ccbg: -[UIView _invalidateBackground] replaced (mode %d)\n", ccbg_mode);
	}
#else
	(void)ccbg_invalidate_background;
	say("hakios: sb_ccbg: only for iOS 27's UIKitCore; left alone\n");
#endif
}

/* Log which view classes receive trait updates in each short burst. This is observational only: every call
 * reaches UIKit's original implementation. */
#define TRAITPROBE_CLASSES 64
#define TRAITPROBE_CLASS_NAME 96
#define TRAITPROBE_BURST_GAP 0.5

static void (*original_traitprobe_update)(id, SEL, id, id, unsigned long);
static void (*original_traitprobe_did)(id, SEL, const void *);
static int traitprobe_equal_skip; /* sb_traitskip=1: skip the callback when the old and new trait collections are isEqual: */
static unsigned traitprobe_equal_skipped;
static SEL traitprobe_traits_sel, traitprobe_equal_sel;
static struct {
	char name[TRAITPROBE_CLASS_NAME];
	unsigned calls, redundant;
} traitprobe_classes[TRAITPROBE_CLASSES];
static unsigned traitprobe_burst, traitprobe_calls, traitprobe_redundant;
static double traitprobe_start, traitprobe_last;
static unsigned traitprobe_lines;

static void
traitprobe_say_burst(void)
{
	unsigned top[8], used = 0;

	for (unsigned i = 0; i < TRAITPROBE_CLASSES; i++) {
		if (traitprobe_classes[i].calls == 0) continue;
		unsigned at = used;
		if (at > 8) at = 8;
		while (at > 0 && traitprobe_classes[top[at - 1]].calls < traitprobe_classes[i].calls) at--;
		if (at < 8) {
			unsigned end = used < 8 ? used : 7;
			for (unsigned j = end; j > at; j--) top[j] = top[j - 1];
			top[at] = i;
			if (used < 8) used++;
		}
	}
	say("hakios: sb_traitprobe: burst %u uptime %.3f-%.3f s: %u calls, %u redundant, top classes: ",
	    traitprobe_burst, traitprobe_start, traitprobe_last, traitprobe_calls, traitprobe_redundant);
	for (unsigned i = 0; i < used; i++) {
		unsigned k = top[i];
		say("%s%s %u/%u", i == 0 ? "" : ", ", traitprobe_classes[k].name,
		    traitprobe_classes[k].calls, traitprobe_classes[k].redundant);
	}
	say("\n");
	memset(traitprobe_classes, 0, sizeof(traitprobe_classes));
	traitprobe_calls = traitprobe_redundant = 0;
}

static void
traitprobe_note(id self, id old, id new)
{
	double now = ccbg_uptime();
	const char *name;
	unsigned slot;
	bool redundant;

	if (!pthread_main_np()) return;
	if (traitprobe_calls != 0 && now - traitprobe_last > TRAITPROBE_BURST_GAP) {
		traitprobe_say_burst();
	}
	if (traitprobe_calls == 0) {
		traitprobe_burst++;
		traitprobe_start = now;
	}
	traitprobe_last = now;
	traitprobe_calls++;
	name = class_getName(object_getClass(self));
	for (slot = 0; slot < TRAITPROBE_CLASSES; slot++) {
		if (traitprobe_classes[slot].calls == 0 || strcmp(traitprobe_classes[slot].name, name) == 0) break;
	}
	if (slot == TRAITPROBE_CLASSES) return;
	if (traitprobe_classes[slot].calls == 0) snprintf(traitprobe_classes[slot].name, TRAITPROBE_CLASS_NAME, "%s", name);
	redundant = old != NULL && new != NULL && ((BOOL (*)(id, SEL, id))objc_msgSend)(old, traitprobe_equal_sel, new);
	traitprobe_classes[slot].calls++;
	traitprobe_classes[slot].redundant += redundant;
	traitprobe_redundant += redundant;
}

/* -[UIView _processChangesFromOldTraits:toCurrentTraits:withBehavior:] */
static void
traitprobe_update(id self, SEL selector, id old, id new, unsigned long behavior)
{
	traitprobe_note(self, old, new);
	original_traitprobe_update(self, selector, old, new, behavior);
}

/* -[UIView _traitCollectionDidChangeInternal:] takes a const _UITraitCollectionChangeDescription * (passed through
 * untouched); it only runs for a real change, so "redundant" stays 0 and the per-class call counts are the data */
static void
traitprobe_did(id self, SEL selector, const void *change)
{
	if (traitprobe_equal_skip && change != NULL) {
		id was = ((id const *)change)[0], now = ((id const *)change)[1];

		if (was != NULL && now != NULL && ((BOOL (*)(id, SEL, id))objc_msgSend)(was, traitprobe_equal_sel, now)) {
			if (++traitprobe_equal_skipped % 500 == 1) say("hakios: sb_traitskip: %u equal-trait updates skipped\n", traitprobe_equal_skipped);
			return;
		}
	}
	traitprobe_note(self, NULL, NULL);
	/* the struct starts with the previous and the current trait collection (see its type encoding); print where
	 * their descriptions first differ for the 1st call of a burst and every 150th, at most 60 lines in all */
	if (change != NULL && traitprobe_lines < 60 && (traitprobe_calls == 1 || traitprobe_calls % 150 == 0)) {
		id old = ((id const *)change)[0], cur = ((id const *)change)[1];
		SEL description = sel_registerName("description"), utf8 = sel_registerName("UTF8String");
		const char *a = NULL, *b = NULL;
		size_t k = 0;

		if (old != NULL && cur != NULL) {
			id da = ((id (*)(id, SEL))objc_msgSend)(old, description), db = ((id (*)(id, SEL))objc_msgSend)(cur, description);
			a = da ? ((const char *(*)(id, SEL))objc_msgSend)(da, utf8) : NULL;
			b = db ? ((const char *(*)(id, SEL))objc_msgSend)(db, utf8) : NULL;
		}
		if (a != NULL && b != NULL) {
			char out[400];
			size_t used = 0;
			const char *pa = strchr(a, ';'), *pb = strchr(b, ';');

			/* walk both descriptions field by field (", " apart), after the object address; keep the fields that differ */
			while (pa != NULL && pb != NULL && used < sizeof(out) - 120) {
				const char *ea = strstr(pa + 1, ", "), *eb = strstr(pb + 1, ", ");
				size_t la = ea ? (size_t)(ea - pa) : strlen(pa), lb = eb ? (size_t)(eb - pb) : strlen(pb);

				if (la != lb || strncmp(pa, pb, la) != 0) {
					used += (size_t)snprintf(out + used, sizeof(out) - used, "[%.*s -> %.*s] ", (int)(la < 60 ? la : 60), pa + 1,
					    (int)(lb < 60 ? lb : 60), pb + 1);
				}
				pa = ea; pb = eb;
			}
			(void)k;
			traitprobe_lines++;
			say("hakios: sb_traitprobe: change %s call %u differs: %s\n", class_getName(object_getClass(self)), traitprobe_calls,
			    used ? out : "(printed alike)");
		}
	}
	original_traitprobe_did(self, selector, change);
}

/* sb_traitprobe: who sets an interface-style override, and when (UIView, UIViewController, UIWindow: the ones that own the method) */
#define TP_OVR 3
static struct { Class cls; void (*orig)(id, SEL, long); } traitprobe_ovr[TP_OVR];
static unsigned traitprobe_ovr_lines;
static int traitprobe_ovr_log, traitprobe_ovr_skip; /* sb_traitprobe=1 logs; sb_ovrskip=1 drops a set that changes nothing */
static unsigned traitprobe_ovr_skipped;

static void
traitprobe_set_override(id self, SEL selector, long value)
{
	Class c = object_getClass(self);
	unsigned i;

	if (traitprobe_ovr_skip && value == ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("overrideUserInterfaceStyle"))) {
		if (++traitprobe_ovr_skipped % 100 == 1) say("hakios: sb_ovrskip: %u same-value sets dropped\n", traitprobe_ovr_skipped);
		return;
	}
	if (traitprobe_ovr_log && traitprobe_ovr_lines < 700) {
		traitprobe_ovr_lines++;
		say("hakios: sb_traitprobe: setOverrideUserInterfaceStyle:%ld on %s %p uptime %.3f main %d site %#lx\n", value,
		    class_getName(c), (void *)self, ccbg_uptime(), pthread_main_np() ? 1 : 0,
		    (((uintptr_t)__builtin_return_address(0)) & 0x7fffffffffUL) - slide);
	}
	for (; c != Nil; c = class_getSuperclass(c)) {
		for (i = 0; i < TP_OVR; i++) {
			if (traitprobe_ovr[i].cls == c && traitprobe_ovr[i].orig != NULL) {
				traitprobe_ovr[i].orig(self, selector, value);
				return;
			}
		}
	}
}

static void
traitprobe_overrides(void)
{
	static const char *const classes[TP_OVR] = {"UIView", "UIViewController", "UIWindow"};
	SEL sel = sel_registerName("setOverrideUserInterfaceStyle:");

	for (unsigned i = 0; i < TP_OVR; i++) {
		Class c = objc_getClass(classes[i]);
		unsigned n = 0;
		Method *list = c ? class_copyMethodList(c, &n) : NULL;

		for (unsigned j = 0; j < n; j++) {
			const char *name = sel_getName(method_getName(list[j]));
			if (strstr(name, "OverrideUserInterface") != NULL || strstr(name, "UserInterfaceLevel") != NULL) {
				say("hakios: sb_traitprobe: %s has %s %s\n", classes[i], name, method_getTypeEncoding(list[j]));
			}
			if (method_getName(list[j]) == sel && strcmp(method_getTypeEncoding(list[j]), "v24@0:8q16") == 0) {
				traitprobe_ovr[i].cls = c;
				traitprobe_ovr[i].orig = (void (*)(id, SEL, long))method_setImplementation(list[j], (IMP)traitprobe_set_override);
				say("hakios: sb_traitprobe: hooked %s setOverrideUserInterfaceStyle:\n", classes[i]);
			}
		}
		free(list);
	}
}

static void
trait_collection_probe(void)
{
	static const char *const names[] = {"_processChangesFromOldTraits:toCurrentTraits:withBehavior:",
	    "_traitCollectionDidChangeInternal:", "_wrappedProcessTraitChanges:withBehavior:",
	    "_updateTraitCollectionAndProcessChangesWithBehavior:previousCollection:"};
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class view;
	Method found[4];

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) return;
	traitprobe_ovr_log = boot_arg(arguments, "sb_traitprobe=1");
	traitprobe_ovr_skip = boot_arg(arguments, "sb_ovrskip=1");
	traitprobe_equal_skip = boot_arg(arguments, "sb_traitskip=1");
	if (traitprobe_ovr_skip && !traitprobe_ovr_log) {
		traitprobe_overrides();
		return;
	}
	if (!traitprobe_ovr_log) return;
	view = objc_getClass("UIView");
	for (int i = 0; i < 4; i++) {
		found[i] = view ? class_getInstanceMethod(view, sel_registerName(names[i])) : NULL;
		say("hakios: sb_traitprobe: UIView %s: %s %s\n", names[i], found[i] ? "found" : "missing",
		    found[i] ? method_getTypeEncoding(found[i]) : "-");
	}
	traitprobe_overrides();
	traitprobe_traits_sel = sel_registerName("traitCollection");
	traitprobe_equal_sel = sel_registerName("isEqual:");
	/* shortcut: argument widths taken from the encodings seen in the log, shape not re-checked beyond the first letters */
	if (found[0] != NULL && strncmp(method_getTypeEncoding(found[0]), "v40@0:8@16@24", 13) == 0) {
		original_traitprobe_update = (void (*)(id, SEL, id, id, unsigned long))method_setImplementation(found[0], (IMP)traitprobe_update);
		say("hakios: sb_traitprobe: hooked _processChangesFromOldTraits (bursts of 0.5 s)\n");
	} else if (found[1] != NULL && strncmp(method_getTypeEncoding(found[1]), "v24@0:8r^{", 10) == 0) {
		original_traitprobe_did = (void (*)(id, SEL, const void *))method_setImplementation(found[1], (IMP)traitprobe_did);
		say("hakios: sb_traitprobe: hooked _traitCollectionDidChangeInternal (bursts of 0.5 s)\n");
	} else {
		say("hakios: sb_traitprobe: no usable method; left alone\n");
	}
}

/*
 * The occlusion update at the end of a layout transition run later (boot-arg sb_occl_defer=MS; 0 or unset = off).
 * -[SBHomeScreenController layoutStateTransitionCoordinator:transitionDidEndWithTransitionContext:] calls
 * -[SBHomeScreenController _updateVisibleIconsAfterOcclusionChange] synchronously: the main-thread turn after the app launch
 * transition (201 ms in run 193450, L26786) that overlaps the 112 and 62 ms frames. Inside that handler the call is
 * coalesced and run once from the main queue MS milliseconds later; a call from anywhere else while one is pending runs
 * at once and cancels the pending one, so the state is never older than the last request.
 */
static void (*original_transition_did_end)(id, SEL, id, id);
static void (*original_update_visible)(id, SEL);
static int occl_depth;
static unsigned occl_ms;
static unsigned occl_deferred, occl_run, occl_merged;
static unsigned occl_generation;
static id occl_pending;

static void
occl_say(void)
{
	if ((occl_run + occl_merged) % 10 == 1) {
		say("hakios: sb_occl_defer: deferred %u, run %u (%u merged into a direct call)\n", occl_deferred, occl_run, occl_merged);
	}
}

static void
occl_update_visible(id self, SEL selector)
{
	/* (the state is the main thread's: a call from another thread, or for another controller than the one pending, is
	 * made as it came) */
	if (!pthread_main_np() || (occl_pending != NULL && occl_pending != self)) {
		original_update_visible(self, selector);
		return;
	}
	if (occl_depth > 0) {
		if (occl_deferred++ == 0) {
			say("hakios: sb_occl_defer: first deferral (%u ms)\n", occl_ms);
		}
		if (occl_pending == NULL) {
			unsigned generation = ++occl_generation;

			occl_pending = (id)CFRetain((CFTypeRef)self);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)occl_ms * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				id target = occl_pending;

				if (target == NULL || generation != occl_generation) {
					return;
				}
				occl_pending = NULL;
				occl_run++;
				original_update_visible(target, selector);
				CFRelease((CFTypeRef)target);
				occl_say();
			});
		}
		return;
	}
	if (occl_pending != NULL) {
		id target = occl_pending;

		occl_pending = NULL;
		occl_generation++;
		CFRelease((CFTypeRef)target);
		occl_merged++;
		occl_say();
	}
	original_update_visible(self, selector);
}

static void
occl_transition_did_end(id self, SEL selector, id coordinator, id context)
{
	bool main = pthread_main_np() != 0;

	occl_depth += main;
	original_transition_did_end(self, selector, coordinator, context);
	occl_depth -= main;
}

static void
occlusion_update_defer(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *at;
	Class cls = objc_getClass("SBHomeScreenController");
	Method end, update;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || (at = strstr(arguments, "sb_occl_defer=")) == NULL ||
	    (at != arguments && at[-1] != ' ')) {
		return;
	}
	occl_ms = (unsigned)strtoul(at + strlen("sb_occl_defer="), NULL, 10);
	if (occl_ms == 0) {
		return;
	}
	end = cls ? class_getInstanceMethod(cls, sel_registerName("layoutStateTransitionCoordinator:transitionDidEndWithTransitionContext:")) : NULL;
	update = cls ? class_getInstanceMethod(cls, sel_registerName("_updateVisibleIconsAfterOcclusionChange")) : NULL;
	if (end == NULL || update == NULL) {
		say("hakios: sb_occl_defer: %s not found; left alone\n", cls == NULL ? "SBHomeScreenController" :
		    end == NULL ? "layoutStateTransitionCoordinator:transitionDidEndWithTransitionContext:" : "_updateVisibleIconsAfterOcclusionChange");
		return;
	}
	original_update_visible = (void (*)(id, SEL))method_setImplementation(update, (IMP)occl_update_visible);
	original_transition_did_end = (void (*)(id, SEL, id, id))method_setImplementation(end, (IMP)occl_transition_did_end);
	say("hakios: sb_occl_defer: the icon visibility update at a transition's end runs %u ms later\n", occl_ms);
}


/*
 * Widget pages' icon views and widget stacks kept alive across swipes (boot-arg sb_keep_widgets=1; default off:
 * a workaround ported from telegdyd's fork, 293dc600 with the order of fa2e6ec6). 27.2 only. Measured
 * 2026-12-22, 3 boots a side: 1 halves the home swipes' frames of 33 ms or more, but Control Center and app opening lose;
 * for Today View alone it gained nothing.
 * When Today View or a Home Screen page with widgets swipes off screen SpringBoardHome recycles its icon views
 * (-[SBIconListView setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:] with a visibility of
 * not-visible or no visible cells), -[SBHWidgetStackViewController _updateWidgetViewsWithAnimationUpdateMode:] removes
 * the child widget containers and hosts while (_appearState == 0 && !forcesVisible), and setContentVisibility: /
 * setPresentationMode: put the stacks to not-visible / Static (a snapshot, unarchived again on the way back), so the
 * widgets are made again on each return. Four hooks, only on an attached, unpurged list whose iconLocation is Today
 * View, its overlay, or the root (with widgets):
 *   - setCellVisibility: a hide of a list that has widgets is made a show of the cells already there (visibility 0, no
 *     index sets);
 *   - forcesVisible: YES for a stack inside such a list;
 *   - setContentVisibility: (a value >= 2 when it is <= 1) and setPresentationMode: (not Live when Live) of such a
 *     stack are skipped, while the UI is unlocked.
 * The four IMPs are 24B119's (SpringBoardHome), each checked by replace_method; the hooks go in before home_screen_pages
 * (sb_pages=1), whose own replacement of setCellVisibility: then calls this one as its original.
 * Each hook says its first change and every 256th: "hakios: sb_keep_widgets: NAME changed N".
 */
#if defined(HAKIOS_IOS27)
static void (*original_kw_cells)(id, SEL, unsigned long, id, id);
static BOOL (*original_kw_forces)(id, SEL);
static void (*original_kw_content)(id, SEL, unsigned long);
static void (*original_kw_mode)(id, SEL, unsigned long);
static Class kw_list_class;
static unsigned kw_changed[4];

static void
kw_count(int which)
{
	static const char *const names[4] = { "setCellVisibility", "forcesVisible", "setContentVisibility", "setPresentationMode" };
	unsigned n = ++kw_changed[which];

	if (n == 1 || n % 256 == 0) {
		say("hakios: sb_keep_widgets: %s changed %u\n", names[which], n);
	}
}

static bool
kw_widget_location(id location)
{
	const char *name = location != NULL ? text_of(location) : "";

	return strcmp(name, "SBIconLocationTodayView") == 0 || strcmp(name, "SBIconLocationTodayViewOverlay") == 0 ||
	    strcmp(name, "SBIconLocationRoot") == 0 || strcmp(name, "SBIconLocationRootWithWidgets") == 0;
}

static bool
kw_kept_list(id list)
{
	return !SEND(BOOL, list, "isPurged") && SEND(id, list, "superview") != NULL &&
	    kw_widget_location(SEND(id, list, "iconLocation"));
}

/* the kept list a widget stack's view is in (the nearest SBIconListView above it), or nil */
static id
kw_list_of(id stack)
{
	id view = SEND(id, stack, "viewIfLoaded");

	for (int depth = 0; view != NULL && depth < 24; depth++) {
		if (SEND1(BOOL, view, "isKindOfClass:", Class, kw_list_class)) {
			return kw_kept_list(view) ? view : NULL;
		}
		view = SEND(id, view, "superview");
	}
	return NULL;
}

static bool
kw_ui_locked(void)
{
	static Class cls;
	id manager;

	if (cls == NULL) {
		cls = objc_getClass("SBLockScreenManager");
	}
	manager = cls != NULL ? ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("sharedInstance")) : NULL;
	return manager == NULL || SEND(BOOL, manager, "isUILocked");
}

static void
kw_set_cell_visibility(id self, SEL selector, unsigned long visibility, id visible, id prefetched)
{
	if (visibility != 0 && kw_kept_list(self) && SEND(BOOL, self, "containsWidget")) {
		bool hiding = visibility == 2 || (visibility == 1 && (visible == NULL || SEND(unsigned long, visible, "count") == 0) &&
		    (prefetched == NULL || SEND(unsigned long, prefetched, "count") == 0));

		if (!hiding || SEND(unsigned long, self, "numberOfDisplayedIconViews") > 0) {
			kw_count(0);
			visibility = 0;
			visible = prefetched = NULL;
		}
	}
	original_kw_cells(self, selector, visibility, visible, prefetched);
}

static BOOL
kw_forces_visible(id self, SEL selector)
{
	if (original_kw_forces(self, selector)) {
		return YES;
	}
	if (kw_list_of(self) != NULL) {
		kw_count(1);
		return YES;
	}
	return NO;
}

static void
kw_set_content_visibility(id self, SEL selector, unsigned long visibility)
{
	if (visibility >= 2 && SEND(unsigned long, self, "contentVisibility") <= 1 && !kw_ui_locked() && kw_list_of(self) != NULL) {
		kw_count(2);
		return;
	}
	original_kw_content(self, selector, visibility);
}

static void
kw_set_presentation_mode(id self, SEL selector, unsigned long mode)
{
	if (mode != 0 && SEND(unsigned long, self, "presentationMode") == 0 && !kw_ui_locked() && kw_list_of(self) != NULL) {
		kw_count(3);
		return;
	}
	original_kw_mode(self, selector, mode);
}
#endif

static void
keep_widget_icon_views(void)
{
#if defined(HAKIOS_IOS27)
	bool cells, forces, content, mode;
	Class stack = objc_getClass("SBHWidgetStackViewController");

	if (!boot_arg_is_set("sb_keep_widgets=1")) {
		return;
	}
	kw_list_class = objc_getClass("SBIconListView");
	if (kw_list_class == NULL || stack == NULL || !class_respondsToSelector(kw_list_class, sel_registerName("containsWidget")) ||
	    !class_respondsToSelector(kw_list_class, sel_registerName("numberOfDisplayedIconViews")) ||
	    !class_respondsToSelector(kw_list_class, sel_registerName("isPurged")) ||
	    !class_respondsToSelector(stack, sel_registerName("viewIfLoaded")) ||
	    !class_respondsToSelector(stack, sel_registerName("contentVisibility")) ||
	    !class_respondsToSelector(stack, sel_registerName("presentationMode"))) {
		say("hakios: sb_keep_widgets: SBIconListView / SBHWidgetStackViewController are not what they were; left alone\n");
		return;
	}
	cells = replace_method("SBIconListView", "setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:",
	    0x1c5e23080UL, (IMP)kw_set_cell_visibility, (IMP *)&original_kw_cells);
	say("hakios: sb_keep_widgets: -[SBIconListView setCellVisibility:...] %s\n", cells ? "hooked" : "NOT hooked");
	forces = replace_method("SBHWidgetStackViewController", "forcesVisible", 0x1c604ffe0UL, (IMP)kw_forces_visible,
	    (IMP *)&original_kw_forces);
	say("hakios: sb_keep_widgets: -[SBHWidgetStackViewController forcesVisible] %s\n", forces ? "hooked" : "NOT hooked");
	content = replace_method("SBHWidgetStackViewController", "setContentVisibility:", 0x1c604acfcUL,
	    (IMP)kw_set_content_visibility, (IMP *)&original_kw_content);
	say("hakios: sb_keep_widgets: -[SBHWidgetStackViewController setContentVisibility:] %s\n", content ? "hooked" : "NOT hooked");
	mode = replace_method("SBHWidgetStackViewController", "setPresentationMode:", 0x1c604ad20UL, (IMP)kw_set_presentation_mode,
	    (IMP *)&original_kw_mode);
	say("hakios: sb_keep_widgets: -[SBHWidgetStackViewController setPresentationMode:] %s\n", mode ? "hooked" : "NOT hooked");
#endif
}

/*
 * Control Center's status bar kept between presentations (boot-arg sb_ccreuse; default on, sb_ccreuse=0 off).
 * Every present costs the main thread a fresh CCUIStatusBar: -[CCUIHeaderPocketView setMode:orientationHint:] (27.2:
 * 0x226c3e3e4) returns at once when the mode is unchanged; else it removes and releases the old header background view and
 * the old status bar, and, for mode 1 and 2 (0 = dismissed: nothing is built), builds the new one --
 *   [[CCUIStatusBar alloc] initWithFrame:self.bounds windowScene:scene]; setOrientation:hint; setAlignCompactAndExpandedStatusBars:
 *   (mode == 1); setDelegate:self.statusBarDelegate; addSubview:; prepareForPresentation; setNeedsLayout; layoutIfNeeded;
 *   _updateAlpha
 * and -[CCUIMainViewController _endDismissalWithUUID:animated:] (0x226c4f2ac) ends with setMode:0 orientationHint:0 on the
 * overlayHeaderView, so each dismiss destroys the bar and each open builds it again (initWithFrame:windowScene: ~24 ms of the
 * 341 ms open turn -- STUIStatusBar's visual provider and regions -- and the teardown in the ~34 ms of the dismiss).
 * Here, when a mode change to 0 is about to release the bar, one reference of it is kept; when the next mode change builds
 * one, -[CCUIStatusBar initWithFrame:windowScene:] (inside that call only) hands back the kept bar for the same window scene
 * (after releasing the not yet initialised allocation), its frame, alpha, transform and hidden state set back to what a new
 * one has. Everything the original then does to the new bar (orientation, alignment, delegate, addSubview, prepare, layout,
 * alpha) it does to this one, and attaching it to the window registers it with the status bar server again, which pushes the
 * current data, as for a new one. Nothing else is touched; the module views, glass views and traits are not.
 */
static void (*original_hp_set_mode)(id, SEL, unsigned long, long);
static id (*original_ccsb_init)(id, SEL, CGRect, id);
static id ccreuse_parked;
static int ccreuse_depth;
static unsigned ccreuse_parks, ccreuse_reuses, ccreuse_misses;

#define CCREUSE_SAY_EVERY 10
#define CCREUSE_DIAG_CALLS 12

static void
ccreuse_set_mode(id self, SEL selector, unsigned long mode, long hint)
{
	long current = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("mode"));
	static unsigned calls;

	if (calls < CCREUSE_DIAG_CALLS) {
		calls++;
		say("hakios: sb_ccreuse: setMode:%lu orientationHint:%ld on a %s (mode was %ld, statusBar %s, parked %s)\n", mode, hint,
		    object_getClassName(self), current, ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("statusBar")) ?
		    object_getClassName(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("statusBar"))) : "nil",
		    ccreuse_parked ? "yes" : "no");
	}
	if (mode == 0 && current != 0 && ccreuse_parked == nil) {
		id bar = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("statusBar"));

		if (bar != nil) {
			ccreuse_parked = ((id (*)(id, SEL))objc_msgSend)(bar, sel_registerName("retain"));
			ccreuse_parks++;
			if (ccreuse_parks <= CCREUSE_DIAG_CALLS || ccreuse_parks % CCREUSE_SAY_EVERY == 1) {
				say("hakios: sb_ccreuse: Control Center's status bar %p parked (%u so far)\n", (void *)bar, ccreuse_parks);
			}
		}
	}
	ccreuse_depth++;
	original_hp_set_mode(self, selector, mode, hint);
	ccreuse_depth--;
}

static id
ccreuse_init(id self, SEL selector, CGRect frame, id scene)
{
	id bar = ccreuse_parked;
	static unsigned calls;

	if (calls < CCREUSE_DIAG_CALLS) {
		calls++;
		say("hakios: sb_ccreuse: %s initWithFrame:windowScene: (inside setMode: %d, parked %s%s%s)\n", object_getClassName(self),
		    ccreuse_depth, bar ? "yes" : "no", bar ? ", its superview " : "",
		    bar ? (((id (*)(id, SEL))objc_msgSend)(bar, sel_registerName("superview")) ? "set" : "nil") : "");
	}
	if (ccreuse_depth > 0 && bar != nil) {
		ccreuse_parked = nil;
		id superview = ((id (*)(id, SEL))objc_msgSend)(bar, sel_registerName("superview"));
		id bar_scene = ((id (*)(id, SEL))objc_msgSend)(bar, sel_registerName("windowScene"));

		if (superview == nil && (bar_scene == nil || bar_scene == scene)) {
			CGAffineTransform identity = { 1, 0, 0, 1, 0, 0 }; /* (CGAffineTransformIdentity: CoreGraphics is not linked here) */

			((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
			((void (*)(id, SEL, CGRect))objc_msgSend)(bar, sel_registerName("setFrame:"), frame);
			((void (*)(id, SEL, CGFloat))objc_msgSend)(bar, sel_registerName("setAlpha:"), 1.0);
			((void (*)(id, SEL, CGAffineTransform))objc_msgSend)(bar, sel_registerName("setTransform:"), identity);
			((void (*)(id, SEL, BOOL))objc_msgSend)(bar, sel_registerName("setHidden:"), NO);
			ccreuse_reuses++;
			if (ccreuse_reuses <= CCREUSE_DIAG_CALLS || ccreuse_reuses % CCREUSE_SAY_EVERY == 1) {
				say("hakios: sb_ccreuse: Control Center's status bar %p reused (%u so far, %u parked, %u not usable; its scene %p, asked %p)\n",
				    (void *)bar, ccreuse_reuses, ccreuse_parks, ccreuse_misses, (void *)bar_scene, (void *)scene);
			}
			return bar;
		}
		ccreuse_misses++;
		say("hakios: sb_ccreuse: the parked bar %p not usable: superview %p, its scene %p, asked %p (%u so far)\n", (void *)bar,
		    (void *)superview, (void *)bar_scene, (void *)scene, ccreuse_misses);
		((void (*)(id, SEL))objc_msgSend)(bar, sel_registerName("release"));
	}
	return original_ccsb_init(self, selector, frame, scene);
}

/*
 * Control Center's modules made ready once after the start (default on; sb_ccwarm=0 off). The first open after a boot
 * builds the modules' controls and freezes for ~440 ms (~350 with this: 12-26, 4+4 boots); here each module is shown and hidden once, one per CCWARM_STEP_MS,
 * while Control Center's window is hidden.
 * A module that raises ends SpringBoard (this file is C, no handler), so it is tried once a boot: the next SpringBoard skips it.
 */
#define CCWARM_DELAY_S  20
#define CCWARM_STEP_MS  150

#define CCWARM_MARK     "/private/var/mobile/Library/hakios-ccwarm.boot"

static id ccwarm_window;
static CFMutableArrayRef ccwarm_modules;
static unsigned ccwarm_done, ccwarm_skipped;
static double ccwarm_spent;

static void
ccwarm_collect(id controller)
{
	id children = SEND(id, controller, "childViewControllers");
	unsigned long n = SEND(unsigned long, children, "count");

	for (unsigned long i = 0; i < n; i++) {
		id child = SEND1(id, children, "objectAtIndex:", unsigned long, i);

		if (strcmp(object_getClassName(child), "CCUIContentModuleContainerViewController") != 0) {
			ccwarm_collect(child);
			continue;
		}
		id content = SEND(id, child, "childViewControllers");
		for (unsigned long j = 0, m = SEND(unsigned long, content, "count"); j < m; j++) {
			CFArrayAppendValue(ccwarm_modules, SEND1(id, content, "objectAtIndex:", unsigned long, j));
		}
	}
}

static void
ccwarm_step(void *unused)
{
	(void)unused;
	long left = CFArrayGetCount(ccwarm_modules);

	/* done, or somebody pulled Control Center down: the rest is left to iOS */
	if (left == 0 || !SEND(BOOL, ccwarm_window, "isHidden")) {
		say("hakios: sb_ccwarm: %u modules made ready in %.0f ms (%u not hidden or not loaded, %ld left)\n",
		    ccwarm_done, ccwarm_spent * 1e3, ccwarm_skipped, left);
		CFRelease(ccwarm_modules);
		CFRelease(ccwarm_window);
		ccwarm_modules = NULL;
		ccwarm_window = NULL;
		return;
	}
	id module = (id)CFRetain(CFArrayGetValueAtIndex(ccwarm_modules, 0));
	CFArrayRemoveValueAtIndex(ccwarm_modules, 0);
	/* _appearState 0: disappeared */
	if (class_respondsToSelector(object_getClass(module), sel_registerName("_appearState")) &&
	    SEND(int, module, "_appearState") == 0 && SEND(BOOL, module, "isViewLoaded")) {
		void (*appear)(id, SEL, BOOL, BOOL) = (void (*)(id, SEL, BOOL, BOOL))objc_msgSend;
		SEL begin = sel_registerName("beginAppearanceTransition:animated:");
		double start = CFAbsoluteTimeGetCurrent();
		id view = SEND(id, module, "view");

		appear(module, begin, YES, NO);
		SEND(void, view, "setNeedsLayout");
		SEND(void, view, "layoutIfNeeded");
		SEND(void, module, "endAppearanceTransition");
		appear(module, begin, NO, NO);
		SEND(void, module, "endAppearanceTransition");
		ccwarm_spent += CFAbsoluteTimeGetCurrent() - start;
		ccwarm_done++;
	} else {
		ccwarm_skipped++;
	}
	CFRelease(module);
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, CCWARM_STEP_MS * NSEC_PER_MSEC), dispatch_get_main_queue(), NULL, ccwarm_step);
}

/* true once a boot: the mark holds the boot's start time. A mark that cannot be written counts as tried. */
static bool
ccwarm_first_this_boot(void)
{
	struct timeval boot = { 0 }, was = { 0 };
	size_t size = sizeof(boot);
	int fd;
	bool first;

	if (sysctlbyname("kern.boottime", &boot, &size, NULL, 0) != 0 || (fd = open(CCWARM_MARK, O_RDWR | O_CREAT, 0644)) < 0) {
		return false;
	}
	first = pread(fd, &was, sizeof(was), 0) != sizeof(was) || was.tv_sec != boot.tv_sec || was.tv_usec != boot.tv_usec;
	first = first && pwrite(fd, &boot, sizeof(boot), 0) == sizeof(boot) && fsync(fd) == 0;
	close(fd);
	return first;
}

static void
ccwarm_start(void *unused)
{
	(void)unused;
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id scenes = SEND(id, SEND(id, app, "connectedScenes"), "allObjects");

	for (unsigned long i = 0, n = SEND(unsigned long, scenes, "count"); i < n; i++) {
		id scene = SEND1(id, scenes, "objectAtIndex:", unsigned long, i);

		if (!class_respondsToSelector(object_getClass(scene), sel_registerName("windows"))) {
			continue;
		}
		id windows = SEND(id, scene, "windows");
		for (unsigned long j = 0, m = SEND(unsigned long, windows, "count"); j < m; j++) {
			id window = SEND1(id, windows, "objectAtIndex:", unsigned long, j);

			if (strcmp(object_getClassName(window), "SBControlCenterWindow") != 0) {
				continue;
			}
			id root = SEND(id, window, "rootViewController");
			if (root == NULL || !SEND(BOOL, window, "isHidden")) {
				say("hakios: sb_ccwarm: Control Center's window in use or empty; nothing done\n");
				return;
			}
			if (!ccwarm_first_this_boot()) {
				say("hakios: sb_ccwarm: already tried this boot, or no mark could be written; nothing done\n");
				return;
			}
			ccwarm_window = (id)CFRetain(window);
			ccwarm_modules = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
			ccwarm_collect(root);
			say("hakios: sb_ccwarm: %ld modules found\n", (long)CFArrayGetCount(ccwarm_modules));
			ccwarm_step(NULL);
			return;
		}
	}
	say("hakios: sb_ccwarm: no SBControlCenterWindow yet; nothing done\n");
}

static void
cc_warm(void)
{
	if (!boot_arg_is_set("sb_ccwarm=0")) {
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, CCWARM_DELAY_S * NSEC_PER_SEC), dispatch_get_main_queue(), NULL, ccwarm_start);
	}
}

static void
cc_status_bar_reuse(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class pocket, bar;
	Method set_mode, init;
	SEL needed[] = { sel_registerName("mode"), sel_registerName("statusBar"), sel_registerName("windowScene"),
	    sel_registerName("superview"), sel_registerName("setFrame:"), sel_registerName("setAlpha:"),
	    sel_registerName("setTransform:"), sel_registerName("setHidden:") };

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && boot_arg(arguments, "sb_ccreuse=0")) {
		return;
	}
	pocket = objc_getClass("CCUIHeaderPocketView");
	bar = objc_getClass("CCUIStatusBar");
	set_mode = pocket ? class_getInstanceMethod(pocket, sel_registerName("setMode:orientationHint:")) : NULL;
	init = bar ? class_getInstanceMethod(bar, sel_registerName("initWithFrame:windowScene:")) : NULL;
	if (set_mode == NULL || init == NULL || !class_respondsToSelector(pocket, needed[0]) ||
	    !class_respondsToSelector(pocket, needed[1]) || !class_respondsToSelector(bar, needed[2]) ||
	    !class_respondsToSelector(bar, needed[3]) || !class_respondsToSelector(bar, needed[4]) ||
	    !class_respondsToSelector(bar, needed[5]) || !class_respondsToSelector(bar, needed[6]) ||
	    !class_respondsToSelector(bar, needed[7])) {
		say("hakios: Control Center's status bar not reused (sb_ccreuse): %s not found\n",
		    pocket == NULL ? "CCUIHeaderPocketView" : bar == NULL ? "CCUIStatusBar" :
		    set_mode == NULL ? "setMode:orientationHint:" : init == NULL ? "initWithFrame:windowScene:" : "a selector");
		return;
	}
	original_ccsb_init = (id (*)(id, SEL, CGRect, id))method_setImplementation(init, (IMP)ccreuse_init);
	original_hp_set_mode = (void (*)(id, SEL, unsigned long, long))method_setImplementation(set_mode, (IMP)ccreuse_set_mode);
	say("hakios: Control Center's status bar kept between presentations (sb_ccreuse)\n");
}


/*
 * Control Center's window left in place, transparent, after a dismiss (boot-arg sb_cckeep=1; default off: prototype).
 * -[SBControlCenterController _updateWindowVisibility] (27.2: 0x227685418) ends each dismiss with resignAsKeyWindow and
 * setHidden:YES and begins each present with makeKeyAndVisible, each only when isHidden says it is needed. Every one of those
 * switches is followed by a trait pass over the whole Control Center (run 133624: 486 callbacks after a dismiss, 881 on an
 * open), most with no trait changed that a description prints. Here the hide made from inside that method is not passed on: the window's
 * layer gets opacity 0 and takes no hits, and isHidden says YES to that method alone, so the next present still makes the
 * window key. Any other caller's setHidden: goes through, and the layer stays transparent until the next present.
 */
#if defined(HAKIOS_IOS27)
static void (*original_cckeep_update)(id, SEL);
static void (*original_cckeep_set_hidden)(id, SEL, BOOL);
static BOOL (*original_cckeep_is_hidden)(id, SEL);
static void (*original_cckeep_make_key)(id, SEL);
static id cckeep_window;        /* the window that is kept now; compared only */
static int cckeep_depth;        /* inside _updateWindowVisibility (main thread) */
static unsigned cckeep_hides;

static void
cckeep_show_layer(id window, bool shown)
{
	id layer = SEND(id, window, "layer");

	SEND1(void, layer, "setOpacity:", float, shown ? 1.0f : 0.0f);
	SEND1(void, layer, "setAllowsHitTesting:", BOOL, shown);
	cckeep_window = shown ? NULL : window;
}

static void
cckeep_update(id self, SEL selector)
{
	cckeep_depth++;
	original_cckeep_update(self, selector);
	cckeep_depth--;
}

static void
cckeep_set_hidden(id self, SEL selector, BOOL hidden)
{
	if (hidden && cckeep_depth > 0) {
		cckeep_show_layer(self, false);
		if (++cckeep_hides % 10 == 1) {
			say("hakios: sb_cckeep: Control Center's window kept, transparent (%u so far)\n", cckeep_hides);
		}
		return;
	}
	original_cckeep_set_hidden(self, selector, hidden);
}

static BOOL
cckeep_is_hidden(id self, SEL selector)
{
	return (cckeep_depth > 0 && self == cckeep_window) || original_cckeep_is_hidden(self, selector);
}

static void
cckeep_make_key(id self, SEL selector)
{
	if (self == cckeep_window) {
		cckeep_show_layer(self, true);
	}
	original_cckeep_make_key(self, selector);
}

/* give `cls` its own method for `name`; false when it has one already */
static bool
cckeep_override(Class cls, const char *name, IMP replacement)
{
	SEL selector = sel_registerName(name);
	Method method = class_getInstanceMethod(cls, selector);

	return method != NULL && class_addMethod(cls, selector, replacement, method_getTypeEncoding(method));
}
#endif

static void
control_center_keep_window(void)
{
#if defined(HAKIOS_IOS27)
	Class window = objc_getClass("SBControlCenterWindow"), layer = objc_getClass("CALayer");

	if (!boot_arg_is_set("sb_cckeep=1")) {
		return;
	}
	if (window == NULL || layer == NULL || !class_respondsToSelector(layer, sel_registerName("setAllowsHitTesting:"))) {
		say("hakios: sb_cckeep: SBControlCenterWindow or -[CALayer setAllowsHitTesting:] not found; left alone\n");
		return;
	}
	/* the window's overrides act only on a kept window, and nothing is kept before the last hook is in */
	original_cckeep_set_hidden = (void (*)(id, SEL, BOOL))class_getMethodImplementation(window, sel_registerName("setHidden:"));
	original_cckeep_is_hidden = (BOOL (*)(id, SEL))class_getMethodImplementation(window, sel_registerName("isHidden"));
	original_cckeep_make_key = (void (*)(id, SEL))class_getMethodImplementation(window, sel_registerName("makeKeyAndVisible"));
	if (!cckeep_override(window, "setHidden:", (IMP)cckeep_set_hidden) ||
	    !cckeep_override(window, "isHidden", (IMP)cckeep_is_hidden) ||
	    !cckeep_override(window, "makeKeyAndVisible", (IMP)cckeep_make_key)) {
		say("hakios: sb_cckeep: SBControlCenterWindow has methods of its own; Control Center's window hidden as before\n");
		return;
	}
	say("hakios: sb_cckeep: %s\n", replace_method("SBControlCenterController", "_updateWindowVisibility", 0x227685418UL,
	    (IMP)cckeep_update, (IMP *)&original_cckeep_update) ? "Control Center's window is kept after a dismiss" : "NOT hooked");
#endif
}

/*
 * Control Center's pages keep their controls' views across a dismiss (boot-arg sb_ccpages=1; default off: prototype).
 * -[CCUIMainViewController _endDismissalWithUUID:animated:] takes the icon views out of the page lists and then scrolls to the
 * default page, which makes that page's views again: 228-364 ms of the main thread in 9 of 12 dismisses (run 194936). As
 * sb_keep_widgets does for the home screen's lists: for an attached, unpurged CCUIIconListView a hide (or a partial set of
 * cells) is made a show of what is there. Not together with sb_keep_widgets or sb_pages, which replace the same method.
 */
#if defined(HAKIOS_IOS27)
static void (*original_ccpages_cells)(id, SEL, unsigned long, id, id);
static Class ccpages_list_class;
static unsigned ccpages_kept;

static void
ccpages_set_cell_visibility(id self, SEL selector, unsigned long visibility, id visible, id prefetched)
{
	if (visibility != 0 && SEND1(BOOL, self, "isKindOfClass:", Class, ccpages_list_class) && !SEND(BOOL, self, "isPurged") &&
	    SEND(id, self, "superview") != NULL) {
		bool hiding = visibility == 2 || ((visible == NULL || SEND(unsigned long, visible, "count") == 0) &&
		    (prefetched == NULL || SEND(unsigned long, prefetched, "count") == 0));

		if (!hiding || SEND(unsigned long, self, "numberOfDisplayedIconViews") > 0) {
			if (++ccpages_kept % 100 == 1) {
				say("hakios: sb_ccpages: a page's controls kept (%u so far)\n", ccpages_kept);
			}
			visibility = 0;
			visible = prefetched = NULL;
		}
	}
	original_ccpages_cells(self, selector, visibility, visible, prefetched);
}
#endif

static void
control_center_keep_pages(void)
{
#if defined(HAKIOS_IOS27)
	if (!boot_arg_is_set("sb_ccpages=1")) {
		return;
	}
	ccpages_list_class = objc_getClass("CCUIIconListView");
	if (ccpages_list_class == NULL || !class_respondsToSelector(ccpages_list_class, sel_registerName("isPurged")) ||
	    !class_respondsToSelector(ccpages_list_class, sel_registerName("numberOfDisplayedIconViews"))) {
		say("hakios: sb_ccpages: CCUIIconListView is not what it was; left alone\n");
		return;
	}
	say("hakios: sb_ccpages: %s\n", replace_method("SBIconListView",
	    "setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:", 0x1c5e23080UL,
	    (IMP)ccpages_set_cell_visibility, (IMP *)&original_ccpages_cells) ? "Control Center's pages keep their controls" : "NOT hooked");
#endif
}

/*
 * Keyboard reloads with nothing to show skipped (boot-arg sb_kbskip=1; default off: opt-in).
 * Every key-window change in SpringBoard (a window made key or hidden, Control Center's pop) runs
 * -[UIKeyboardSceneDelegate _reloadInputViewsForResponder:force:fromBecomeFirstResponder:] (27.2: 0x1847e5f14), 15-21 ms. The
 * method itself is not skippable whole: before any input set is touched it tells UIKeyboardArbiter's observers
 * (willReloadInputViewsWithOldResponder:), consults the scene's keyboard client component, and updates the keyboard focus
 * assertion (updateActiveInputAssertionForResponder:, responderNeedsKeyboardFocus:) for the new responder. The work that has
 * nothing to do when no keyboard is involved is further in: -[UIKeyboardSceneDelegate setInputViews:animationStyle:]
 * (0x18481ab40) -- the one that runs prepareToMoveKeyboardForInputViewSet: (remote keyboard window, UIKBScreenTraits, render
 * config). UIKit already leaves it at once when the delegate holds no set (ivar +16 nil), the new set isEmpty and the
 * scene's responder (ivar +32) does not _disableAutomaticKeyboardUI. This also leaves it when the held set exists but
 * isEmpty as well (nothing shown, nothing to show). The reload's own earlier steps still run. Not proven for a responder
 * that changes from one to another while both sets are empty (the focus assertion is updated in the skipped part), hence off.
 */
static void (*original_set_input_views)(id, SEL, id, long);
static ptrdiff_t kb_current_offset = -1, kb_responder_offset = -1;
static SEL kb_empty_sel, kb_disable_sel;
static unsigned kbskip_count;

#define KBSKIP_SAY_EVERY 10

static bool
kbskip_responds(id object, SEL selector)
{
	return object != nil && class_respondsToSelector(object_getClass(object), selector);
}

static void
kbskip_set_input_views(id self, SEL selector, id views, long style)
{
	id current = *(id *)((char *)self + kb_current_offset);
	id responder = *(id *)((char *)self + kb_responder_offset);

	if (kbskip_responds(views, kb_empty_sel) && kbskip_responds(current, kb_empty_sel) && kbskip_responds(responder, kb_disable_sel) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(views, kb_empty_sel) && ((BOOL (*)(id, SEL))objc_msgSend)(current, kb_empty_sel) &&
	    !((BOOL (*)(id, SEL))objc_msgSend)(responder, kb_disable_sel)) {
		if (++kbskip_count % KBSKIP_SAY_EVERY == 1) {
			say("hakios: sb_kbskip: keyboard reload skipped (%u so far)\n", kbskip_count);
		}
		return;
	}
	original_set_input_views(self, selector, views, style);
}

static void
keyboard_reload_skip(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class cls;
	Method m;
	Ivar set_ivar, responder_ivar;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || !boot_arg(arguments, "sb_kbskip=1")) {
		return;
	}
	cls = objc_getClass("UIKeyboardSceneDelegate");
	m = cls ? class_getInstanceMethod(cls, sel_registerName("setInputViews:animationStyle:")) : NULL;
	kb_empty_sel = sel_registerName("isEmpty");
	kb_disable_sel = sel_registerName("_disableAutomaticKeyboardUI");
	if (m == NULL) {
		say("hakios: keyboard reload not skipped (sb_kbskip): %s\n", cls == NULL ? "no UIKeyboardSceneDelegate" : "no setInputViews:animationStyle:");
		return;
	}
	/* (by name: the early return at the top of the method tests _containerWindow == nil, then the new set isEmpty and
	 * !_responder._disableAutomaticKeyboardUI; the held set is _inputViewSet) */
	set_ivar = class_getInstanceVariable(cls, "_inputViewSet");
	responder_ivar = class_getInstanceVariable(cls, "_responder");
	if (set_ivar == NULL || responder_ivar == NULL) {
		say("hakios: keyboard reload not skipped (sb_kbskip): no ivar %s\n", set_ivar == NULL ? "_inputViewSet" : "_responder");
		return;
	}
	kb_current_offset = ivar_getOffset(set_ivar);
	kb_responder_offset = ivar_getOffset(responder_ivar);
	say("hakios: sb_kbskip: _inputViewSet at +%ld (%s), _responder at +%ld (%s)\n", (long)kb_current_offset,
	    ivar_getTypeEncoding(set_ivar), (long)kb_responder_offset, ivar_getTypeEncoding(responder_ivar));
	/* (that the objects answer isEmpty and _disableAutomaticKeyboardUI is checked at each call) */
	original_set_input_views = (void (*)(id, SEL, id, long))method_setImplementation(m, (IMP)kbskip_set_input_views);
	say("hakios: keyboard reloads with nothing to show skipped (sb_kbskip=1)\n");
}

/*
 * Skip Control Center drag stretch work (boot-arg sb_cc_stretch=0|1|2|3; default 3).
 * bit 1: skip -[CCUIOverlayStatusBarPresentationProvider _applyPageStretch]
 * bit 2: skip -[CCUIStretchApplier applyStretchTo:applyScale:applyTranslation:]
 */
static unsigned cc_page_skip_count;
static unsigned cc_icon_skip_count;

static void
skip_cc_page_stretch(__unused id self, __unused SEL sel)
{
	unsigned n = ++cc_page_skip_count;

	if (n == 1 || n == 64 || n == 256) {
		say("hakios: sb_cc_stretch: _applyPageStretch skipped (%u)\n", n);
	}
}

static void
skip_cc_icon_stretch(__unused id self, __unused SEL sel, __unused id target, __unused BOOL scale, __unused BOOL translation)
{
	unsigned n = ++cc_icon_skip_count;

	if (n == 1 || n == 64 || n == 256) {
		say("hakios: sb_cc_stretch: applyStretchTo skipped (%u)\n", n);
	}
}

static void
cc_stretch_skip(const char *arguments)
{
	int mode = 0, page = 0, icon = 0;

	if (boot_arg(arguments, "sb_cc_stretch=0")) {
		return;
	} else if (boot_arg(arguments, "sb_cc_stretch=1")) {
		mode = 1;
	} else if (boot_arg(arguments, "sb_cc_stretch=2")) {
		mode = 2;
	} else {
		mode = 3;
	}
	if (mode & 1) {
		Class cls = objc_getClass("CCUIOverlayStatusBarPresentationProvider");
		Method m = cls ? class_getInstanceMethod(cls, sel_registerName("_applyPageStretch")) : NULL;
		const char *enc = m ? method_getTypeEncoding(m) : NULL;

		if (m != NULL && method_getNumberOfArguments(m) == 2 && enc != NULL && enc[0] == 'v') {
			method_setImplementation(m, (IMP)skip_cc_page_stretch);
			page = 1;
		}
	}
	if (mode & 2) {
		Class cls = objc_getClass("CCUIStretchApplier");
		Method m = cls ? class_getInstanceMethod(cls, sel_registerName("applyStretchTo:applyScale:applyTranslation:")) : NULL;
		const char *enc = m ? method_getTypeEncoding(m) : NULL;

		if (m != NULL && method_getNumberOfArguments(m) == 5 && enc != NULL && enc[0] == 'v') {
			method_setImplementation(m, (IMP)skip_cc_icon_stretch);
			icon = 1;
		}
	}
	say("hakios: sb_cc_stretch: mode=%d page=%d icon=%d\n", mode, page, icon);
}

/*
 * The card's clip held through the close gesture's end. When the finger lets go of an app being closed, SpringBoard
 * lays the switcher out for the end of the close -- the card's clipping view (_SBFActualClippingView) goes to its final
 * bounds, 414x414 of the 896 points the card is tall -- and commits that (-[SBFluidSwitcherGestureWorkspaceTransaction
 * handleTransitionRequestForGestureComplete:fromGestureManager:] flushes; else UIKit's next update cycle does); the
 * presentation modifiers that animate the clip there from the whole card are attached only after that commit
 * (BSRunLoopPerformAfterCACommit), by a later update cycle. On an iPhone the clip has modifiers already, from the finger
 * dragging the card. Here, for a close begun right after the app opened, SpringBoard's main thread is still busy with
 * the opening (150-400 ms of processor time a transition, app-open-limits) and the drag never got its modifiers: the
 * window server drew the card clipped to its upper 46% -- the "half" of the close animation, straight across under
 * Bluetooth, 2-4 frames (01.12: 2 of 18 such closes, the commits logged in SpringBoard, the frames recorded). So a
 * clip that jumps with no modifiers and no animation of its own keeps its old bounds and position on screen (an
 * animation from the old value to the old value) until its first modifier comes, 0.6 s at most.
 * Boot-arg sb_clip_hold=1 turns it on (default 0: off, as it was).
 */
#define SB_HOLD_SECONDS 0.6
static void (*sb_uiview_set_bounds)(id, SEL, CGRect);
static void (*sb_uiview_set_center)(id, SEL, CGPoint);
static void (*sb_old_add_modifier)(id, SEL, id);

static bool
sb_hold_off(void)
{
	return false;   /* (installed only with sb_clip_hold=1) */
}

static long
sb_modifier_count(id layer)
{
	id mods = ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("presentationModifiers"));
	return mods != nil ? ((long (*)(id, SEL))objc_msgSend)(mods, sel_registerName("count")) : 0;
}

static bool sb_animated(id layer, const char *keyPath);

static void
sb_hold(id layer, const char *keyPath, const void *value, const char *type, size_t size)
{
	(void)size;
	/* (a hold already there is what the screen shows: layout sets the frame several times over, the later old values
	 * are the new ones -- replacing it held the clip at its final 414 points, the very "half") */
	{
		char k[48];
		snprintf(k, sizeof(k), "hakios.hold.%s", keyPath);
		if (sb_animated(layer, k)) return;
	}
	id key = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), keyPath);
	char holdKey[48];
	snprintf(holdKey, sizeof(holdKey), "hakios.hold.%s", keyPath);
	id hk = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), holdKey);
	id v = ((id (*)(id, SEL, const void *, const char *))objc_msgSend)((id)objc_getClass("NSValue"), sel_registerName("valueWithBytes:objCType:"), value, type);
	id a = ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("CABasicAnimation"), sel_registerName("animationWithKeyPath:"), key);
	((void (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("setFromValue:"), v);
	((void (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("setToValue:"), v);
	((void (*)(id, SEL, double))objc_msgSend)(a, sel_registerName("setDuration:"), SB_HOLD_SECONDS);
	((void (*)(id, SEL, id, id))objc_msgSend)(layer, sel_registerName("addAnimation:forKey:"), a, hk);
}

static bool
sb_animated(id layer, const char *keyPath)
{
	id key = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), keyPath);
	return ((id (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("animationForKey:"), key) != nil;
}

static void
sb_clip_set_bounds(id self, SEL cmd, CGRect b)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGRect old = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	long nm = sb_modifier_count(layer);

	sb_uiview_set_bounds(self, cmd, b);
	if (sb_hold_off() || nm != 0 || old.size.height < 100 || fabs(b.size.height - old.size.height) < old.size.height * 0.2 ||
	    sb_animated(layer, "bounds")) {
		return;
	}
	sb_hold(layer, "bounds", &old, "{CGRect={CGPoint=dd}{CGSize=dd}}", sizeof(old));
}

static void
sb_clip_set_center(id self, SEL cmd, CGPoint c)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGPoint old = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	long nm = sb_modifier_count(layer);
	bool holding = ((id (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("animationForKey:"),
	    ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "hakios.hold.bounds")) != nil;

	sb_uiview_set_center(self, cmd, c);
	/* (with its bounds: the position that went with them) */
	if (sb_hold_off() || nm != 0 || !holding || sb_animated(layer, "position")) {
		return;
	}
	sb_hold(layer, "position", &old, "{CGPoint=dd}", sizeof(old));
}

static void (*sb_uiview_set_frame)(id, SEL, CGRect);

static void
sb_clip_set_frame(id self, SEL cmd, CGRect f)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGRect old = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	CGPoint oldp = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	long nm = sb_modifier_count(layer);

	sb_uiview_set_frame(self, cmd, f);
	if (sb_hold_off() || nm != 0 || old.size.height < 100 || fabs(f.size.height - old.size.height) < old.size.height * 0.2 ||
	    sb_animated(layer, "bounds")) {
		return;
	}
	sb_hold(layer, "bounds", &old, "{CGRect={CGPoint=dd}{CGSize=dd}}", sizeof(old));
	if (!sb_animated(layer, "position")) sb_hold(layer, "position", &oldp, "{CGPoint=dd}", sizeof(oldp));
}

static void
sb_add_modifier(id self, SEL cmd, id modifier)
{
	sb_old_add_modifier(self, cmd, modifier);
	for (int k = 0; k < 2; k++) {
		id hk = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"),
		    k == 0 ? "hakios.hold.bounds" : "hakios.hold.position");
		if (((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("animationForKey:"), hk) != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("removeAnimationForKey:"), hk);
		}
	}
}

static void
sb_clip_hold_install(void)
{
	Class clip = objc_getClass("_SBFActualClippingView"), view = objc_getClass("UIView"), layer = objc_getClass("CALayer");
	Method b = class_getInstanceMethod(view, sel_registerName("setBounds:")), c = class_getInstanceMethod(view, sel_registerName("setCenter:"));
	Method fr = class_getInstanceMethod(view, sel_registerName("setFrame:"));
	Method m = class_getInstanceMethod(layer, sel_registerName("addPresentationModifier:"));
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || !boot_arg(arguments, "sb_clip_hold=1")) {
		return;
	}
	if (clip == Nil || b == NULL || c == NULL || m == NULL) {
		say("hakios: SpringBoard: the card's clip hold (sb_clip_hold=1): %s\n", clip == Nil ? "no _SBFActualClippingView" : "a method is missing");
		return;
	}
	sb_uiview_set_bounds = (void (*)(id, SEL, CGRect))method_getImplementation(b);
	sb_uiview_set_center = (void (*)(id, SEL, CGPoint))method_getImplementation(c);
	/* (the clipping view's own setBounds:/setCenter:, calling UIView's: no other view pays for it) */
	class_addMethod(clip, sel_registerName("setBounds:"), (IMP)sb_clip_set_bounds, method_getTypeEncoding(b));
	class_addMethod(clip, sel_registerName("setCenter:"), (IMP)sb_clip_set_center, method_getTypeEncoding(c));
	if (fr != NULL) {
		sb_uiview_set_frame = (void (*)(id, SEL, CGRect))method_getImplementation(fr);
		class_addMethod(clip, sel_registerName("setFrame:"), (IMP)sb_clip_set_frame, method_getTypeEncoding(fr));
	}
	sb_old_add_modifier = (void (*)(id, SEL, id))method_getImplementation(m);
	method_setImplementation(m, (IMP)sb_add_modifier);
	say("hakios: SpringBoard: the card's clip is held through the close gesture's end (sb_clip_hold=1)\n");
}

__attribute__((constructor))
static void
hakios_springboard_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	bool activation, snapshot_format, poster_switcher;
	IMP battery_lvl, battery_st;
	int token;

	if (name == NULL) {
		return;
	}
	if (strcmp(name, "SpringBoard") != 0) {
		static char who[64];

		snprintf(who, sizeof(who), " of %s", name);
		layers_of = who;
		if ((say_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			say_fd = 2;
		}
		say("hakios: in %s[%d]: its layers are said on the notification com.hakios.layers\n", name, getpid());
		/* (the display link rates in an application, too: dl_max and touch_lat, as in SpringBoard; the library gets here
		 * through etc/inject.conf's libhakios-layers line, root26-darwin.sh LAYERS="Preferences") */
		display_link_rates();
		notify_register_dispatch("com.hakios.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
			layers();
		});
		return;
	}
	/*
	 * The tweaks of the package manager's prefix, if one is installed: ElleKit's loader
	 * (/var/jb/usr/lib/TweakLoader.dylib) reads /var/jb/usr/lib/TweakInject and opens the tweaks
	 * whose Filter names this process. The kernel could insert it as well (etc/inject.conf), but
	 * only one inserted library per program is reliable here, and SpringBoard's is this one; so
	 * this one opens it, the way a jailbreak's own hook does.
	 */
	load_tweaks();
	touch_latency_in_springboard();
	/* (the rates SpringBoard's display links and animations ask the window server for: dl_max, anim_max) */
	display_link_rates();
	clock_sweep_off();
	focus_updates_off();
	/* (the cache's slide first: replace_method compares Apple's address by it; and the keep before home_screen_pages,
	 * whose replacement of setCellVisibility: then goes on to this one) */
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	keep_widget_icon_views();
	home_screen_pages();
	library_pods_gate();
	widget_host_idempotent();
	home_screen_keep_visible();
	occlusion_update_defer();
	cc_status_bar_reuse();
	control_center_keep_window();
	control_center_keep_pages();
	cc_warm();
	cc_background_skip();
	trait_collection_probe();
	keyboard_reload_skip();
	sb_clip_hold_install();
	/*
	 * Everything the Metal driver says, it says with printf, and SpringBoard's standard output
	 * goes nowhere -- so inside this process every refusal our driver prints has been invisible.
	 * That is not a small blindness: the boot of 22 October showed SpringBoard dying in Siri's
	 * orb with MTLCreateSystemDefaultDevice() answering HakiosMetalDevice, which means our
	 * device was there and refused something, and the sentence naming what was written to a
	 * file descriptor that is closed. Pointing stdout at stderr, which IS the console here, is
	 * the whole fix and it costs nothing: the driver keeps its printf, and we get to read it.
	 */
	if (dup2(say_fd, 1) < 0) {
		say("hakios: stdout could not be pointed at the console; the driver's own lines stay lost\n");
	}
	/*
	 * And unbuffered, which is the half of this that is easy to leave out and would waste the
	 * boot it is meant to serve: stdio chose its buffering when stdout was still going nowhere,
	 * so it is fully buffered, and the process we are trying to hear from ABORTS -- the buffer
	 * would go with it, holding exactly the sentence we wanted.
	 */
	setvbuf(stdout, NULL, _IONBF, 0);
	activation = replace_method("SBLockdownManager", "_setupActivationState", 0x1c4bc8dfcUL, (IMP)setup_activation_state,
	    NULL);
	_dyld_register_func_for_add_image(image_added);         /* Siri's orb, whose framework comes late */
	install_notification_auto_allow();
	replace_method("SBSetupManager", "_setSetupRequiredReason:", 0x1c4cdd3a4UL, (IMP)set_setup_required_reason,
	    (IMP *)&original_set_setup_required_reason);
	snapshot_format = replace_method_of_kind('+', "XBApplicationSnapshotManifestImpl", "_outputFormatForSnapshot:",
	    0x1f1c91480UL, (IMP)snapshot_output_format, NULL);
	plain_vibrancy();
	clock_trace_install();
	replace_method("SBLockHardwareButton", "longPress:", 0x1c4f6ab44UL, (IMP)lock_long_press,
	    (IMP *)&original_lock_long_press);
	poster_switcher = replace_method("SBMainDisplayPolicyAggregator", "_allowsCapabilityPosterSwitcherWithExplanation:",
	    0x1c507e0fcUL, (IMP)poster_switcher_allowed, (IMP *)&original_poster_switcher_allowed);
	replace_method("SBAppSwitcherPageView", "_createOrDestroyWallpaperOverlayView", 0x1c4af7860UL,
	    (IMP)switcher_wallpaper_overlay, (IMP *)&original_switcher_wallpaper_overlay);
	install_notification_light();
	/*
	 * Battery hooks on UIDevice: these are the methods every app and SpringBoard itself calls, so
	 * hooking them here in the SpringBoard process covers both the status bar and any app that
	 * reads [UIDevice currentDevice].batteryLevel. The addresses are for Darwin 16.5 (20F66).
	 */
	replace_method("UIDevice", "batteryLevel", UIDeviceBatteryLevelIMP, (IMP)battery_level, (IMP *)&original_battery_level);
	replace_method("UIDevice", "batteryState", UIDeviceBatteryStateIMP, (IMP)battery_state, (IMP *)&original_battery_state);
	replace_method("_UIBatteryView", "showsPercentage", UIBatteryViewShowsPercentageIMP, (IMP)battery_view_shows_percentage,
	    (IMP *)&original_battery_view_shows_percentage);
	replace_method("_UIBatteryView", "setShowsPercentage:", UIBatteryViewSetShowsPercentageIMP, (IMP)battery_view_set_shows_percentage,
	    (IMP *)&original_battery_view_set_shows_percentage);
	replace_method("_UIBatteryView", "_shouldShowBolt", UIBatteryViewShouldShowBoltIMP, (IMP)battery_view_should_show_bolt,
	    (IMP *)&original_battery_view_should_show_bolt);
	replace_method("_UIBatteryView", "chargePercent", UIBatteryViewChargePercentIMP, (IMP)battery_view_charge_percent,
	    (IMP *)&original_battery_view_charge_percent);
	replace_method("_UIBatteryView", "setChargePercent:", UIBatteryViewSetChargePercentIMP, (IMP)battery_view_set_charge_percent,
	    (IMP *)&original_battery_view_set_charge_percent);
	replace_method("CSBatteryChargingRingView", "batteryChargingLevel", 0x1c48c2cf4UL, (IMP)ring_charging_level,
	    (IMP *)&original_ring_charging_level);
	battery_lvl = (IMP)original_battery_level;
	battery_st  = (IMP)original_battery_state;
	say("hakios: SpringBoard: activation %s, setup assistant %s, application snapshots %s, the side button's long press %s, "
	    "battery level %s, battery state %s, poster switcher %s\n",
	    activation ? "answered here" : "NOT replaced", original_set_setup_required_reason ? "refused" : "NOT replaced",
	    snapshot_format ? "as JPEG" : "NOT changed", original_lock_long_press ? "checked" : "NOT checked",
	    battery_lvl ? "from QG" : "NOT replaced", battery_st ? "from QG" : "NOT replaced",
	    poster_switcher ? "not offered" : "NOT withheld");
	say("hakios: battery UI: shows%% %s, set-shows%% %s, bolt %s, chargePercent %s, setChargePercent %s, lockscreen ring %s\n",
	    original_battery_view_shows_percentage ? "ok" : "NO",
	    original_battery_view_set_shows_percentage ? "ok" : "NO",
	    original_battery_view_should_show_bolt ? "ok" : "NO",
	    original_battery_view_charge_percent ? "ok" : "NO",
	    original_battery_view_set_charge_percent ? "ok" : "NO",
	    original_ring_charging_level ? "ok" : "NO");
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *delay;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (delay = strstr(args, "sb_delay=")) != NULL &&
		    (delay == args || delay[-1] == ' ')) {
			usleep((useconds_t)(atof(delay + 9) * 1e6));
		}
	}
	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (the dispatch_after fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		watch_main_loop();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
				control_center_fades(arguments);
				cc_stretch_skip(arguments);
			}
		}
		say("hakios: battery: SOC=%d%% battery=%d charger=%d charging=%d\n",
	    sysctl_int("kern.redwood.battery_soc"), sysctl_int("kern.redwood.battery_present"),
	    sysctl_int("kern.redwood.battery_charger_present"), sysctl_int("kern.redwood.battery_charging"));
		battery_post_notifications();
	});
	notify_register_dispatch("com.hakios.unlock", &token, dispatch_get_main_queue(), ^(__unused int t) {
		unlock();
	});
	notify_register_dispatch("com.hakios.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
		layers();
	});
	notify_register_dispatch("com.hakios.switcher", &token, dispatch_get_main_queue(), ^(__unused int t) {
		switcher();
	});
	/*
	 * Belt-and-suspenders unlock. The user can always swipe up to open the home screen -- that
	 * works fine when the touch driver is doing its job. But if touch is still probing, has
	 * failed, or the panel is a FocalTech and the firmware upload is still chewing through
	 * ~114 KB of SPI (that takes a hot second during bring-up), the user ends up staring at a
	 * dark lock screen with nothing to swipe. So we just forcibly dismiss it after 10 seconds
	 * so Darwin always lands on the home screen even in the worst case. Harmless if touch is
	 * already working: the user just doesn't need to swipe themselves.
	 * With autounlock=0 among the kernel's arguments the lock screen stays until it is swiped away
	 * (to show the phone starting the way an iPhone does).
	 */
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "autounlock=0")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			say("hakios: the lock screen stays until it is swiped away (autounlock=0)\n");
			return;
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
	});
}
