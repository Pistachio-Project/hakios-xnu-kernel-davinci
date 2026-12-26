/*
 * libhakios-audioclock.dylib: the audio frameworks' host clock made this phone's, in the processes that run or time audio. A
 * library of its own: libhakios.dylib interposes dyld and syslog calls, which Safari's GPU process has no use for.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int au_out = 2;

static void
au_say(const char *format, ...)
{
	char line[1000];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	if (n > 0) {
		write(au_out, line, (size_t)n);
	}
}

/*
 * Boot-arg audio_clock=0: audiomxd's CoreAudio host clock left as Apple wrote it. Default on in audiomxd, mediaplaybackd and
 * com.apple.WebKit.GPU (etc/inject.conf, root26-darwin.sh AUDIOCLOCK) and the counter is not Apple's 24 MHz.
 *
 * iOS 27's CoreAudio, the HAL that runs in audiomxd, takes mach_absolute_time() for a 24 MHz counter: it turns ticks into
 * nanoseconds as ticks * 125 / 3 and back as ns * 3 / 125, and the I/O clock's ticks per frame is 24000000.0 / rate (544.2176870748299
 * = 24000 / 44.1 when there is no clock). This phone's counter is 19.2 MHz (mach_timebase_info 625/12), so every sleep of the I/O
 * thread is 0.8 of what it should be and the speaker is fed about 87% of its cycles: audio frames filled with silence, a stutter
 * (logs/223150-run.log: 817 cycles of 938 in 5 s at 256 frames). audio_clock.h says which instructions and constants those are
 * (CoreAudio, AudioToolbox, AudioToolboxCore, caulk: the HAL and its I/O loop; libEmbeddedSystemAUs, AVFAudio, AudioSessionServer,
 * AudioSession, AudioDSPGraph, SpatialAudioServices: with these unpatched mediaplaybackd said the audio clock ran at 0.8 of the
 * host's, logs/235636-run.log) and how they are found, by their instructions and not by address: the shared cache is
 * slid at run time, and every site is checked to the last bit before it is written. A site is changed whole or not at all, and
 * nothing is changed unless every image holds exactly the sites that were checked (offline, against the cache) for this build.
 *
 * Writing text. The pages are the shared cache's, read-only and executable, shared by every process. vm_protect(R|W|COPY) on one
 * (inject.c's replace_virtual() does it for virtual tables) gives this process a private copy of it, readable and writable but
 * not executable; the instructions are written, sys_icache_invalidate() makes the processor see them, and vm_protect() puts the page
 * back as it was (r-x: never writable and executable together). The kernel lets it:
 *   - vm_map_protect(VM_PROT_COPY) (osfmk/vm/vm_map.c) refuses to make a mapping writable only when it is "permanent"; the cache's
 *     executable mappings are not (vm_shared_region.c shared_region_make_permanent(): a mapping with execute permission is not),
 *     and it adds VM_PROT_WRITE to the copy's maximum protection, so that r-x can be asked for afterwards;
 *   - its code-signing checks (vm_fault.c vm_fault_cs_check_violation) apply to a map with CS_ENFORCEMENT, which is a signature's
 *     business here: kern_minimac.c's AMFI stand-in sets CS_SIGNED and CS_PLATFORM_BINARY only, audiomxd's code directory has the
 *     flags 0x2 (ad hoc) and the kernel is built without CONFIG_ENFORCE_SIGNED_CODE, so the map is not enforced; the copy is in an
 *     object that is not code signed, so nothing validates it and it is not tainted; and without CS_KILL or CS_HARD a page that
 *     did turn out invalid (cs_invalid_page) would only clear CS_VALID.
 * Between the two vm_protect calls (microseconds, one page at a time) the page cannot be executed. This runs in the constructor,
 * before audiomxd's main() and so before the HAL does anything; no other thread is known to be in CoreAudio then.
 *
 * Lines (to /dev/console when the process may open it, else stderr), "hakios: NAME: audio host clock: ...":
 *       "N/M sites, K/E doubles in 10 images" when written. Every image is looked at first, and nothing at all is written unless
 *       each holds exactly its counts: a count that differs is said on a line of its own, then "not the build this was checked
 *       against, nothing written". A write that fails is said as "IMAGE: P pages, ..." and that site is put back, whole.
 */
#include <libkern/OSCacheControl.h>
#include "audio_clock.h"

#define AC_MAX_EDITS    1024

struct ac_page_state {
	vm_prot_t prot;         /* what the pages of the image get back: its __TEXT's initial protection (r-x) */
};

static int
ac_open_page(void *ctx, uintptr_t page)
{
	const kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);

	(void)ctx;

	/* (never both writable and executable: the page is rw- now and gets state->prot, r-x, back in ac_close_page) */
	if (kr != KERN_SUCCESS) {
		au_say("hakios: %s: audio host clock: vm_protect(%#lx, rw- copy): %d (%s)\n", getprogname(), (unsigned long)page, kr,
		    mach_error_string(kr));
		return -1;
	}
	return 0;
}

