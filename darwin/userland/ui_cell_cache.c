/*
 * Row-height cache for UIKit/SwiftUI lists (all apps; linked into
 * libhakios-statusbar.dylib, which etc/inject.conf gives every application).
 *
 * Boot-arg ui_cell_cache=0 turns it off; default on.
 * Caches the height returned by
 * -[UICollectionViewListCell _preferredLayoutAttributesFittingAttributes:isAnimatingExistingView:]
 * keyed by (collectionView, generation, section, item, width_tenths) on the
 * main thread. Any data/layout/trait change on the UICollectionView bumps its
 * generation so only changed lists are recomputed.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <fcntl.h>
#include <math.h>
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

#define CELL_CACHE_SLOTS 256
#define CV_GEN_SLOTS 32

typedef struct {
	void *cv;
	uint64_t gen;
} cv_gen_entry_t;

typedef struct {
	void *cv;
	uint64_t gen;
	int64_t section;
	int64_t item;
	int width_tenths;
	CGFloat height;
	bool valid;
} cell_cache_entry_t;

static atomic_bool cell_cache_hooked;
static Class cv_cls;
static id (*orig_pref_attrs)(id, SEL, id, BOOL);
static void (*orig_reload_data)(id, SEL);
static void (*orig_reload_sections)(id, SEL, id);
static void (*orig_reload_items)(id, SEL, id);
static void (*orig_insert_items)(id, SEL, id);
static void (*orig_delete_items)(id, SEL, id);
static void (*orig_perform_batch)(id, SEL, id, id);
static void (*orig_trait_did_change)(id, SEL, id);

static SEL sel_superview;
static SEL sel_index_path;
static SEL sel_frame;
static SEL sel_set_frame;
static SEL sel_section;
static SEL sel_item;

static cv_gen_entry_t cv_gens[CV_GEN_SLOTS];
static unsigned cv_gen_next;
static uint64_t global_gen = 1;

uint64_t
hakios_ui_cv_global_gen(void)
{
	return global_gen;
}

static cell_cache_entry_t cell_cache[CELL_CACHE_SLOTS];
static unsigned cell_next_slot;

static unsigned cell_hits;
static unsigned cell_misses;

static void
cell_say(const char *msg)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, "hakios: ui_cell_cache %s[%d]: %s\n", getprogname(), getpid(), msg);
		close(fd);
	}
}

static bool
cell_boot_arg(const char *args, const char *needle)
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

static int
to_tenths(CGFloat v)
{
	if (!isfinite((double)v)) {
		return -1;
	}
	return (int)llround((double)v * 10.0);
}

static uint64_t
cv_cur_gen(void *cv)
{
	for (int i = 0; i < CV_GEN_SLOTS; i++) {
		if (cv_gens[i].cv == cv) {
			return cv_gens[i].gen;
		}
	}
	return 0;
}

static void
cv_bump_gen(void *cv)
{
	uint64_t g;

	if (!pthread_main_np() || cv == NULL) {
		return;
	}
	g = ++global_gen;
	for (int i = 0; i < CV_GEN_SLOTS; i++) {
		if (cv_gens[i].cv == cv) {
			cv_gens[i].gen = g;
			return;
		}
	}
	{
		unsigned slot = cv_gen_next++ % CV_GEN_SLOTS;

		cv_gens[slot].cv = cv;
		cv_gens[slot].gen = g;
	}
}

static void *
find_enclosing_cv(id cell)
{
	id cur = cell;

	for (int hop = 0; hop < 3; hop++) {
		if (cur == nil || !class_respondsToSelector(object_getClass(cur), sel_superview)) {
			return NULL;
		}
		cur = ((id (*)(id, SEL))objc_msgSend)(cur, sel_superview);
		if (cur == nil) {
			return NULL;
		}
		for (Class c = object_getClass(cur); c != Nil; c = class_getSuperclass(c)) {
			if (c == cv_cls) {
				return (void *)cur;
			}
		}
	}
	return NULL;
}

static void
hook_reload_data(id self, SEL sel)
{
	cv_bump_gen((void *)self);
	orig_reload_data(self, sel);
}

static void
hook_reload_sections(id self, SEL sel, id sections)
{
	cv_bump_gen((void *)self);
	orig_reload_sections(self, sel, sections);
}

static void
hook_reload_items(id self, SEL sel, id paths)
{
	cv_bump_gen((void *)self);
	orig_reload_items(self, sel, paths);
}

static void
hook_insert_items(id self, SEL sel, id paths)
{
	cv_bump_gen((void *)self);
	orig_insert_items(self, sel, paths);
}

static void
hook_delete_items(id self, SEL sel, id paths)
{
	cv_bump_gen((void *)self);
	orig_delete_items(self, sel, paths);
}

static void
hook_perform_batch(id self, SEL sel, id updates, id completion)
{
	cv_bump_gen((void *)self);
	orig_perform_batch(self, sel, updates, completion);
	cv_bump_gen((void *)self);
}

static void
hook_trait_did_change(id self, SEL sel, id prev)
{
	cv_bump_gen((void *)self);
	orig_trait_did_change(self, sel, prev);
}

static id
hook_pref_attrs(id self, SEL sel, id attrs, BOOL animating)
{
	void *cv;
	uint64_t gen;
	int64_t sec, item;
	int w_t;
	CGRect f;
	id ip, res;
	Class ac, ipc;

	if (!pthread_main_np() || animating || attrs == nil) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}
	cv = find_enclosing_cv(self);
	if (cv == NULL) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}
	ac = object_getClass(attrs);
	if (!class_respondsToSelector(ac, sel_index_path) ||
	    !class_respondsToSelector(ac, sel_frame) ||
	    !class_respondsToSelector(ac, sel_set_frame)) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}
	ip = ((id (*)(id, SEL))objc_msgSend)(attrs, sel_index_path);
	if (ip == nil) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}
	ipc = object_getClass(ip);
	if (!class_respondsToSelector(ipc, sel_section) ||
	    !class_respondsToSelector(ipc, sel_item)) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}
	sec = ((long (*)(id, SEL))objc_msgSend)(ip, sel_section);
	item = ((long (*)(id, SEL))objc_msgSend)(ip, sel_item);
	f = ((CGRect (*)(id, SEL))objc_msgSend)(attrs, sel_frame);
	w_t = to_tenths(f.size.width);
	if (w_t <= 0) {
		return orig_pref_attrs(self, sel, attrs, animating);
	}

	gen = cv_cur_gen(cv);
	for (int i = 0; i < CELL_CACHE_SLOTS; i++) {
		if (cell_cache[i].valid &&
		    cell_cache[i].cv == cv &&
		    cell_cache[i].gen == gen &&
		    cell_cache[i].section == sec &&
		    cell_cache[i].item == item &&
		    cell_cache[i].width_tenths == w_t) {
			f.size.height = cell_cache[i].height;
			((void (*)(id, SEL, CGRect))objc_msgSend)(attrs, sel_set_frame, f);
			cell_hits++;
			if (cell_hits == 1 || cell_hits == 64 || cell_hits == 256 || cell_hits == 512) {
				char msg[96];

				snprintf(msg, sizeof(msg), "hit %u (misses %u)", cell_hits, cell_misses);
				cell_say(msg);
			}
			return attrs;
		}
	}

	res = orig_pref_attrs(self, sel, attrs, animating);
	cell_misses++;
	if (res != nil && class_respondsToSelector(object_getClass(res), sel_frame)) {
		CGRect rf = ((CGRect (*)(id, SEL))objc_msgSend)(res, sel_frame);

		if (isfinite((double)rf.size.height) && rf.size.height > 0.0) {
			unsigned slot = cell_next_slot++ % CELL_CACHE_SLOTS;

			cell_cache[slot].cv = cv;
			cell_cache[slot].gen = gen;
			cell_cache[slot].section = sec;
			cell_cache[slot].item = item;
			cell_cache[slot].width_tenths = w_t;
			cell_cache[slot].height = rf.size.height;
			cell_cache[slot].valid = true;
		}
	}
	return res;
}

static void
cell_cache_hook(void)
{
	Class cell_cls;
	Method m;
	const char *enc;
	int cell = 0, inv = 0;
	char msg[96];

	if (atomic_load(&cell_cache_hooked)) {
		return;
	}
	cell_cls = objc_getClass("UICollectionViewListCell");
	cv_cls = objc_getClass("UICollectionView");
	if (cell_cls == Nil || cv_cls == Nil) {
		return;
	}
	if (atomic_exchange(&cell_cache_hooked, true)) {
		return;
	}

	sel_superview = sel_registerName("superview");
	sel_index_path = sel_registerName("indexPath");
	sel_frame = sel_registerName("frame");
	sel_set_frame = sel_registerName("setFrame:");
	sel_section = sel_registerName("section");
	sel_item = sel_registerName("item");

	m = class_getInstanceMethod(cell_cls, sel_registerName("_preferredLayoutAttributesFittingAttributes:isAnimatingExistingView:"));
	if (m != NULL && method_getNumberOfArguments(m) == 4 &&
	    (enc = method_getTypeEncoding(m)) != NULL && enc[0] == '@') {
		orig_pref_attrs = (id (*)(id, SEL, id, BOOL))method_setImplementation(m, (IMP)hook_pref_attrs);
		cell = 1;
	}

	m = class_getInstanceMethod(cv_cls, sel_registerName("reloadData"));
	if (m != NULL && method_getNumberOfArguments(m) == 2) {
		orig_reload_data = (void (*)(id, SEL))method_setImplementation(m, (IMP)hook_reload_data);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("reloadSections:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_reload_sections = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_reload_sections);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("reloadItemsAtIndexPaths:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_reload_items = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_reload_items);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("insertItemsAtIndexPaths:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_insert_items = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_insert_items);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("deleteItemsAtIndexPaths:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_delete_items = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_delete_items);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("performBatchUpdates:completion:"));
	if (m != NULL && method_getNumberOfArguments(m) == 4) {
		orig_perform_batch = (void (*)(id, SEL, id, id))method_setImplementation(m, (IMP)hook_perform_batch);
		inv++;
	}
	m = class_getInstanceMethod(cv_cls, sel_registerName("traitCollectionDidChange:"));
	if (m != NULL && method_getNumberOfArguments(m) == 3) {
		orig_trait_did_change = (void (*)(id, SEL, id))method_setImplementation(m, (IMP)hook_trait_did_change);
		inv++;
	}

	snprintf(msg, sizeof(msg), "hooked (cell=%d inv=%d)", cell, inv);
	cell_say(msg);
}

static void
cell_cache_image_added(__unused const struct mach_header *header)
{
	cell_cache_hook();
}

__attribute__((constructor))
static void
ui_cell_cache_init(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && cell_boot_arg(args, "ui_cell_cache=0")) {
		return;
	}
	cell_cache_hook();
	if (!atomic_load(&cell_cache_hooked)) {
		objc_addLoadImageFunc(cell_cache_image_added);
	}
}
