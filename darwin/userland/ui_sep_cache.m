/*
 * Separator-configuration cache for UIKit/SwiftUI lists (all apps; linked into
 * libhakios-statusbar.dylib, which etc/inject.conf gives every application).
 *
 * Boot-arg ui_sep_cache=0 turns it off; default on.
 * Wraps the block passed to
 * -[_UICollectionViewListLayoutSectionConfiguration _setItemSeparatorHandler:]
 * and -[UICollectionLayoutListConfiguration setItemSeparatorHandler:] so repeated
 * layout-attribute checks for unchanged list items reuse the returned
 * UIListSeparatorConfiguration instead of walking SwiftUI's ShadowSectionCollection.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern uint64_t hakios_ui_cv_global_gen(void);

#define SEP_CACHE_SLOTS 256

typedef id (^sep_handler_t)(id indexPath, id sepConfig);

typedef struct {
	uint64_t handler_id;
	uint64_t gen;
	int64_t section;
	int64_t item;
	CFTypeRef in_cfg;
	CFTypeRef out_cfg;
	bool valid;
} sep_cache_entry_t;

static atomic_bool sep_cache_hooked;
static char kSepWrappedKey;
static uint64_t next_handler_id = 1;

static void (*orig_set_sec_handler)(id, SEL, id);
static void (*orig_set_pub_handler)(id, SEL, id);

static SEL sel_section;
static SEL sel_item;
static SEL sel_is_equal;
static SEL sel_copy;

static sep_cache_entry_t sep_cache[SEP_CACHE_SLOTS];
static unsigned sep_next_slot;

static unsigned sep_hits;
static unsigned sep_misses;

static void
sep_say(const char *msg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, "hakios: ui_sep_cache %s[%d]: %s\n", getprogname(), getpid(), msg);
		close(fd);
	}
}

static bool
sep_boot_arg(const char *args, const char *needle)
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

static id
wrap_sep_handler(id handler)
{
	sep_handler_t orig;
	uint64_t hid;
	sep_handler_t wrapper;

	if (handler == nil) {
		return nil;
	}
	if (objc_getAssociatedObject(handler, &kSepWrappedKey) != nil) {
		return handler;
	}

	orig = [((sep_handler_t)handler) copy];
	if (orig == nil) {
		return handler;
	}
	hid = next_handler_id++;

	wrapper = ^id(id indexPath, id sepConfig) {
		Class ipc, cc;
		int64_t sec, item;
		uint64_t gen;
		id res;

		if (!pthread_main_np() || indexPath == nil || sepConfig == nil) {
			return orig(indexPath, sepConfig);
		}
		ipc = object_getClass(indexPath);
		cc = object_getClass(sepConfig);
		if (!class_respondsToSelector(ipc, sel_section) ||
		    !class_respondsToSelector(ipc, sel_item) ||
		    !class_respondsToSelector(cc, sel_is_equal) ||
		    !class_respondsToSelector(cc, sel_copy)) {
			return orig(indexPath, sepConfig);
		}

		sec = ((long (*)(id, SEL))objc_msgSend)(indexPath, sel_section);
		item = ((long (*)(id, SEL))objc_msgSend)(indexPath, sel_item);
		gen = hakios_ui_cv_global_gen();

		for (int i = 0; i < SEP_CACHE_SLOTS; i++) {
			if (sep_cache[i].valid &&
			    sep_cache[i].handler_id == hid &&
			    sep_cache[i].gen == gen &&
			    sep_cache[i].section == sec &&
			    sep_cache[i].item == item &&
			    ((BOOL (*)(id, SEL, id))objc_msgSend)((__bridge id)sep_cache[i].in_cfg, sel_is_equal, sepConfig)) {
				sep_hits++;
				if (sep_hits == 1 || sep_hits == 64 || sep_hits == 256 ||
				    sep_hits == 512 || sep_hits == 1024 || sep_hits == 2048) {
					char msg[96];

					snprintf(msg, sizeof(msg), "hit %u (misses %u)", sep_hits, sep_misses);
					sep_say(msg);
				}
				return (__bridge id)sep_cache[i].out_cfg;
			}
		}

		res = orig(indexPath, sepConfig);
		sep_misses++;
		if (res != nil && class_respondsToSelector(object_getClass(res), sel_copy)) {
			/* copy returns a +1 retained object; CFTypeRef avoids ARC double-retain/leak */
			CFTypeRef in_copy = ((CFTypeRef (*)(id, SEL))objc_msgSend)(sepConfig, sel_copy);
			CFTypeRef out_copy = ((CFTypeRef (*)(id, SEL))objc_msgSend)(res, sel_copy);

			if (in_copy != NULL && out_copy != NULL) {
				unsigned slot = sep_next_slot++ % SEP_CACHE_SLOTS;

				if (sep_cache[slot].valid) {
					if (sep_cache[slot].in_cfg != NULL) {
						CFRelease(sep_cache[slot].in_cfg);
					}
					if (sep_cache[slot].out_cfg != NULL) {
						CFRelease(sep_cache[slot].out_cfg);
					}
				}
				sep_cache[slot].handler_id = hid;
				sep_cache[slot].gen = gen;
				sep_cache[slot].section = sec;
				sep_cache[slot].item = item;
				sep_cache[slot].in_cfg = in_copy;
				sep_cache[slot].out_cfg = out_copy;
				sep_cache[slot].valid = true;
			} else {
				if (in_copy != NULL) {
					CFRelease(in_copy);
				}
				if (out_copy != NULL) {
					CFRelease(out_copy);
				}
			}
		}
		return res;
	};

	id heap_wrapper = [wrapper copy];
	if (heap_wrapper != nil) {
		objc_setAssociatedObject(heap_wrapper, &kSepWrappedKey, (__bridge id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
		return heap_wrapper;
	}
	return handler;
}

static void
hook_set_sec_handler(id self, SEL sel, id handler)
{
	orig_set_sec_handler(self, sel, wrap_sep_handler(handler));
}

static void
hook_set_pub_handler(id self, SEL sel, id handler)
{
	orig_set_pub_handler(self, sel, wrap_sep_handler(handler));
}

static void
sep_cache_hook(void)
{
	Class sec_cls, pub_cls;
	Method m;
	int sec = 0, pub = 0;
	char msg[96];

	if (atomic_load(&sep_cache_hooked)) {
		return;
	}
	sec_cls = objc_getClass("_UICollectionViewListLayoutSectionConfiguration");
	pub_cls = objc_getClass("UICollectionLayoutListConfiguration");
	if (sec_cls == Nil && pub_cls == Nil) {
		return;
	}
	if (atomic_exchange(&sep_cache_hooked, true)) {
		return;
	}

	sel_section = sel_registerName("section");
	sel_item = sel_registerName("item");
	sel_is_equal = sel_registerName("isEqual:");
	sel_copy = sel_registerName("copy");

	if (sec_cls != Nil) {
		m = class_getInstanceMethod(sec_cls, sel_registerName("_setItemSeparatorHandler:"));
		if (m != NULL && method_getNumberOfArguments(m) == 3) {
			orig_set_sec_handler = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_set_sec_handler);
			sec = 1;
		}
	}
	if (pub_cls != Nil) {
		m = class_getInstanceMethod(pub_cls, sel_registerName("setItemSeparatorHandler:"));
		if (m != NULL && method_getNumberOfArguments(m) == 3) {
			orig_set_pub_handler = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_set_pub_handler);
			pub = 1;
		}
	}

	snprintf(msg, sizeof(msg), "hooked (sec=%d pub=%d)", sec, pub);
	sep_say(msg);
}

static void
sep_cache_image_added(__unused const struct mach_header *header)
{
	sep_cache_hook();
}

__attribute__((constructor))
static void
ui_sep_cache_init(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && sep_boot_arg(args, "ui_sep_cache=0")) {
		return;
	}
	sep_cache_hook();
	if (!atomic_load(&sep_cache_hooked)) {
		objc_addLoadImageFunc(sep_cache_image_added);
	}
}