static int
ac_close_page(void *ctx, uintptr_t page)
{
	struct ac_page_state *state = ctx;
	kern_return_t kr;

	sys_icache_invalidate((void *)page, vm_page_size);
	kr = vm_protect(mach_task_self(), (vm_address_t)page, vm_page_size, FALSE, state->prot);
	if (kr != KERN_SUCCESS) {
		kr = vm_protect(mach_task_self(), (vm_address_t)page, vm_page_size, FALSE, state->prot);
	}
	if (kr != KERN_SUCCESS) {
		au_say("hakios: %s: audio host clock: vm_protect(%#lx, back to %#x): %d (%s): left readable and writable, "
		    "not executable\n", getprogname(), (unsigned long)page, state->prot, kr, mach_error_string(kr));
		return -1;
	}
	return 0;
}

static void
audio_clock_patch(void)
{
	static const struct {
		const char *path, *label;
		unsigned    sites, doubles;     /* what the build this was written for (iOS 27.2, 24B119) has: audio_clock.h */
	} images[] = {
		{ "/System/Library/Frameworks/CoreAudio.framework/CoreAudio", "CoreAudio", 29, 3 },
		{ "/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", "AudioToolbox", 54, 2 },
		{ "/System/Library/PrivateFrameworks/AudioToolboxCore.framework/AudioToolboxCore", "AudioToolboxCore", 2, 2 },
		{ "/System/Library/PrivateFrameworks/caulk.framework/caulk", "caulk", 0, 1 },
		{ "/System/Library/Frameworks/AudioToolbox.framework/libEmbeddedSystemAUs.dylib", "libEmbeddedSystemAUs", 8, 2 },
		{ "/System/Library/Frameworks/AVFAudio.framework/AVFAudio", "AVFAudio", 14, 2 },
		{ "/System/Library/PrivateFrameworks/AudioSessionServer.framework/AudioSessionServer", "AudioSessionServer", 4, 0 },
		{ "/System/Library/PrivateFrameworks/AudioSession.framework/AudioSession", "AudioSession", 3, 0 },
		{ "/System/Library/PrivateFrameworks/AudioDSPGraph.framework/AudioDSPGraph", "AudioDSPGraph", 2, 1 },
		{ "/System/Library/PrivateFrameworks/SpatialAudioServices.framework/SpatialAudioServices", "SpatialAudioServices", 1, 0 },
	};
	enum { N_IMAGES = sizeof(images) / sizeof(images[0]) };
	static struct ac_edit edits[AC_MAX_EDITS];
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	mach_timebase_info_data_t timebase;
	unsigned sites[N_IMAGES] = { 0 }, doubles[N_IMAGES] = { 0 };
	size_t first[N_IMAGES + 1] = { 0 };     /* the edits of image k are first[k] .. first[k + 1] - 1 */
	unsigned total_doubles = 0, expected_doubles = 0, total_sites = 0, expected_sites = 0;
	int as_expected = 1;
	struct ac_ops ops = { .page_size = 0, .open = ac_open_page, .close = ac_close_page };
	struct ac_page_state state = { VM_PROT_READ | VM_PROT_EXECUTE };
	size_t found = 0;
	uint32_t site = 0;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "audio_clock=0") != NULL) {
		au_say("hakios: %s: audio host clock: audio_clock=0, left as Apple wrote it (24 MHz)\n", getprogname());
		return;
	}
	if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0 || timebase.denom == 0) {
		au_say("hakios: %s: audio host clock: no mach_timebase_info, left alone\n", getprogname());
		return;
	}
	if (timebase.numer == AC_OLD_NUMER && timebase.denom == AC_OLD_DENOM) {
		return;         /* Apple's own counter: nothing is wrong */
	}
	if (timebase.numer != AC_TESTED_NUMER || timebase.denom != AC_TESTED_DENOM) {
		au_say("hakios: %s: audio host clock: timebase %u/%u is not the one this was looked at with (%u/%u), left alone\n", getprogname(),
		    timebase.numer, timebase.denom, AC_TESTED_NUMER, AC_TESTED_DENOM);
		return;
	}
	ops.page_size = vm_page_size;

	/*
	 * First every image is looked at, and nothing is written unless all of them hold exactly the sites of the build
	 * this was checked against: half a clock is worse than none (a 125 made 625 in one place and a 3 left in another
	 * that compares with it: CADeprecated::Task::Run against Task::WakeUpAt would wait until uptime * 1.25).
	 */
	for (unsigned k = 0; k < N_IMAGES; k++) {
		const void *header = NULL;
		struct ac_section sections[32];
		struct ac_counts counts;
		size_t n_sections, at = found;
		uint32_t text_prot;

		first[k] = found;
		first[k + 1] = found;
		expected_doubles += images[k].doubles;
		/* (all are in the shared cache: one loaded only later would come in with Apple's clock) */
		if (dlopen(images[k].path, RTLD_NOW) != NULL) {
			for (uint32_t i = 0, n = _dyld_image_count(); i < n && header == NULL; i++) {
				const char *name = _dyld_get_image_name(i);

				if (name != NULL && strcmp(name, images[k].path) == 0) {
					header = _dyld_get_image_header(i);
				}
			}
		}
		if (header == NULL) {
			au_say("hakios: %s: audio host clock: %s: not in this process\n", getprogname(), images[k].label);
			as_expected = 0;
			continue;
		}
		memset(&counts, 0, sizeof(counts));
		text_prot = 0;
		n_sections = ac_sections(header, sections, sizeof(sections) / sizeof(sections[0]), &text_prot);
		if (n_sections == 0 || text_prot != (VM_PROT_READ | VM_PROT_EXECUTE)) {
			/* (what it gets back is __TEXT's protection, and it is never to be writable and executable) */
			au_say("hakios: %s: audio host clock: %s: __TEXT is %#x with %zu sections, not r-x: left alone\n", getprogname(),
			    images[k].label, text_prot, n_sections);
			as_expected = 0;
			continue;
		}
		for (size_t i = 0; i < n_sections; i++) {
			if (sections[i].code) {
				found += ac_scan_code((const uint32_t *)sections[i].p, sections[i].n / 4, sections[i].addr, timebase.numer,
				    timebase.denom, edits + found, AC_MAX_EDITS - found, &site, &counts);
			} else {
				found += ac_scan_doubles(sections[i].p, sections[i].n, sections[i].addr, timebase.numer, timebase.denom,
				    edits + found, AC_MAX_EDITS - found, &site, &counts);
			}
		}
		first[k + 1] = found;
		if (counts.ticks_to_ns + counts.ns_to_ticks != images[k].sites || counts.left_alone != 0 ||
		    counts.doubles[0] + counts.doubles[1] + counts.doubles[2] != images[k].doubles || found == AC_MAX_EDITS) {
			au_say("hakios: %s: audio host clock: %s: found %u ticks->ns sites (%u divides) and %u ns->ticks, %u left alone "
			    "(other use of the register), doubles %u/%u/%u (24e6, 1/24e6, per frame), %zu edits; expected %u sites and %u doubles\n", getprogname(),
			    images[k].label, counts.ticks_to_ns, counts.divides, counts.ns_to_ticks, counts.left_alone, counts.doubles[0],
			    counts.doubles[1], counts.doubles[2], found - at, images[k].sites, images[k].doubles);
			as_expected = 0;
		}
	}
	if (!as_expected) {
		au_say("hakios: %s: audio host clock: not the build this was checked against, nothing written (24 MHz left)\n", getprogname());
		return;
	}

	for (unsigned k = 0; k < N_IMAGES; k++) {
		struct ac_result result;
		struct ac_edit *e = edits + first[k];
		const size_t n = first[k + 1] - first[k];

		memset(&result, 0, sizeof(result));
		ac_apply(&ops, &state, e, n, &result);
		for (size_t i = 0; i < n; i++) {
			/* a site counts when every edit of it is written: the first of a site is its anchor, so count anchors and check the rest */
			if (e[i].kind == AC_DOUBLE) {
				doubles[k] += e[i].done == 1;
			} else if (i == 0 || e[i - 1].site != e[i].site) {
				int whole = 1;

				for (size_t j = i; j < n; j++) {
					whole &= e[j].site != e[i].site || e[j].done == 1;
				}
				sites[k] += whole;
			}
		}
		total_doubles += doubles[k];
		if (sites[k] != images[k].sites || doubles[k] != images[k].doubles || result.mismatched != 0 || result.open_failed != 0 ||
		    result.close_failed != 0 || result.rolled_back != 0) {
			au_say("hakios: %s: audio host clock: %s: %u pages, %u sites not as expected, %u pages not opened, %u not put "
			    "back, %u sites put back\n", getprogname(), images[k].label, result.pages, result.mismatched, result.open_failed,
			    result.close_failed, result.rolled_back);
		}
	}
	for (unsigned k = 0; k < N_IMAGES; k++) {
		total_sites += sites[k];
		expected_sites += images[k].sites;
	}
	au_say("hakios: %s: audio host clock: %u/%u sites, %u/%u doubles in %u images (timebase %u/%u, host clock %.0f Hz)\n", getprogname(),
	    total_sites, expected_sites, total_doubles, expected_doubles, (unsigned)N_IMAGES, timebase.numer, timebase.denom,
	    1e9 * (double)timebase.denom / (double)timebase.numer);
}

__attribute__((constructor))
static void
audio_clock_init(void)
{
	const int console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);

	if (console >= 0) {
		au_out = console;
	}
	audio_clock_patch();
}
