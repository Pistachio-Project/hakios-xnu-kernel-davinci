/*
 * Navigation bar layout query cache during scroll (linked into libhakios-statusbar.dylib, which etc/inject.conf gives
 * every application). During Settings list scrolling, -[UINavigationController _observeScrollViewDidScroll:topLayoutType:]
 * repeatedly queries -[_TtC5UIKit44_UINavigationBarVisualProviderModernIOSSwift topItemHasVariableHeight] and
 * layoutHeightsFittingWidth:, which do Swift metadata/layout work on every scroll tick.
 *
 * Boot-arg ui_nav_cache=1 turns this on; default off.
 * Caching is active only on the main thread while inside _observeScrollViewDidScroll:topLayoutType:, with a 500 ms TTL
 * and invalidation on stackDidChangeFrom:, changeLayout, prepareForStackChange, traitCollectionDidChange:, and
 * updateSearchBarForPlacementChangeIfApplicable.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define NAV_CACHE_SLOTS 4
#define NAV_CACHE_TTL_NS 500000000ULL

typedef struct {
	double a;
	double b;
	double c;
} nav_heights_t;

typedef struct {
	void *provider;
	uint64_t ts_ns;
	BOOL result;
	bool valid;
} nav_var_entry_t;

typedef struct {
	void *provider;
	double width;
	uint64_t ts_ns;
	nav_heights_t result;
	bool valid;
} nav_heights_entry_t;

static atomic_bool nav_enabled;
static atomic_bool nav_hooked;
static atomic_bool nav_scroll_hooked;
static atomic_bool nav_var_hooked;
static atomic_bool nav_heights_hooked;
static atomic_int nav_inv_hooked;

static int nav_scroll_depth;
static nav_var_entry_t nav_var_cache[NAV_CACHE_SLOTS];
static unsigned nav_var_next;
static nav_heights_entry_t nav_heights_cache[NAV_CACHE_SLOTS];
static unsigned nav_heights_next;

static unsigned nav_var_hits;
static unsigned nav_heights_hits;

static void (*orig_observe_scroll)(id, SEL, id, long);
static BOOL (*orig_top_item_var_height)(id, SEL);
static nav_heights_t (*orig_layout_heights)(id, SEL, double);
static void (*orig_stack_did_change)(id, SEL, id);
static void (*orig_change_layout)(id, SEL);
static void (*orig_prepare_stack_change)(id, SEL);
static void (*orig_trait_did_change)(id, SEL, id);
static void (*orig_update_search_bar)(id, SEL);

static void
nav_say(const char *msg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, "hakios: ui_nav_cache %s[%d]: %s\n", getprogname(), getpid(), msg);
		close(fd);
	}
}

static bool
nav_boot_arg(const char *args, const char *needle)
{
	size_t nlen = strlen(needle);
	const char *p = args;

	while ((p = strstr(p, needle)) != NULL) {
		bool left_ok = (p == args || p[-1] == ' ' || p[-1] == '\t');
		char right = p[nlen];
		bool right_ok = (right == '\0' || right == ' ' || right == '\t');

		if (left_ok && right_ok) {
			return true;
		}
		p += nlen;
	}
	return false;
}

static void
nav_invalidate(void *provider)
{
	if (!pthread_main_np()) {
		return;
	}
	for (int i = 0; i < NAV_CACHE_SLOTS; i++) {
		if (nav_var_cache[i].valid && nav_var_cache[i].provider == provider) {
			nav_var_cache[i].valid = false;
		}
		if (nav_heights_cache[i].valid && nav_heights_cache[i].provider == provider) {
			nav_heights_cache[i].valid = false;
		}
	}
}

static void
hook_observe_scroll(id self, SEL sel, id scroll_view, long top_layout_type)
{
	if (!pthread_main_np()) {
		orig_observe_scroll(self, sel, scroll_view, top_layout_type);
		return;
	}
	nav_scroll_depth++;
	orig_observe_scroll(self, sel, scroll_view, top_layout_type);
	nav_scroll_depth--;
}

static BOOL
hook_top_item_var_height(id self, SEL sel)
{
	uint64_t now;
	BOOL res;

	if (!pthread_main_np()) {
		return orig_top_item_var_height(self, sel);
	}
	now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	if (nav_scroll_depth > 0) {
		for (int i = 0; i < NAV_CACHE_SLOTS; i++) {
			if (nav_var_cache[i].valid &&
			    nav_var_cache[i].provider == (void *)self &&
			    now - nav_var_cache[i].ts_ns < NAV_CACHE_TTL_NS) {
				nav_var_hits++;
				if (nav_var_hits == 1) {
					nav_say("topItemHasVariableHeight hit 1");
				} else if (nav_var_hits == 256) {
					nav_say("topItemHasVariableHeight hit 256");
				}
				return nav_var_cache[i].result;
			}
		}
	}
	res = orig_top_item_var_height(self, sel);
	for (int i = 0; i < NAV_CACHE_SLOTS; i++) {
		if (nav_var_cache[i].valid && nav_var_cache[i].provider == (void *)self) {
			nav_var_cache[i].ts_ns = now;
			nav_var_cache[i].result = res;
			return res;
		}
	}
	{
		unsigned slot = nav_var_next++ % NAV_CACHE_SLOTS;

		nav_var_cache[slot].provider = (void *)self;
		nav_var_cache[slot].ts_ns = now;
		nav_var_cache[slot].result = res;
		nav_var_cache[slot].valid = true;
	}
	return res;
}

static nav_heights_t
hook_layout_heights(id self, SEL sel, double width)
{
	uint64_t now;
	nav_heights_t res;

	if (!pthread_main_np()) {
		return orig_layout_heights(self, sel, width);
	}
	now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	if (nav_scroll_depth > 0) {
		for (int i = 0; i < NAV_CACHE_SLOTS; i++) {
			if (nav_heights_cache[i].valid &&
			    nav_heights_cache[i].provider == (void *)self &&
			    nav_heights_cache[i].width == width &&
			    now - nav_heights_cache[i].ts_ns < NAV_CACHE_TTL_NS) {
				nav_heights_hits++;
				if (nav_heights_hits == 1) {
					nav_say("layoutHeightsFittingWidth hit 1");
				} else if (nav_heights_hits == 256) {
					nav_say("layoutHeightsFittingWidth hit 256");
				}
				return nav_heights_cache[i].result;
			}
		}
	}
	res = orig_layout_heights(self, sel, width);
	for (int i = 0; i < NAV_CACHE_SLOTS; i++) {
		if (nav_heights_cache[i].valid &&
		    nav_heights_cache[i].provider == (void *)self &&
		    nav_heights_cache[i].width == width) {
			nav_heights_cache[i].ts_ns = now;
			nav_heights_cache[i].result = res;
			return res;
		}
	}
	{
		unsigned slot = nav_heights_next++ % NAV_CACHE_SLOTS;

		nav_heights_cache[slot].provider = (void *)self;
		nav_heights_cache[slot].width = width;
		nav_heights_cache[slot].ts_ns = now;
		nav_heights_cache[slot].result = res;
		nav_heights_cache[slot].valid = true;
	}
	return res;
}

static void
hook_stack_did_change(id self, SEL sel, id from)
{
	nav_invalidate((void *)self);
	orig_stack_did_change(self, sel, from);
}

static void
hook_change_layout(id self, SEL sel)
{
	nav_invalidate((void *)self);
	orig_change_layout(self, sel);
}

static void
hook_prepare_stack_change(id self, SEL sel)
{
	nav_invalidate((void *)self);
	orig_prepare_stack_change(self, sel);
}

static void
hook_trait_did_change(id self, SEL sel, id prev)
{
	nav_invalidate((void *)self);
	orig_trait_did_change(self, sel, prev);
}

static void
hook_update_search_bar(id self, SEL sel)
{
	nav_invalidate((void *)self);
	orig_update_search_bar(self, sel);
}

static void
nav_hook(void)
{
	Class nav_cls, prov_cls;
	Method m;
	const char *enc;
	int scroll = 0, var = 0, heights = 0, inv = 0;
	char msg[128];

	if (atomic_load(&nav_hooked)) {
		return;
	}
	nav_cls = objc_getClass("UINavigationController");
	prov_cls = objc_getClass("_TtC5UIKit44_UINavigationBarVisualProviderModernIOSSwift");
	if (nav_cls == Nil || prov_cls == Nil) {
		return;
	}
	if (atomic_exchange(&nav_hooked, true)) {
		return;
	}

	m = class_getInstanceMethod(nav_cls, sel_registerName("_observeScrollViewDidScroll:topLayoutType:"));
	if (m != NULL && method_getNumberOfArguments(m) == 4 &&
	    (enc = method_getTypeEncoding(m)) != NULL && enc[0] == 'v') {
		orig_observe_scroll = (void (*)(id, SEL, id, long))method_setImplementation(m, (IMP)hook_observe_scroll);
		atomic_store(&nav_scroll_hooked, true);
		scroll = 1;
	}

	m = class_getInstanceMethod(prov_cls, sel_registerName("topItemHasVariableHeight"));
	if (m != NULL && method_getNumberOfArguments(m) == 2 &&
	    (enc = method_getTypeEncoding(m)) != NULL && (enc[0] == 'B' || enc[0] == 'c')) {
		orig_top_item_var_height = (BOOL (*)(id, SEL))method_setImplementation(m, (IMP)hook_top_item_var_height);
		atomic_store(&nav_var_hooked, true);
		var = 1;
	}

	m = class_getInstanceMethod(prov_cls, sel_registerName("layoutHeightsFittingWidth:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3 &&
	    (enc = method_getTypeEncoding(m)) != NULL && enc[0] == '{') {
		orig_layout_heights = (nav_heights_t (*)(id, SEL, double))method_setImplementation(m, (IMP)hook_layout_heights);
		atomic_store(&nav_heights_hooked, true);
		heights = 1;
	}

	m = class_getInstanceMethod(prov_cls, sel_registerName("stackDidChangeFrom:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_stack_did_change = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_stack_did_change);
		inv++;
	}
	m = class_getInstanceMethod(prov_cls, sel_registerName("changeLayout"));
	if (m != NULL && method_getNumberOfArguments(m) == 2) {
		orig_change_layout = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_change_layout);
		inv++;
	}
	m = class_getInstanceMethod(prov_cls, sel_registerName("prepareForStackChange"));
	if (m != NULL && method_getNumberOfArguments(m) == 2) {
		orig_prepare_stack_change = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_prepare_stack_change);
		inv++;
	}
	m = class_getInstanceMethod(prov_cls, sel_registerName("traitCollectionDidChange:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_trait_did_change = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_trait_did_change);
		inv++;
	}
	m = class_getInstanceMethod(prov_cls, sel_registerName("updateSearchBarForPlacementChangeIfApplicable"));
	if (m != NULL && method_getNumberOfArguments(m) == 2) {
		orig_update_search_bar = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_update_search_bar);
		inv++;
	}
	atomic_store(&nav_inv_hooked, inv);

	snprintf(msg, sizeof(msg), "hooked (scroll=%d var=%d heights=%d inv=%d)", scroll, var, heights, inv);
	nav_say(msg);
}

static void
nav_image_added(__unused const struct mach_header *header)
{
	nav_hook();
}

__attribute__((constructor))
static void
ui_nav_cache_init(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || !nav_boot_arg(args, "ui_nav_cache=1")) {
		return;
	}
	atomic_store(&nav_enabled, true);
	nav_hook();
	if (!atomic_load(&nav_hooked)) {
		objc_addLoadImageFunc(nav_image_added);
	}
}
