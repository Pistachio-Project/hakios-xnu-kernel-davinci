/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"
#include "fb_video.h"
#include "fb_ubwc.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" uint64_t hakios_touch_first_take(void);      /* board/input.c: the first finger sample since the last call (0: none) */
extern "C" uint32_t hakios_touch_fingers(uint64_t * last);      /* board/input.c: the fingers down (a bit each), and when one last sent a sample */
extern "C" void hakios_cpufreq_hint(void);      /* board/cpufreq.c: a frame shown (gov_thermal=1; else nothing) */
extern "C" uint32_t hakios_mtstate_on;                 /* osfmk/kern/hakios_amp.c: boot-arg mtstate= */
extern "C" void hakios_mtstate_frame(uint64_t prev, uint64_t now);      /* (the main threads' state in each slow frame) */
/* hakios: once user space owns the console the kernel's IOLog reaches no log we can read: say it in the loader's */
#define IOLog(...) hakios_tl(__VA_ARGS__)


/* IOConnectCallMethod selectors of the framebuffer user client (Darwin 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP26_SIZE             0x588                   /* Darwin 26's request ... */
#define SWAP26_SHIFT            0x48                    /* ... with these fields that much further on */
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          16                      /* iOS 27's backboardd registers a port for type 9: with 8 that was refused (kIOReturnBadArgument) */
static uint32_t gNotifyPorts[kFBNotifyTypes];           /* notification ports taken, by type */
static uint32_t gNotifyRefused;                         /* notification ports / callbacks refused for a type out of range */
#define kFBRefreshHz            60                      /* matches the 60 Hz hardware scanout left by DisplayDxe; overridable via fb_hz */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define FRAME_TOUCH_MS          500                     /* a pause that began while a finger was down or this soon after one touched: the user saw it */
#define FRAME_FREEZE            250                     /* ... and the response (from the touch that ended the pause to the frame) from so many on a line of its own ("freeze:") */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_NEW_MS             33                      /* ... and one not yet given to the GPU at all is waited for this long (show()) */
#define SHOWN_SLOTS             8                       /* the surfaces whose last shown submission is kept (fShown) */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of an iPhone (the loader's
 * identity.h, from the IPSW's device tree), and Darwin knows what screen that phone has: with any other
 * size MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's -- the loader puts its pixels in /chosen/display-size and its
 * scale in /chosen/display-scale -- and a swap scales the picture to the panel that is really there
 * (in QEMU the loader makes the panel exactly this size and nothing is scaled). Without the loader's
 * word it is the iPhone X's. Boot-args fbwidth= and fbheight= change the size reported (0: the panel's).
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458             /* the iPhone X's: other widths are given in proportion */
#define kFBNotGiven             0xffffffffu

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBNotGiven);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBNotGiven);
/*
 * Boot-arg fbscale=N: the same points drawn at N pixels a point instead of the iPhone's own scale (fbscale=2 on
 * an iPhone X's 375 x 812 points). Everything that is drawn is drawn by the processor, and this is that many
 * fewer pixels to draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("bench recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);   /* (default on since 2026-12-11: 56.2 vs 56.1 fps, 1% low within noise, frames by hand smoother; fb_beat=0 at once) */
/*
 * Boot-arg fb_double=1: the frame is scaled into a copy in ordinary memory first and copied to the
 * panel's memory afterwards. Without a tearing-effect signal or a page flip that hides no tear, and on
 * the phone (30 October, rc.jobs.latency-bench, tools/smoothness.py) it cost the window server: the
 * presenter took 5.4 ms a frame instead of 3.1 (median) and twice as many of the window server's own
 * frames took over 16.7 ms, the copy's memory traffic beside the GPU's. Off by default.
 */
static TUNABLE(uint32_t, gDoubleBuffer, "fb_double", 0);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 4);
/*
 * Boot-arg fb_yuv=1: a swap layer of two planes ('420f', '420v': a video's frames, the camera's preview) is drawn as
 * well, under the others, and the four-byte layers drawn after it in that swap are laid over it by their alpha
 * (premultiplied, as CoreAnimation renders them). iOS hands a video to the display as a layer of its own and leaves a
 * transparent hole for it in the layer of everything else; without, the hole is a black one (Camera.app's preview).
 * On by default (fb_yuv=0: such a layer is left out, as before); a swap without one is drawn as before either way.
 */
static TUNABLE(uint32_t, gYUV, "fb_yuv", 1);
/*
 * Boot-arg fb_small=0: the drawers anywhere, as before. By default, on a phone with slower cores
 * (three Cortex-A55 beside four A78 on a Snapdragon 780G), the presenter and its helpers are bound to those, one
 * each, and there are no more of them than there are such cores. Kernel threads run above every
 * thread of the user interface: drawing a frame on four of the fast cores at once took them from
 * SpringBoard, the window server and the application for 5 to 9 ms of every frame, and during a
 * launch interrupted by the home gesture all seven cores were busy (the phone, 30 October). The
 * scaling streams through memory and keeps up on the small cores.
 */
static TUNABLE(uint32_t, gSmallCores, "fb_small", 1);
extern "C" unsigned hakios_slow_cores(void);           /* osfmk/arm64/psci_smp.c */
extern "C" int hakios_bind_slow_core(unsigned n);

static void
bindDrawer(unsigned index, const char * who)
{
	int cpu;

	if (!gSmallCores || hakios_slow_cores() < 2) {
		return;
	}
	cpu = hakios_bind_slow_core(index);
	if (cpu >= 0) {
		IOLog("MiniIOMobileFramebuffer: %s on cpu %d, a slower core\n", who, cpu);
	} else {
		IOLog("MiniIOMobileFramebuffer: %s anywhere: no slower core up for it\n", who);
	}
}
#define SWAP_QUEUE              3                       /* frames that may wait for the panel at most (fb_queue: 2 by default, 3 to try) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
/*
 * Boot-arg fb_swapwait=1 (default 0; 2: see swapsBefore): SwapWait(id) is answered as the real IOMobileFramebuffer does: it returns when swap id is done (its
 * flip has latched, or it was given up), not at once. CoreAnimation's IOMFBDisplay::can_update_ calls it (swap_wait_timeout, polling every
 * 100 us) for the frames it has in flight before it lets the next update draw, so the window server stays off a surface the panel still
 * fetches. (The type-7 RelbufInfo notification is only frame timing for it: wait_for_relbuf_info.) Waits 20 ms at most, then says done.
 */
/* boot-arg flip_settle (default 1; BoardGPU.cpp reads the same one): the waits of a swap and of a submission that race a frame in flight
 * poll in 200 us steps rather than IOSleep(1)'s whole millisecond, which on this kernel's 1 kHz tick is 1 to 2 ms each time: a
 * surface the GPU names a little late (show(), the stale-surface wait below) is seen at the next 200 us, not the next tick, and the swap
 * goes on that much sooner. flip_settle=0: exactly the old waits, so one kernel can be measured both ways. (Upstream's
 * pollFlipSettle, which settles a pending flip from the submit path, has no equivalent here: this driver holds shownReading only
 * while it draws, and the scan-out flip settles through hakios_display_scanout_settle.) */
static TUNABLE(uint32_t, gFlipSettle, "flip_settle", 1);
/* boot-arg fb_evwait (default 1): the stale-surface wait of show() (flip_settle's 200 us poll) sleeps on an event that the GPU submit path
 * (BoardGPU.cpp, where a surface gets its new `drawn`) wakes, with SWAP_NEW_MS as the only timer: the presenter runs when the surface is
 * named, not every 200 us. That wait is rare: 0 stale swaps in every 5 s line of runs 133349/150152/155412/161112, so the presenter's
 * ~1 kHz of wakes there were not this but gpuWait()'s 200 us backstop (BoardGPU.cpp, gpu_backstop_us). fb_evwait=0: the polls as before. */
static TUNABLE(uint32_t, gFbEvWait, "fb_evwait", 1);
extern "C" { int hakios_surface_drawn_event; }
/* The event BoardGPU's submit-side waits (gpu_scanout_ev) sleep on: woken where what they wait for changes -- the display lets a surface go
 * (scanoutLetGo / scanoutRelease, on the TE latch or the 10 ms timer), takes a new one (show), or finishes copying one (shownReading back to 0). */
extern "C" { int hakios_scanout_event; int hakios_scanout_waiters; uint64_t hakios_scanout_changed_at; }
/* SCANOUT_WAKE() is called where the state a waiter waits for has just changed (never as a precaution: each wake makes every waiter take
 * gGPULock and look again). hakios_scanout_changed_at: when that was, so that BoardGPU.cpp's waiters measure from the change and not from
 * some later wake. hakios_scanout_waiters: how many are asleep or about to be (they count themselves in before the look that decides to
 * sleep; the fence pairs with that, so a waiter that does not see the change is seen here): no waiter, no thread_wakeup(). */
#define SCANOUT_WAKE() do { \
	hakios_scanout_changed_at = mach_absolute_time(); \
	__atomic_thread_fence(__ATOMIC_SEQ_CST); \
	if (__atomic_load_n(&hakios_scanout_waiters, __ATOMIC_RELAXED) != 0) { \
	        thread_wakeup((event_t) &hakios_scanout_event); \
	} \
} while (0)
static TUNABLE(uint32_t, gSwapWait, "fb_swapwait", 0);
#define SWAPWAIT_MS     20
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: bsd/dev/board/input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

/*
 * The panel's own refresh (boot-arg fb_scan, on by default; bsd/dev/board/adreno.c says where it is
 * read from). A command-mode panel: at each of its refreshes the display controller
 * reads this framebuffer out to it, top to bottom, in about half a refresh, and leaves it alone the
 * rest. Redwood's is a video one, read out all the time but its blanking (8.23 of 8.34 ms): a band then
 * has a refresh's time between its two readouts, the next band a line later. Without this its frames
 * were written whenever they came, and with frames coming faster than 60 a second the panel showed
 * bands of the frame before. Two things follow from knowing when:
 *   - the refresh told to the window server (the "vsync" of the user client below) is the panel's,
 *     not a timer of ours that drifts against it: a frame now and then shown twice and the next not
 *     at all is what such a drift looks like;
 *   - every band of rows of a frame is written only between the readout of it before (already
 *     read, the band may change) and the next (it must be done by then), all bands for the same
 *     next readout, the frame's target: that readout shows all of the new frame, none of it torn.
 * The model: a readout began at `start` (the counter said `frame`), they come every `period`, and a
 * line takes `line_ticks` to read out. It is kept up to date from the counters (scanObserve()).
 */
extern "C" bool hakios_display_scan_start(void);
extern "C" bool hakios_display_scan(uint32_t * frame, uint32_t * line);
extern "C" bool hakios_display_scan_video(void);
static TUNABLE(uint32_t, gScan, "fb_scan", 1);
/* fb_scan_lead=US: the first lead from a frame's start to its target, 1000 to 8000 microseconds (default 2000) */
static TUNABLE(uint32_t, gScanLeadUs, "fb_scan_lead", 2000);

/*
 * Boot-arg fb_scanout=1 or 2 (default 2 since 12-16; fb_cpu_copy=1 copies): the display block fetches the window server's surface itself instead of this driver
 * copying it to the panel's memory (the 828 x 1792 surfaces are made of memory in one piece below 4 GB, MiniIOSurface.cpp; the pipe
 * that the firmware has pointed at the loader's framebuffer is pointed at the surface and flushed, board/adreno.c). 1: as it
 * is, at the panel's top left (shows whether the fetch works; no scaler); 2: scaled to the panel by the pipe's scaler. A frame
 * that does not qualify (another layer, a rectangle that is not the whole, a surface of other memory or one that the display's
 * SMMU context does not map to itself, the panel's light made here, a backbuffer) is copied as ever, the firmware's picture put back
 * first; if the display takes no flush, scan-out is off for the rest of the run. The surface on the pipe is held until the next is.
 */
extern "C" bool hakios_display_scanout_open(uint32_t mode, uint32_t panel_w, uint32_t panel_h, uint32_t row_bytes);
extern "C" bool hakios_display_scanout_reaches(uint64_t phys, uint64_t length);
extern "C" bool hakios_display_scanout_show(uint32_t phys, uint32_t stride, uint32_t width, uint32_t height, bool wait,
    const uint32_t * ubwc, unsigned nubwc);
extern "C" void hakios_display_scanout_firmware(uint32_t * format, uint32_t * opmode);
extern "C" bool hakios_display_scanout_latched(void);
extern "C" bool hakios_display_scanout_settle(void);
extern "C" void hakios_display_scanout_restore(void);
extern "C" bool hakios_display_video_open(void);
extern "C" bool hakios_display_video_stage(const struct fb_video_plan * p);
extern "C" uint32_t hakios_display_video_mdp_hz(void);
/*
 * Boot-arg fb_cpu_copy=1 (default 0): every frame is copied to the panel's memory by the CPU, as before scan-out was the default.
 * fb_scanout now defaults to 2 (ring 2: zero copy, released on the TE interrupt); a frame that does not qualify, or a board without
 * the display pipe, is copied as ever. fb_scanout=0 does the same as fb_cpu_copy=1. Status: default (scan-out).
 */
static TUNABLE_WRITEABLE(uint32_t, gScanout, "fb_scanout", 2);
static TUNABLE(uint32_t, gCpuCopy, "fb_cpu_copy", 0);
static bool gScanoutReady, gScanoutGaveUp;
/*
 * Boot-arg fb_scanout_async=0 (default 1): a flip is not waited for. The flush is written and the swap completes at once, as a copy
 * does; the window server draws its next frame meanwhile. Waiting for the latch in every swap (0) made the window server's period
 * "its own work + the rest of a refresh" and so a multiple of the refresh as soon as the work took more than one (logs/142858-run.log: 14 ms
 * a frame in the driver, 16-41 frames a second). The next flip waits for this one to latch before it writes the pipe's registers; the surface
 * the pipe had before is released (use count, hold) when its replacement has latched, by a timer or the next flip, whichever is first.
 */
static TUNABLE(uint32_t, gScanoutAsync, "fb_scanout_async", 1);
/*
 * Boot-arg fb_scanout_ring=0 (default 1): the display fetches not the window server's surface but a copy of it in a ring of three buffers of
 * ours (a plain memcpy, 6 MB, instead of the CPU scaling of the copy path; the pipe's scaler scales). Real displays complete a swap when its
 * surface is on screen, which frees the one before; a swap completed when its flip is merely issued (fb_scanout_async) lets the window
 * server draw into the surface the panel is still fetching -- the whole screen glitched (logs/143902-run.log). With the ring no surface
 * of the window server's is ever fetched: the swap completes as soon as the copy is made, and the next frame is copied into the buffer
 * that is neither on the panel nor on its way there (frame k is written to buffer k mod 3: k-1 is flipping, k-2 may be fetched until k-1 latches).
 * 0: the surface itself is fetched (zero copy), held and counted as in use until its successor has latched (nothing keeps the window server out).
 */
/*
 * fb_scanout_ring=2: zero copy done safely. The window server's surface is fetched itself (as with 0), but a swap is completed (its queue slot
 * given back to the window server, SwapEnd) not when its flip is issued but when it has latched -- the panel's refresh interrupt (RD_PTR of the
 * INTF's tear check, fb_te_vsync) has seen ctl0's flush taken over -- and the surface before it is let go at the same moment. The window server
 * then never draws into a surface the display still fetches, and the presenter copies nothing (no 6 MB memcpy a frame). The flips wait for the
 * latch on that interrupt (adreno.c), and poll after 20 ms without one.
 */
static TUNABLE_WRITEABLE(uint32_t, gScanoutRing, "fb_scanout_ring", 2);   /* 2 (zero copy, released on the TE interrupt) by default; 1: the ring copy */
static uint64_t gScanoutKickAt;                 /* when the latest flip was kicked (for how long a surface is held after) */
static uint64_t gScanoutReleaseSum, gScanoutReleaseMax, gScanoutReleaseN;
static unsigned gScanoutDeferred;               /* (fb_scanout_ring=2) swaps whose flip is on its way and which are not completed yet */
static class IOMobileFramebuffer * gScanoutDeferredFb;
extern "C" void hakios_display_scanout_on_latch(void (*hook)(void));
extern "C" void hakios_display_scanout_irq_wait(bool on);
extern "C" void hakios_display_scanout_stats(uint64_t out[13]);
extern "C" uint64_t hakios_display_te_irqs(void);
extern "C" uint64_t hakios_display_underruns(uint64_t at[16]);
static uint64_t gScanoutLatchSeenAt, gScanoutLatchTe;   /* (ring=2) when a flip's taking over was first seen here, and the refresh interrupts counted then */
static uint64_t gScanoutDeferredAt;                     /* ... when the oldest swap not completed was deferred */
static uint64_t gScanoutTimedOut, gScanoutDeferredCount;
/*
 * fb_scanout_release=2 (default 1; ring 2): the surface before a flip is let go one refresh interrupt after the flip's flush was seen taken
 * over, not at once. 1: at once -- the new surface's fetch starts at that refresh, the old one is read no more.
 * fb_scanout_complete=1 (default 0; ring 2): the swap completes when its flip is issued (as ring 0 does) and only the surface hold (use count,
 * which the window server may or may not honour: logs/143902-run.log glitched without anything else) keeps it from the surface on the panel.
 */
static TUNABLE(uint32_t, gScanoutRelease, "fb_scanout_release", 1);
static TUNABLE(uint32_t, gScanoutComplete, "fb_scanout_complete", 0);
extern "C" void hakios_display_panel_pacing(uint64_t out[6]);
static uint32_t gScanoutFails;
static uint64_t gScanoutDropped;                       /* frames not flipped because the flip before had not been taken over */                         /* consecutive flips (zero copy) that were not taken */
#define SCANOUT_FAILS_MAX 10
extern "C" const char * hakios_display_scanout_why(void);
extern "C" void hakios_display_scanout_rearm(void);
/* fb_scanout_par=0 (default 1): the ring copy is made by the presenter alone, not shared out with the scaling's helper threads (fb_threads) */
static TUNABLE(uint32_t, gScanoutPar, "fb_scanout_par", 1);
/*
 * Boot-arg fb_ubwc_swizzle=N (default 6, the GPU's: levels 2 and 3, UBWC_SWIZZLE; rb_nc_mode_cntl has level 2 on, bit 12 clear, adreno.c;
 * 0 is the vendor's sde DT): the bank swizzle of a compressed surface's UBWC_STATIC_CTRL (fb_ubwc.h, sv-work/ubwc/contract.md). Read with fb_ubwc=1 only.
 */
static TUNABLE(uint32_t, gUbwcSwizzle, "fb_ubwc_swizzle", FB_UBWC_SWIZZLE);
/*
 * Boot-arg fb_ubwc=1 (default 0; needs fb_scanout, the display fetches the surface): the window server's surface of the display's size
 * is made compressed (MiniIOSurface.cpp, fb_ubwc.h): its pixels in UBWC, the flag plane after them, the display reads both (adreno.c). A
 * compressed frame that the display does not take is dropped, not copied. Status: off by default; not run on the phone yet.
 */
static TUNABLE(uint32_t, gUbwc, "fb_ubwc", 0);
/*
 * Boot-arg fb_scanout_clean=0 (default 1; ring 2 / fb_scanout=2 without the ring): the 'dc cvac' clean of the whole surface that show() makes before the
 * display fetches it used to be one loop on the presenter alone, while gScanoutLock was held (6 MB, the presenter's 6-7 ms of A55 time a frame).
 * With 1: (a) a surface that has had no write lock since its last clean (MiniIOSurface's shared seed, which every write lock and unlock moves, is
 * the same as when this driver last cleaned it) is not cleaned again: the lines the CPU could have dirtied are in memory already, and what the GPU
 * wrote went to memory, not through this CPU's cache; (b) a clean that is made is shared out with the scaling's helpers (fb_threads) as
 * fb_scanout_par does for the ring copy. A write made WITHOUT a lock (the seed does not move) would be missed, so a surface is cleaned in full at
 * least every SCANOUT_CLEAN_EVERY frames whatever the seed says: a stale line is then on screen for half a second at most. 0: the old single loop, every frame.
 */
static TUNABLE(uint32_t, gScanoutClean, "fb_scanout_clean", 1);
#define SCANOUT_CLEAN_EVERY     30
#define SCANOUT_CLEAN_SLOTS     8
static struct {
	const void *    surface;                /* (identity only: never dereferenced) */
	uint32_t        sid, seed, since;       /* seed read before the last clean, frames skipped since it */
	bool            valid;
} gScanoutCleaned[SCANOUT_CLEAN_SLOTS];
static unsigned gScanoutCleanNext;
static uint64_t gScanoutCleanTime, gScanoutCleanMax, gScanoutShowTime, gScanoutShowMax, gScanoutHoldTime;      /* stats (absolute time) */
static unsigned gScanoutCleanDone, gScanoutCleanSkipped;
/* fb_scanout_late=0 (default 1): the flip is waited for and kicked before the swap completes, as before (late: after it) */
static TUNABLE(uint32_t, gScanoutLate, "fb_scanout_late", 1);
/*
 * Boot-arg fb_video_pipe=1 (default 0; needs fb_scanout=2 and fb_scanout_ring=2): a swap with a video in it is shown by the display itself.
 * The video's two planes (NV12, 8 bit, video range) are copied, the part that is seen, into one of three slots of ours below 4 GB, and vig1
 * fetches, scales and converts it to RGB under the surface of the swap, which vig0 shows as it does without a video (adreno.c, iokit/fb_video.h):
 * one flush takes both. A swap the display cannot take that way is drawn by the CPU as before (fb_yuv), and counted by its reason in the 5 s
 * line. 0: as before.
 */
static TUNABLE(uint32_t, gVideoPipe, "fb_video_pipe", 0);
/* what a video frame could not go to the pipe for (gVideoWhy, the 5 s line) */
enum {
	kVideoWhyNone,
	kVideoWhyScanout,       /* not zero copy: scan-out off, gave up, or the ring copy */
	kVideoWhyTwo,           /* two videos in one swap */
	kVideoWhyFormat,        /* not 8-bit NV12 video range: 10-bit, full range ('420f': no table for it), planes not 4:2:0 */
	kVideoWhyLayers,        /* a layer that is neither the video nor a surface of 4 bytes a pixel, or no video */
	kVideoWhyUI,            /* no surface on top of the video, or not the display's size in full */
	kVideoWhyRect,          /* a rectangle off the panel, or a scale the pipe does not take */
	kVideoWhySize,          /* the part shown is larger than a slot */
	kVideoWhyMemory,        /* no slots below 4 GB */
	kVideoWhyMemoryOut,     /* the video's planes are not in its surface's memory */
	kVideoWhyPipe,          /* the pipe refused the frame (not open, or the flip was not taken over) */
	kVideoWhyN
};
static const char * const kVideoWhyName[kVideoWhyN] = { "", "scan-out not zero copy", "two videos", "format", "other layers",
	"no surface on top", "rectangle or scale", "part larger than a slot", "no slots below 4 GB", "planes not in memory", "pipe refused" };
static uint32_t gVideoShown, gVideoWhy[kVideoWhyN], gVideoLogged[kVideoWhyN];
static bool gVideoAsked;                /* hakios_display_video_open() has been asked (once) */
static bool gVideoOpened;
static uint32_t gScanoutLayer;          /* the layer of the surface on the panel (0, or the one on top of a video) */
static IOBufferMemoryDescriptor * gVideoMemory[FB_VIDEO_RING];
static uint32_t gVideoAddress[FB_VIDEO_RING];
static uint32_t gVideoNext;             /* the slot the next video frame is copied into; advanced only by frames shown with a video */
static bool gVideoFailed;
static uint32_t gVideoLayer, gVideoKept; /* the swap layer the video on the pipe came from; swaps that left it there */
static bool videoMake(void);
static uint32_t gScanoutStride, gScanoutW, gScanoutH;   /* of the picture in the buffer waiting to be flipped to */
static uint32_t gScanoutFlipK = ~0u;                    /* the ring buffer copied and waiting to be flipped to */
#define SCANOUT_RING 3
static IOBufferMemoryDescriptor * gScanoutRingMemory[SCANOUT_RING];
static uint32_t gScanoutRingAddress[SCANOUT_RING], gScanoutRingBytes, gScanoutRingNext;
static bool gScanoutRingOn, gScanoutRingFailed;
static uint64_t gScanoutCopyTime, gScanoutCopyMax;      /* stats (absolute time) */
static MiniIOSurface * gScanoutHeld;            /* the surface the pipe fetches now (or the latest flip, not latched yet) */
/*
 * Back to copying, deferred: the pipe stays on the surface it fetches until this frame has been copied into the panel's
 * memory, and only then goes back to it (fb_restore_late=0: at once, as before). At once, the panel showed what that
 * memory last held -- a frame from before zero copy began -- for a refresh or more: the "old frames" seen flashing.
 */
static TUNABLE(uint32_t, gScanoutRestoreLate, "fb_restore_late", 1);
static bool gScanoutRestorePending;
static const char * gScanoutRestoreWhy;
static MiniIOSurface * gScanoutPrev;            /* the surface before it, while the display may still be fetching it */
static IOLock * gScanoutLock;                   /* around the two and the pipe's registers */
static thread_call_t gScanoutCall;
static void scanoutTimer(thread_call_param_t unused0, thread_call_param_t unused1);
static void scanoutOnLatch(void);
static uint32_t gScanoutSettled, gScanoutWaits;  /* stats: flips found latched, flips that waited for the one before */
static uint64_t gScanoutWaited, gScanoutWaitedMax;      /* ... and for how long (absolute time) */
static uint32_t gScanoutFrames, gScanoutCopied, gScanoutWhy[9];

struct panel_scan {
	bool            ok;
	uint32_t        lines;          /* lines a readout */
	uint64_t        line_ticks;     /* absolute time a line */
	uint64_t        period;         /* absolute time from one readout to the next */
	uint64_t        start;          /* when the latest readout seen began */
	uint32_t        frame;          /* ... and the frame counter during it */
	uint64_t        ref_start;      /* the first readout seen, for the period */
	uint32_t        ref_frame;
};
static struct panel_scan gPanel;
#define SCAN_MARGIN_US  250             /* kept between a band's writing and the readout of it */

static inline uint64_t
usToAbs(uint64_t us)
{
	uint64_t t;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &t);
	return t;
}

/*
 * Boot-arg fb_te_vsync=0 (default 1 since hm-irq2; 0 gives back the timer's vsync): the panel's refresh as an interrupt. The tear check of ping-pong 0 raises its RD_PTR
 * interrupt a line after every tear-effect pulse of the panel (bsd-side: drivers/board/adreno.c hakios_display_te_start(): MDP
 * INTR bit 12 through SPI 83), which this panel's INTF counters (standing still: fb_scan finds nothing) cannot say. Each
 * interrupt's time becomes the model's start and the smoothed distance of them its period, so that the vsync told to the
 * window server (armVSync(), vsync()) and the presenter's targets follow the panel and not a timer of ours. No interrupt for
 * 100 ms (or the interrupt given up): the model goes off and the timer is what it was. Every 5 s a line says how it went.
 */
extern "C" bool hakios_display_te_start(void (*callback)(uint64_t at));
extern "C" bool hakios_display_te_alive(void);
extern "C" void hakios_display_te_info2(uint64_t * intf_irqs, uint32_t * intf_line, uint32_t * intf_en, uint32_t * intf_status, uint32_t * gpio);
extern "C" void hakios_display_te_info(uint64_t * irqs, uint64_t * spurious, uint32_t * status, uint32_t * enable, uint32_t * line, uint32_t * tear);
static TUNABLE(uint32_t, gTeVsync, "fb_te_vsync", 1);
#define TE_SILENT_US    100000
struct te_state {
	bool            started, fed, silent;   /* fed: gPanel is kept from the interrupts (no INTF counters) */
	volatile uint64_t irqAt;                /* the latest interrupt, set by its handler */
	uint64_t        startedAt, seenAt, t0, n0;
	uint64_t        count, coalesced, fallbacks, period;
	uint32_t        good;
	bool            said;                   /* the one status line */
	uint64_t        pMin, pMax, pSum, pN;   /* this window */
	uint64_t        framesSeen, repeated, skipped;
	uint64_t        logAt, logCount, logFirst;
};
static te_state gTe;
static thread_call_t gTeCall;
static uint64_t gFramesOut, gFramesAt;          /* frames put on the panel (approximately: swaps completed), and the last one's time */

static void
teIrq(uint64_t at)
{
	gTe.irqAt = at;
	if (gTeCall != NULL) {
		thread_call_enter(gTeCall);
	}
}

static void teLog(uint64_t now);
extern "C" void loader_log_line(const char *line);

/* Is the interrupt silent? Then the model is off (and says so once); the timer carries the vsync as before. */
static void
teWatch(void)
{
	uint64_t now = mach_absolute_time(), last = gTe.irqAt;

	if (!gTe.started) {
		return;
	}
	teLog(now);
	if (!hakios_display_te_alive() || now - (last != 0 ? last : gTe.startedAt) > usToAbs(TE_SILENT_US)) {
		if (gTe.fed && gPanel.ok) {
			gPanel.ok = false;
		}
		gTe.good = 0;
		if (!gTe.silent) {
			gTe.silent = true;
			gTe.fallbacks++;
			IOLog("MiniIOMobileFramebuffer: vsync: no TE interrupt for %u ms (%llu so far%s): the timer carries the vsync\n",
			    TE_SILENT_US / 1000, gTe.count, hakios_display_te_alive() ? "" : ", the interrupt was given up");
		}
	}
}

/* Every 5 s, also with no interrupt at all (then the raw state says why). */
static void
teLog(uint64_t now)
{
	uint64_t nominal, irqs, spur, ns;
	uint32_t status, enable, line, tear;
	int64_t drift;

	if (gTe.logAt == 0) {
		gTe.logAt = now;
		return;
	}
	if (!gTe.said && now - gTe.startedAt >= usToAbs(10000000)) {
		char line[128];

		gTe.said = true;
		snprintf(line, sizeof(line), "fb: vsync by TE interrupt (fb_te_vsync=1, 0 = timer): %llu irqs in 10 s, %s",
		    (unsigned long long)gTe.count, gTe.silent ? "silent: timer fallback" : "ok");
		loader_log_line(line);
	}
	if (now - gTe.logAt < usToAbs(5000000)) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &nominal);
	drift = (int64_t) (gTe.seenAt - gTe.t0) - (int64_t) (gTe.n0 * nominal);
	absolutetime_to_nanoseconds(drift < 0 ? (uint64_t) -drift : (uint64_t) drift, &ns);
	hakios_display_te_info(&irqs, &spur, &status, &enable, &line, &tear);
	if (gTe.count == 0) {
		/* (only while no TE interrupt has come: the pin's 700 samples spin a thread call for 17.5 ms, every 5 s) */
		uint64_t iirq;
		uint32_t iline, ien, istat, gpio;

		hakios_display_te_info2(&iirq, &iline, &ien, &istat, &gpio);
		IOLog("MiniIOMobileFramebuffer: vsync: intf tear: %llu RD_PTR interrupts, line counter %u, irq enable %#x status %#x; TE pin gpio10 over 17.5 ms: "
		    "%u high samples of 700, %u level changes\n", iirq, iline, ien, istat, gpio >> 16, gpio & 0xffff);
	}
	if (gTe.logCount == 0 && gTe.logFirst == 0) {
		gTe.logFirst = 1;
		uint32_t line2, d1, d2, d3, d4;
		uint64_t d5, d6;

		IODelay(1000);
		hakios_display_te_info(&d5, &d6, &d1, &d2, &line2, &d3);
		d4 = 0;
		IOLog("MiniIOMobileFramebuffer: vsync: after set_tear_on: pp0 line counter %u, 1 ms later %u, mdp intr status %#x enable %#x\n",
		    line, line2 + d4, status, enable);
	}
	IOLog("MiniIOMobileFramebuffer: vsync: %llu TE interrupts (%llu in 5 s, %llu coalesced), period %llu us (min/max %llu/%llu), "
	    "timer drift corrected: a free-running %u Hz timer would be %s%llu us off the panel since %llu refreshes, "
	    "%llu timer fallbacks, frames shown twice %llu, skipped %llu; irq handler %llu runs %llu not ours, mdp status %#x enable %#x, "
	    "pp0 line counter %u tear check %u\n", gTe.count, gTe.count - gTe.logCount, gTe.coalesced,
	    micros(gTe.pN ? gTe.pSum / gTe.pN : 0), micros(gTe.pMin), micros(gTe.pMax), refreshHz(), drift < 0 ? "-" : "", ns / 1000,
	    gTe.n0, gTe.fallbacks, gTe.repeated, gTe.skipped, irqs, spur, status, enable, line, tear);
	gTe.logAt = now;
	gTe.logCount = gTe.count;
	gTe.pMin = gTe.pMax = gTe.pSum = gTe.pN = 0;
}

/*
 * The watch and the 5 s line must not depend on the window server asking for vsync: iOS 27's backboardd registers notification
 * ports for types 7 and 9 and never asks for 5 (kFBNotifyVSync), so armVSync() never runs. A call of its own, every 250 ms.
 */
static thread_call_t gTeTickCall;
static void
teTick(thread_call_param_t unused0, thread_call_param_t unused1)
{
	uint64_t at;

	(void) unused0;
	(void) unused1;
	teWatch();
	clock_interval_to_deadline(250, NSEC_PER_MSEC, &at);
	thread_call_enter_delayed(gTeTickCall, at);
}

static void
teThread(thread_call_param_t unused0, thread_call_param_t unused1)
{
	uint64_t at = gTe.irqAt, now = mach_absolute_time(), nominal, p;
	uint64_t k = 1;

	(void) unused0;
	(void) unused1;
	if (at == 0 || at == gTe.seenAt) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &nominal);
	p = gTe.period != 0 ? gTe.period : nominal;
	if (gTe.seenAt != 0) {
		uint64_t dt = at - gTe.seenAt, diff;

		k = (dt + p / 2) / p;
		diff = dt > k * p ? dt - k * p : k * p - dt;
		if (k >= 1 && k < 16 && diff < p / 5) {
			if (k > 1) {
				gTe.coalesced += k - 1;         /* (interrupts that were not taken one by one) */
			} else {
				uint64_t gain = gTe.good < 16 ? 4 : 32;

				gTe.period = gTe.period != 0 ? (dt > gTe.period ? gTe.period + (dt - gTe.period) / gain : gTe.period - (gTe.period - dt) / gain) : dt;
				gTe.good++;
				gTe.pMin = gTe.pMin == 0 || dt < gTe.pMin ? dt : gTe.pMin;
				gTe.pMax = dt > gTe.pMax ? dt : gTe.pMax;
				gTe.pSum += dt;
				gTe.pN++;
			}
		} else {
			gTe.good = 0;                           /* (a jump: the panel's mode changed, or the interrupt was lost for long) */
			gTe.t0 = 0;
		}
	}
	if (gTe.t0 == 0) {
		gTe.t0 = at;
		gTe.n0 = 0;
	} else {
		gTe.n0 += k;
	}
	gTe.seenAt = at;
	gTe.count++;
	if (gTe.fed && gTe.period != 0) {
		gPanel.line_ticks = gTe.period * 52 / 100 / (gPanel.lines != 0 ? gPanel.lines : 1);   /* (a readout takes about half a refresh) */
		gPanel.period = gTe.period;
		gPanel.start = at;
		gPanel.frame = (uint32_t) gTe.count;
		if (gTe.good >= 8 && gPanel.lines != 0) {
			if (gTe.silent) {
				IOLog("MiniIOMobileFramebuffer: vsync: TE interrupts are back\n");
			}
			gTe.silent = false;
			gPanel.ok = true;
		}
	}
	{
		/* what the window server got since the last refresh: none (the panel read the frame again), two or more (all but one never seen) */
		uint64_t out = __atomic_load_n(&gFramesOut, __ATOMIC_SEQ_CST), n = out - gTe.framesSeen;

		gTe.framesSeen = out;
		if (n == 0 && gFramesAt != 0 && now - gFramesAt < 3 * p) {
			gTe.repeated++;
		} else if (n >= 2) {
			gTe.skipped += n - 1;
		}
	}
	teLog(now);
}

/* Read the counters once; while a readout is going on, it says exactly when it began. */
static void
scanObserve(void)
{
	uint32_t frame, line;
	uint64_t now;

	teWatch();
	if (gTe.fed) {
		return;                         /* (kept by the interrupts, teThread()) */
	}
	if (!gPanel.ok || !hakios_display_scan(&frame, &line)) {
		gPanel.ok = false;
		return;
	}
	now = mach_absolute_time();
	if (line < 8 || line > gPanel.lines) {
		return;                         /* between two readouts (the counter stands at 1) */
	}
	gPanel.start = now - (uint64_t) line * gPanel.line_ticks;
	gPanel.frame = frame;
	if (frame - gPanel.ref_frame >= 240) {   /* four seconds and more: the period, to a part in 10^5 */
		gPanel.period = (gPanel.start - gPanel.ref_start) / (frame - gPanel.ref_frame);
	}
}

/* The first readout to begin at `after` or later. */
static uint64_t
scanNextStart(uint64_t after)
{
	uint64_t start = gPanel.start, period = gPanel.period;

	if (after <= start) {
		return start;
	}
	return start + (after - start + period - 1) / period * period;
}

/*
 * Before rows [y0, y1) are written for the readout that begins at `target`: wait until the readout
 * before it has read them. Says false if it is too late for them to be in time (the readout of
 * them in `target` begun or about to): written then, the frame is torn there.
 */
static bool
scanWaitRows(int32_t y0, int32_t y1, uint64_t target)
{
	uint64_t open, now = mach_absolute_time(), margin = usToAbs(SCAN_MARGIN_US);

	if (target == 0 || y1 <= y0) {
		return true;
	}
	open = target - gPanel.period + (uint64_t) y1 * gPanel.line_ticks + margin;
	if (now < open && open - now < gPanel.period) {
		clock_delay_until(open);
		now = mach_absolute_time();
	}
	return now + margin < target + (uint64_t) y0 * gPanel.line_ticks;
}

/* ... and after: were they written in time? */
static inline bool
scanInTime(int32_t y0, uint64_t target)
{
	return target == 0 || mach_absolute_time() <= target + (uint64_t) y0 * gPanel.line_ticks;
}

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

/*
 * The panel's light made in software (bsd/dev/board/backlight.c, backend soft: a machine whose panel's
 * light cannot be set, QEMU among them): the frame is drawn into a copy in memory (as with fb_double)
 * and darkened on its way to the panel, so that a new level can be shown at once from that copy, also
 * when no new frame comes.
 */
extern "C" bool hakios_backlight_soft(void);
extern "C" uint32_t hakios_backlight_dim(void);
extern "C" void hakios_backlight_set_redraw(void (*redraw)(void));

static inline uint32_t
dimPixel(uint32_t pixel, uint32_t dim)
{
	uint32_t rb = ((pixel & 0x00ff00ffu) * dim >> 8) & 0x00ff00ffu;
	uint32_t ga = (((pixel >> 8) & 0x00ff00ffu) * dim) & 0xff00ff00u;

	return rb | ga;
}

/* Rows from the copy in memory to the panel: as they are, or darkened (aligned 32-bit stores only). */
static void
toPanel(uint8_t * to, const uint8_t * from, size_t bytes)
{
	uint32_t dim = hakios_backlight_dim();

	if (dim >= 256) {
		memcpy(to, from, bytes);
		return;
	}
	volatile uint32_t * out = (volatile uint32_t *) to;
	const uint32_t * in = (const uint32_t *) from;

	for (size_t i = 0, n = bytes / 4; i < n; i++) {
		out[i] = dimPixel(in[i], dim);
	}
}

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

/* fb_video_pipe: what scanoutVideoGate found in a swap, for the copy and the flip (scanoutFrame) */
struct videoPick {
	MiniIOSurface * video;          /* the two-plane layer, and its layer */
	uint32_t layer, ui;             /* (ui: the layer of the surface on top of it) */
	struct fb_video_clip clip;      /* the part copied, and the part on the panel */
	struct fb_video_plan plan;      /* what vig1 is given: the slot's addresses are filled in when it is copied */
};

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fBackBuffer;            /* RAM backbuffer for tear-free double buffering */
	IOBufferMemoryDescriptor * fBackBufferDescriptor;
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	uint32_t        fSwapDone;              /* (fb_swapwait) the highest swap id that is done: on the panel, or given up */
	unsigned        fSwapFirst, fSwapsWaiting, fSwapsDeferred;     /* (fSwapsDeferred: fb_scanout_ring=2, flipped, not yet latched) */
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint64_t        fStatCallTime, fStatCallMax, fStatHeldTime; /* SwapEnd calls: time in present() in all, longest, and held for a free slot */
	uint32_t        fStatCalls;
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	struct {
		uint32_t sid, drawn;
	}               fShown[SHOWN_SLOTS];    /* show(): the GPU submission each surface was last shown after */
	unsigned        fShownNext;
	uint32_t        fStatStale, fStatStaleShown; /* swaps of a surface not drawn again since shown; still not after SWAP_NEW_MS */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	uint32_t        fFramePauseLongest, fFrameTouched, fFrameTouchedLongest, fFrameFreezes, fFrameDown;       /* pauses: the longest, and those while touching */
	uint32_t        fFrameIdleMs, fFrameRespLongest;        /* of the touched pauses: the idle time before the touch that ended each, summed; the longest response after it */
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	bool            fOver;                  /* fb_yuv: the layer drawn now goes over what is there, by its alpha */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	IOBufferMemoryDescriptor * fRecMemory;  /* (whose bytes those are: kept for as long as the kernel runs, the loader reads them after) */
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	bool scanoutFrame(const uint8_t * swap, MiniIOSurface ** surfaces);
	MiniIOSurface * scanoutVideoGate(const uint8_t * swap, MiniIOSurface ** surfaces, struct videoPick * pick, const char ** why, unsigned * vwhy);
	void videoCopy(MiniIOSurface * v, const struct fb_video_clip * c, uint8_t * to);
	void ringCopy(uint8_t * to, const uint8_t * from, size_t bytes);
	void cleanCopy(const uint8_t * from, size_t bytes);
	void scanoutFlip(void);
	void scanoutComplete(void);
	void swapWaitFor(uint32_t id);
	unsigned swapsBefore(uint32_t id);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	bool drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	void drawShare(const struct RowJob * job, unsigned share, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	void copyBackBuffer(void);
	void redrawForLight(void);
	static void lightChanged(void);
	static void lightCall(thread_call_param_t self, thread_call_param_t unused);
	thread_call_t   fLightCall;             /* (backend soft) the copy shown again at a new light */
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	/* the panel's readout this frame is written for (0: no model, write at once), and how far ahead */
	uint64_t        fScanTarget, fScanLastTarget;
	uint64_t        fScanLead;
	volatile uint32_t fScanLate;            /* bands of the frame written too late for their readout */
	uint32_t        fScanCleanFrames, fStatScanLate, fStatScanFrames;
	void scanCalibrate(void);
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static IOMobileFramebuffer * gLightFramebuffer;      /* (backend soft) whom a new light is shown by */

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

void
IOMobileFramebuffer::publishModes(void)
{
	/*
	 * Darwin 26 takes the modes the way a real phone's display driver lays them out (an M1's AppleCLCD2,
	 * read with ioreg, is the model here): besides the attributes, each element carries its binary
	 * description (ElementData), and the timing says it is the preferred one. With only the attributes
	 * Darwin 16.5 was content; Darwin 26 found no preferred mode ("preferred mode (0 x 0)", current mode
	 * 16383 x 16383) and never drew. The porches are made up, the pixel clock follows from them.
	 */
	const uint32_t hz = refreshHz();
	const uint32_t hSync = 32, hBack = 42, hFront = 8, vSync = 8, vBack = 42, vFront = 32;
	const uint32_t hTotal = fWidth + hSync + hBack + hFront, vTotal = fHeight + vSync + vBack + vFront;
	const uint64_t pixelClock = (uint64_t) hTotal * vTotal * hz;
	const uint32_t lineRate = (uint32_t) (((pixelClock << 16) / hTotal) / 1000);     /* kHz, 16.16 */
	const uint32_t frameRate = hz << 16;                                            /* Hz, 16.16 */
	uint32_t timingData[20] = {
		0, hTotal, fWidth, hSync, hBack, hFront, lineRate, 1, 0,
		vTotal, fHeight, vSync, vBack, vFront, frameRate, 1, 0,
		(uint32_t) pixelClock, 13, 0,
	};
	uint8_t colorData[32] = { 8 };
	OSDictionary * timing = OSDictionary::withCapacity(24);
	OSDictionary * horizontal = OSDictionary::withCapacity(9);
	OSDictionary * vertical = OSDictionary::withCapacity(9);
	OSDictionary * color = OSDictionary::withCapacity(12);
	OSDictionary * refresh = OSDictionary::withCapacity(6);
	OSDictionary * attributes = OSDictionary::withCapacity(1);
	OSDictionary * product = OSDictionary::withCapacity(1);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	OSArray * none = OSArray::withCapacity(1);
	OSData * data;
	uint64_t frameTicks;

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || refresh == NULL ||
	    attributes == NULL || product == NULL || timings == NULL || colors == NULL || none == NULL) {
		goto out;                       /* (what was made is let go again) */
	}
	colorData[12] = 16;                                     /* colorimetry */
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "ElementType", 1);
	setNumber(color, "StandardType", 0);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 16);
	setNumber(color, "EOTF", 0);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "SupportsDSC", 0);
	setNumber(color, "Score", 240999);
	color->setObject("IsVirtual", kOSBooleanFalse);
	if ((data = OSData::withBytes(colorData, sizeof(colorData))) != NULL) {
		color->setObject("ElementData", data);
		data->release();
	}
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", hTotal);
	setNumber(horizontal, "SyncWidth", hSync);
	setNumber(horizontal, "BackPorch", hBack);
	setNumber(horizontal, "FrontPorch", hFront);
	setNumber(horizontal, "SyncPolarity", 1);
	setNumber(horizontal, "PixelRepetition", 0);
	setNumber(horizontal, "SyncRate", lineRate);
	setNumber(horizontal, "PreciseSyncRate", lineRate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", vTotal);
	setNumber(vertical, "SyncWidth", vSync);
	setNumber(vertical, "BackPorch", vBack);
	setNumber(vertical, "FrontPorch", vFront);
	setNumber(vertical, "SyncPolarity", 1);
	setNumber(vertical, "PixelRepetition", 0);
	setNumber(vertical, "SyncRate", frameRate);
	setNumber(vertical, "PreciseSyncRate", frameRate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "ElementType", 0);
	setNumber(timing, "StandardType", 0);
	setNumber(timing, "TimingType", 3);
	setNumber(timing, "ScanInformation", 0);
	setNumber(timing, "Score", 16346);
	setNumber(timing, "AspectRatio", 13);
	setNumber(timing, "PreciseAspectRatio", (uint64_t) fWidth * 65536 / fHeight);
	setNumber(timing, "ValidPixelEncodings", 1);
	setNumber(timing, "MinimumVariableRefreshRate", 0);
	setNumber(timing, "MaximumVariableRefreshRate", 0);
	timing->setObject("IsPreferred", kOSBooleanTrue);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("IsInterlaced", kOSBooleanFalse);
	timing->setObject("IsSplit", kOSBooleanFalse);
	timing->setObject("IsPromoted", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timing->setObject("DiscreteMediaRefreshRates", none);
	timing->setObject("UnsafeColorElementIDs", none);
	timing->setObject("DSCRequiredColorElementIDs", none);
	if ((data = OSData::withBytes(timingData, sizeof(timingData))) != NULL) {
		timing->setObject("ElementData", data);
		data->release();
	}
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	setProperty("DPTimingModeId", kFBTimingID, 32);
	setProperty("DisplayWidth", fWidth, 32);
	setProperty("DisplayHeight", fHeight, 32);
	setProperty("PixelClock", pixelClock, 64);
	attributes->setObject("ProductAttributes", product);
	setProperty("DisplayAttributes", attributes);
	nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, &frameTicks);
	setNumber(refresh, "displayMinRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMaxRefreshInterval", (1ULL << 32) / hz);
	setNumber(refresh, "displayMinRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayMaxRefreshIntervalMachTime", frameTicks);
	setNumber(refresh, "displayRefreshStep", 0);
	setNumber(refresh, "displayRefreshStepMachTime", 0);
	setProperty("IOMFBDisplayRefresh", refresh);
out:
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(none);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
	OSSafeReleaseNULL(refresh);
	OSSafeReleaseNULL(attributes);
	OSSafeReleaseNULL(product);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	MiniIOSurfaceSetCompressed(gUbwc != 0 && gScanout != 0);     /* (fb_ubwc: the screen's surfaces made compressed from now on) */
	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	if (gSmallCores && hakios_slow_cores() >= 2 && fThreads > hakios_slow_cores()) {
		fThreads = hakios_slow_cores();
	}
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	uint32_t width = kFBDefaultWidth, height = kFBDefaultHeight, ownScale = kFBDefaultScale;
	{
		IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		OSData * size = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-size")) : NULL;
		OSData * scale = chosen ? OSDynamicCast(OSData, chosen->getProperty("display-scale")) : NULL;

		if (size != NULL && size->getLength() == 2 * sizeof(uint32_t)) {
			const uint32_t * pixels = (const uint32_t *) size->getBytesNoCopy();
			width = pixels[0];
			height = pixels[1];
		}
		if (scale != NULL && scale->getLength() == sizeof(uint32_t) && *(const uint32_t *) scale->getBytesNoCopy() != 0) {
			ownScale = *(const uint32_t *) scale->getBytesNoCopy();
		}
		OSSafeReleaseNULL(chosen);
	}
	if (gFBWidth != kFBNotGiven) {
		width = gFBWidth;
	}
	if (gFBHeight != kFBNotGiven) {
		height = gFBHeight;
	}
	fWidth = width ? width : fPanelWidth;
	fHeight = height ? height : fPanelHeight;
	if (gFBScale != 0 && gFBScale != ownScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = fWidth / ownScale * scale;
		fHeight = fHeight / ownScale * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	printf("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);
	/* (the frame: rows of 4 bytes a pixel, padded to 64 bytes as IOSurface pads them, and a little to spare) */
	fScanLead = usToAbs(gScanLeadUs >= 1000 && gScanLeadUs <= 8000 ? gScanLeadUs : 2000);
	if (gScan) {
		scanCalibrate();
	}
	if (gTeVsync == 1 && !gTe.started) {
		gTeCall = thread_call_allocate(teThread, NULL);
		gPanel.lines = fPanelHeight;
		gTe.fed = !gPanel.ok;           /* (a model from the counters is not replaced: the interrupts only measure) */
		gTe.startedAt = mach_absolute_time();
		gTe.started = gTeCall != NULL && hakios_display_te_start(teIrq);
		gTeTickCall = thread_call_allocate(teTick, NULL);
		if (gTe.started && gTeTickCall != NULL) {
			thread_call_enter(gTeTickCall);
		}
		if (!gTe.started) {
			gTe.fed = false;
			IOLog("MiniIOMobileFramebuffer: fb_te_vsync=1: no TE interrupt on this board: the timer carries the vsync\n");
		} else {
			IOLog("MiniIOMobileFramebuffer: fb_te_vsync=1: the vsync follows the panel's TE interrupt (timer after %u ms without)\n",
			    TE_SILENT_US / 1000);
		}
	}
	if (gCpuCopy != 0) {
		gScanout = 0;
		loader_log_line("fb: fb_cpu_copy=1, every frame is copied by the CPU");
	}
	if (gScanout >= 1 && gScanout <= 2 && !gScanoutGaveUp) {
		gScanoutReady = hakios_display_scanout_open(gScanout, fPanelWidth, fPanelHeight, fRowBytes);
		if (gScanoutReady) {
			gScanoutLock = IOLockAlloc();
			gScanoutCall = thread_call_allocate(scanoutTimer, NULL);
			if (gScanoutRing == 2) {
				/* (only ring 2: ring 0 and 1 wait and poll as they always did) */
				hakios_display_scanout_on_latch(scanoutOnLatch);
				hakios_display_scanout_irq_wait(true);
			}
			if (gScanoutLock == NULL || gScanoutCall == NULL) {
				gScanoutReady = false;
			}
		}
		if (gScanoutReady) {
			MiniIOSurfaceScanoutSize(fWidth, fHeight);
			if (gVideoPipe != 0) {
				videoMake();            /* (now: once iOS runs, no memory is left in pieces this large below 4 GB) */
			}
		}
		loader_log_line(gScanoutReady ? "fb: scan-out on, no CPU copy of frames (fb_cpu_copy=1 to copy)" : "fb: scan-out unavailable, frames are copied");
		IOLog("MiniIOMobileFramebuffer: fb_scanout=%u: %s (surfaces of %ux%u made in one piece below 4 GB)\n", gScanout,
		    gScanoutReady ? "the display block can fetch from surfaces" : "not possible on this board, frames are copied", fWidth,
		    fHeight);
	}
	if (gDoubleBuffer || hakios_backlight_soft()) {
		vm_size_t backBufferSize = (vm_size_t) fPanelHeight * fRowBytes;
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut, backBufferSize, 64);
		if (memory != NULL) {
			fBackBufferDescriptor = memory;
			fBackBuffer = (uint8_t *) memory->getBytesNoCopy();
			bzero(fBackBuffer, backBufferSize);
			IOLog("MiniIOMobileFramebuffer: backbuffer allocated (%u KB) for double buffering\n",
			    (unsigned) (backBufferSize >> 10));
		} else {
			IOLog("MiniIOMobileFramebuffer: backbuffer allocation failed, using direct framebuffer\n");
			fBackBuffer = NULL;
			fBackBufferDescriptor = NULL;
		}
	} else {
		fBackBuffer = NULL;
		fBackBufferDescriptor = NULL;
	}
	if (fBackBuffer != NULL && hakios_backlight_soft()) {
		fLightCall = thread_call_allocate(&IOMobileFramebuffer::lightCall, this);
		gLightFramebuffer = this;
		hakios_backlight_set_redraw(&IOMobileFramebuffer::lightChanged);
		IOLog("MiniIOMobileFramebuffer: the panel's light is made here (hw.backlight, backend soft)\n");
	}

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecMemory = memory;
			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight || s->compressed) {
		return;                         /* (a compressed surface's rows are UBWC, not pixels) */
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	/*
	 * The surface it came from and the low bits of its last GPU submission ride in the time's top bits -- a run is far
	 * shorter than 2^40 ns -- for telling which buffer a frame that flickers was: tools/recording.py writes them to tags.txt
	 */
	frame->nanoseconds = (since_start & ((1ull << 40) - 1)) | (uint64_t) (s->sid & 0xffff) << 40 | (uint64_t) (s->drawn & 0xff) << 56;
	to = (uint8_t *) (frame + 1);
	/* (a frame of another surface than the first, smaller, or one whose rows are not in its memory: not recorded) */
	if (header->width == 0 || header->height == 0 ||
	    !s->holds((uint64_t) ((header->height - 1) * REC_STEP + 1) * s->info.bytesPerRow,
	    (uint64_t) ((header->width - 1) * REC_STEP + 2) * 4)) {
		return;
	}
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/* A premultiplied pixel `s` over `d` (fb_yuv). */
static inline uint32_t
over(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24, k = 255 - a;

	if (a == 255) {
		return s;
	}
	if (a == 0 && (s & 0xffffff) == 0) {
		return d;
	}
	uint32_t rb = (s & 0xff00ff) + (((d & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);
	uint32_t ga = (s >> 8 & 0xff00ff) + (((d >> 8 & 0xff00ff) * k + 0x800080) >> 8 & 0xff00ff);

	/* (premultiplied: a channel is at most the alpha, so each sum stays within its byte) */
	return (rb & 0xff00ff) | (ga & 0xff00ff) << 8;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         cy0, cy1;               /* the rows of [py0, py1) that are on the panel (as cx0, cx1 its columns) */
	bool            filter, unscaled, over;
	uint64_t        target;                 /* the panel's readout it is for (scanWaitRows()) */
	uint8_t *       ringTo;                 /* (fb_scanout_ring) a copy shared out instead: bytes from ringFrom to ringTo */
	const uint8_t * ringFrom;
	size_t          ringBytes;
	const uint8_t * cleanFrom;              /* (fb_scanout_clean) cleaned instead: cleanBytes from cleanFrom */
	size_t          cleanBytes;
};

/* The share `share` of `threads` of a copy of `bytes` (in cache lines), out of the processor's cache afterwards for the display to read. */
static void
ringSlice(uint8_t * to, const uint8_t * from, size_t bytes, unsigned share, unsigned threads)
{
	size_t lines = bytes / 64;
	size_t a = lines * share / threads * 64, b = share + 1 == threads ? bytes : lines * (share + 1) / threads * 64;

	if (b <= a) {
		return;
	}
	memcpy(to + a, from + a, b - a);
	for (uintptr_t line = (uintptr_t) (to + a) & ~(uintptr_t) 63; line < (uintptr_t) (to + b); line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* The share `share` of `threads` of a clean (dc cvac) of `bytes`, in cache lines. The caller's dsb is each thread's own, here. */
static void
cleanSlice(const uint8_t * from, size_t bytes, unsigned share, unsigned threads)
{
	uintptr_t first = (uintptr_t) from & ~(uintptr_t) 63, end = (uintptr_t) from + bytes;
	size_t lines = (end - first + 63) / 64;
	uintptr_t a = first + lines * share / threads * 64, b = share + 1 == threads ? end : first + lines * (share + 1) / threads * 64;

	for (uintptr_t line = a; line < b; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* (fb_scanout_ring) the picture into a ring buffer: by the presenter and the helpers of the scaling together, or by the presenter alone */
void
IOMobileFramebuffer::ringCopy(uint8_t * to, const uint8_t * from, size_t bytes)
{
	if (!gScanoutPar || fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		ringSlice(to, from, bytes, 0, 1);
		return;
	}
	RowJob job;

	bzero(&job, sizeof(job));
	job.ringTo = to;
	job.ringFrom = from;
	job.ringBytes = bytes;
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	ringSlice(to, from, bytes, 0, fThreads);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/* (fb_scanout_clean) the clean of a surface out of the cache, shared out with the helpers as ringCopy() does (or by the presenter alone) */
void
IOMobileFramebuffer::cleanCopy(const uint8_t * from, size_t bytes)
{
	if (!gScanoutPar || fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		cleanSlice(from, bytes, 0, 1);
		return;
	}
	RowJob job;

	bzero(&job, sizeof(job));
	job.cleanFrom = from;
	job.cleanBytes = bytes;
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	cleanSlice(from, bytes, 0, fThreads);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;
	bool timely = scanWaitRows(y0 > 0 ? y0 : 0, y1, job->target);

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			if (job->over) {
				const uint32_t * row = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride) + sx;

				for (int32_t x = 0; x < sw; x++) {
					to[px0 + x] = over(row[x], to[px0 + x]);
				}
				continue;
			}
			memcpy(to + px0, pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4, (size_t) sw * 4);
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];
				uint32_t value = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);

				out[i] = job->over ? over(value, out[i]) : value;
			}
		} else if (job->over) {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = over(from[fColumn[x]], to[x]);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = from[fColumn[x]];
			}
		}
	}
	if (!timely || !scanInTime(y0 > 0 ? y0 : 0, job->target)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}
}

/*
 * Share `share` of fThreads of a layer's rows. Written for a readout of the panel (job->target), the
 * shares are stripes taken in turn, so that all the drawers go down the frame together, top first,
 * ahead of the readout that comes down after them: the top of the frame is done almost at once and
 * the frame needs to be begun only a little before its readout. Without, each share is one block.
 */
#define SCAN_STRIPE     16

void
IOMobileFramebuffer::drawShare(const RowJob * job, unsigned share, uint32_t * blendRow)
{
	int32_t rows = job->cy1 - job->cy0;

	if (job->target == 0) {
		drawRows(job, job->cy0 + (int32_t) ((int64_t) rows * share / fThreads),
		    job->cy0 + (int32_t) ((int64_t) rows * (share + 1) / fThreads), blendRow);
		return;
	}
	for (int32_t y = job->cy0 + (int32_t) share * SCAN_STRIPE; y < job->cy1; y += (int32_t) fThreads * SCAN_STRIPE) {
		drawRows(job, y, y + SCAN_STRIPE < job->cy1 ? y + SCAN_STRIPE : job->cy1, blendRow);
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;
	bool bound = false;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(index + 1, "a helper");
		}
		if (job->cleanBytes != 0) {
			cleanSlice(job->cleanFrom, job->cleanBytes, index + 1, fb->fThreads);
		} else if (job->ringTo != NULL) {
			ringSlice(job->ringTo, job->ringFrom, job->ringBytes, index + 1, fb->fThreads);
		} else if (job->pixels == NULL) {
			int32_t y0 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 1) / fb->fThreads);
			int32_t y1 = (int32_t) ((int64_t) fb->fPanelHeight * (index + 2) / fb->fThreads);
			if (y1 > y0 && fb->fBackBuffer != NULL && fb->fBase != NULL) {
				bool timely = scanWaitRows(y0, y1, job->target);

				toPanel(fb->fBase + (size_t) y0 * fb->fRowBytes, fb->fBackBuffer + (size_t) y0 * fb->fRowBytes, (size_t) (y1 - y0) * fb->fRowBytes);
				if (!timely || !scanInTime(y0, job->target)) {
					__atomic_fetch_add(&fb->fScanLate, 1, __ATOMIC_RELAXED);
				}
			}
		} else {
			blend = fb->fHelperBlend[index];
			fb->drawShare(job, index + 1, blend);
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * The model of the panel's readouts (gPanel), from its counters, watched for up to a tenth of a second:
 * two lines of one readout give the time a line takes, the beginnings of two readouts the period.
 * Anything that does not look like a command-mode panel's readout leaves the model off, and this
 * driver as it was without one.
 */
void
IOMobileFramebuffer::scanCalibrate(void)
{
	uint64_t deadline = mach_absolute_time() + usToAbs(100000), at[2] = { 0, 0 }, start = 0, now;
	uint32_t frame, line, frames[2] = { 0, 0 }, lines[2] = { 0, 0 }, firstFrame = 0;
	bool counting = false;

	if (!hakios_display_scan_start()) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout counters on this board: frames written at once\n");
		return;
	}
	gPanel.lines = fPanelHeight;
	while ((now = mach_absolute_time()) < deadline) {
		if (!hakios_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (line >= 100 && line + 100 < fPanelHeight) {
			if (!counting || frame != frames[0] || line < lines[0]) {
				at[0] = now, lines[0] = line, frames[0] = frame, counting = true;    /* (a readout of its own) */
			} else if (line >= lines[0] + 400) {
				at[1] = now, lines[1] = line, frames[1] = frame;
				gPanel.line_ticks = (at[1] - at[0]) / (lines[1] - lines[0]);
				start = at[1] - (uint64_t) lines[1] * gPanel.line_ticks;
				firstFrame = frame;
				break;
			}
		}
		IODelay(40);
	}
	if (start == 0) {
		printf("MiniIOMobileFramebuffer: panel scan: no readout seen in 100 ms: frames written at once\n");
		return;
	}
	/* the beginning of a later readout, for the period */
	while ((now = mach_absolute_time()) < deadline) {
		if (!hakios_display_scan(&frame, &line)) {
			return;
		}
		now = mach_absolute_time();
		if (frame != firstFrame && line >= 100 && line + 100 < fPanelHeight) {
			uint64_t later = now - (uint64_t) line * gPanel.line_ticks, period = (later - start) / (frame - firstFrame);
			uint64_t ns;

			absolutetime_to_nanoseconds(period, &ns);
			/* (a command-mode panel's readout takes half a refresh or so; a video panel's is the refresh but its blanking) */
			if (ns < NSEC_PER_SEC / 130 || ns > NSEC_PER_SEC / 45 ||
			    gPanel.line_ticks * fPanelHeight >= (hakios_display_scan_video() ? period : period * 9 / 10)) {
				printf("MiniIOMobileFramebuffer: panel scan: implausible (%llu us a refresh, %llu us a readout): "
				    "frames written at once\n", ns / 1000, micros(gPanel.line_ticks * fPanelHeight));
				return;
			}
			gPanel.period = period;
			gPanel.start = gPanel.ref_start = later;
			gPanel.frame = gPanel.ref_frame = frame;
			gPanel.ok = true;
			printf("MiniIOMobileFramebuffer: panel scan: a refresh every %llu us, read out in %llu us (%llu ns a line): "
			    "frames go to the panel between its readouts, the window server's refresh is the panel's\n", ns / 1000,
			    micros(gPanel.line_ticks * fPanelHeight), micros(gPanel.line_ticks * 1000));
			return;
		}
		IODelay(40);
	}
	printf("MiniIOMobileFramebuffer: panel scan: no second readout in 100 ms: frames written at once\n");
}
/*
 * (backend soft) The light has changed: the frame in memory shown again, darkened as it now is, at
 * once and not only with the next frame (a still screen may not get one for minutes). Under the lock
 * show() draws under, one processor: the helpers belong to show().
 */
void
IOMobileFramebuffer::lightChanged(void)
{
	if (gLightFramebuffer != NULL && gLightFramebuffer->fLightCall != NULL) {
		thread_call_enter(gLightFramebuffer->fLightCall);
	}
}

void
IOMobileFramebuffer::lightCall(thread_call_param_t self, thread_call_param_t unused __unused)
{
	((IOMobileFramebuffer *) self)->redrawForLight();
}

void
IOMobileFramebuffer::redrawForLight(void)
{
	IOLockLock(fLock);
	if (fBackBuffer != NULL && fGraphics) {
		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
	}
	IOLockUnlock(fLock);
}

void
IOMobileFramebuffer::copyBackBuffer(void)
{
	if (fBackBuffer == NULL || !fGraphics) {
		return;
	}
	if (fThreads <= 1 || fHelpersStarted + 1 < fThreads) {
		bool timely = scanWaitRows(0, (int32_t) fPanelHeight, fScanTarget);

		toPanel(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
		if (!timely || !scanInTime(0, fScanTarget)) {
			__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
		}
		return;
	}
	RowJob copyJob;
	bzero(&copyJob, sizeof(copyJob));
	copyJob.pixels = NULL;
	copyJob.target = fScanTarget;

	IOLockLock(fHelperLock);
	fHelperJob = &copyJob;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);

	/* Thread 0 takes partition 0 */
	int32_t y0 = 0;
	int32_t y1 = (int32_t) ((int64_t) fPanelHeight / fThreads);
	bool timely = scanWaitRows(y0, y1, fScanTarget);

	toPanel(fBase, fBackBuffer, (size_t) (y1 - y0) * fRowBytes);
	if (!timely || !scanInTime(y0, fScanTarget)) {
		__atomic_fetch_add(&fScanLate, 1, __ATOMIC_RELAXED);
	}

	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}


/* A layer whose rows would be read past its surface's memory (MiniIOSurface::holds()): said, a few times, and not drawn. */
static void
outside(MiniIOSurface * s, const char * what)
{
	static unsigned told;

	if (told++ < 8) {
		IOLog("MiniIOMobileFramebuffer: %s of surface %u (%ux%u, %u bytes a row, at %u of %u bytes) would be read past its "
		    "memory: not drawn\n", what, s->sid, s->info.width, s->info.height, s->info.bytesPerRow, s->info.offset,
		    s->info.allocSize);
	}
}

/*
 * A span of a layer's destination on the display, `at` and `length` long, as a span of the panel, [*p0, *p1). Worked out in
 * 64 bits, and a span more than 2^30 pixels off is not drawn: what is worked out from it (x - px0, px1 - px0) stays within
 * 32 bits, where a span of the client's numbers wrapped round onto the panel in 32 bits would read past the layer's rows
 * (fb_filter=0) when the panel is larger than the display (fbscale=). Whether there is a span at all.
 */
static bool
panelSpan(int32_t at, int32_t length, uint32_t display, uint32_t panel, int32_t * p0, int32_t * p1)
{
	return fb_video_span(at, length, display, panel, p0, p1);      /* (iokit/fb_video.h: the arithmetic, host-tested) */
}

/*
 * fb_yuv: a rectangle of a two-plane YCbCr surface ('420f' full range, '420v' video range: luma, then interleaved
 * Cb Cr at half size each way) on the screen, by nearest neighbour, on this thread, BT.601 as CoreVideo's camera
 * buffers say. Where the layer's numbers do not make sense nothing is drawn. Whether it drew anything.
 */
bool
IOMobileFramebuffer::drawYUV(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	const struct minisurf_plane * luma = &s->planes[0], * chroma = &s->planes[1];
	const uint8_t * base = s->pixels();
	const bool video = s->info.pixelFormat == FOURCC('4', '2', '0', 'v');
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1;

	if (base == NULL || s->info.planeCount != 2 || luma->width == 0 || luma->height == 0 || chroma->width == 0 ||
	    chroma->height == 0) {
		return false;
	}
	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) luma->width;
		sh = (int32_t) luma->height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	{
		static unsigned told;

		if (told < 3) {
			told++;
			IOLog("MiniIOMobileFramebuffer: fb_yuv: surface %u '%c%c%c%c' %ux%u row %u, planes: %ux%u row %u at %u, %ux%u row %u at "
			    "%u (%u bytes an element); from %d,%d %dx%d to %d,%d %dx%d\n", s->sid, (int) (s->info.pixelFormat >> 24 & 0xff),
			    (int) (s->info.pixelFormat >> 16 & 0xff), (int) (s->info.pixelFormat >> 8 & 0xff), (int) (s->info.pixelFormat & 0xff),
			    s->info.width, s->info.height, s->info.bytesPerRow, luma->width, luma->height, luma->bytesPerRow, luma->offset,
			    chroma->width, chroma->height, chroma->bytesPerRow, chroma->offset, chroma->bytesPerElement, sx, sy, sw, sh, dx, dy,
			    dw, dh);
		}
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > luma->width || (uint32_t) (sy + sh) > luma->height) {
		return false;
	}
	/* (the luma rows read, and the chroma rows -- half as many, the last one again past its height -- in the surface's memory) */
	{
		uint64_t chroma_row = MIN((uint32_t) (sy + sh - 1) / 2, chroma->height - 1);
		uint64_t chroma_bytes = (uint64_t) MIN((uint32_t) (sx + sw - 1) / 2, chroma->width - 1) * 2 + 2;

		if (!s->holds(luma->offset + (uint64_t) (sy + sh - 1) * luma->bytesPerRow, (uint64_t) (sx + sw)) ||
		    !s->holds(chroma->offset + chroma_row * chroma->bytesPerRow, chroma_bytes)) {
			outside(s, "a YCbCr layer");
			return false;
		}
	}
	if (!panelSpan(dx, dw, fWidth, fPanelWidth, &px0, &px1) || !panelSpan(dy, dh, fHeight, fPanelHeight, &py0, &py1)) {
		return false;
	}
	for (int32_t y = py0 > 0 ? py0 : 0; y < py1 && (uint32_t) y < fPanelHeight; y++) {
		const int32_t row = sy + (int32_t) ((int64_t) (y - py0) * sh / (py1 - py0));
		const uint8_t * yl = base + luma->offset + (size_t) row * luma->bytesPerRow;
		const uint8_t * cl = base + chroma->offset + (size_t) (row / 2 < (int32_t) chroma->height ? row / 2 :
		    (int32_t) chroma->height - 1) * chroma->bytesPerRow;
		uint32_t * to = (uint32_t *) ((fBackBuffer ? fBackBuffer : fBase) + (size_t) y * fRowBytes);

		for (int32_t x = px0 > 0 ? px0 : 0; x < px1 && (uint32_t) x < fPanelWidth; x++) {
			const int32_t column = sx + (int32_t) ((int64_t) (x - px0) * sw / (px1 - px0));
			const int32_t c2 = (column / 2 < (int32_t) chroma->width ? column / 2 : (int32_t) chroma->width - 1) * 2;
			int32_t yv = yl[column], cb = cl[c2] - 128, cr = cl[c2 + 1] - 128;
			int32_t r, g, b;

			if (video) {
				yv = (yv - 16) * 298 >> 8;
				cb = cb * 255 / 224;
				cr = cr * 255 / 224;
			}
			r = yv + (359 * cr >> 8);
			g = yv - ((88 * cb + 183 * cr) >> 8);
			b = yv + (454 * cb >> 8);
			r = r < 0 ? 0 : r > 255 ? 255 : r;
			g = g < 0 ? 0 : g > 255 ? 255 : g;
			b = b < 0 ? 0 : b > 255 ? 255 : b;
			to[x] = 0xff000000u | (uint32_t) r << 16 | (uint32_t) g << 8 | (uint32_t) b;
		}
	}
	return true;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1, cy0, cy1;
	bool filter = gFilter != 0;
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* (the rows read are in the surface's memory: its last row's last pixel, four bytes a pixel, is) */
	if (!s->holds((uint64_t) (sy + sh - 1) * s->info.bytesPerRow, (uint64_t) (sx + sw) * 4)) {
		outside(s, "a layer");
		return;
	}
	/* the rectangle on the panel, and the part of it that is on the panel: none, nothing is drawn */
	if (!panelSpan(dx, dw, fWidth, fPanelWidth, &px0, &px1) || !panelSpan(dy, dh, fHeight, fPanelHeight, &py0, &py1)) {
		return;
	}
	/*
	 * (a layer wholly left or right of the panel has no columns, cx1 <= cx0: drawRows() would blend its rows from
	 * fColumn[cx0] to fColumn[cx1 - 1], read outside fColumn or left there by another layer -- past the surface's rows
	 * and blendRow both. One above or below the panel has no rows; of a tall one only those on the panel are gone through.)
	 */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = px1 > (int32_t) fPanelWidth ? (int32_t) fPanelWidth : px1;
	cy0 = py0 < 0 ? 0 : py0;
	cy1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	if (cx1 <= cx0 || cy1 <= cy0) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			if (fHelperBlend[i] == NULL && fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
		}
		if (fBlendRow == NULL) {
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	/*
	 * (zeroed first: a helper picks its work by the fields of the ring copy and the clean, cleanBytes before anything,
	 * and this job never set them -- stack garbage there would have a helper 'dc cvac' or copy at a wild address)
	 */
	bzero(&job, sizeof(job));
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.cy0 = cy0;
	job.cy1 = cy1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.target = fScanTarget;
	job.over = fOver;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, cy0, cy1, fBlendRow);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	drawShare(&job, 0, fBlendRow);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	/*
	 * (the pauses after "pauses": the longest of them, and those that began while a finger was down or within
	 * 500 ms of a touch -- the user saw those -- the longest of these, how many had a RESPONSE over 250 ms (each has
	 * its "freeze:" line) and how many with a finger down. The response is the time from the first touch sample in the
	 * pause to the frame that ended it; the time before that touch is idle (the screen was still, nothing was asked of
	 * it) and is not a freeze: "idle N ms, longest response M ms" after the parenthesis tell the touched pauses' idle
	 * time summed and the longest response. A window of pauses alone is told too.)
	 */
	if (total != 0 || fFramePauses != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses; longest pause %u ms; "
		    "%u pauses while touching (longest %u ms, %u freezes over %u ms, %u with a finger down); "
		    "touched pauses: idle before the touch %u ms in all, longest response %u ms\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses, fFramePauseLongest, fFrameTouched,
		    fFrameTouchedLongest, fFrameFreezes, FRAME_FREEZE, fFrameDown, fFrameIdleMs, fFrameRespLongest);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
	fFramePauseLongest = fFrameTouched = fFrameTouchedLongest = fFrameFreezes = fFrameDown = 0;
	fFrameIdleMs = fFrameRespLongest = 0;
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	hakios_cpufreq_hint();
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting + fSwapsDeferred >= swapQueue();
	uint64_t heldFrom = fSwapsWaiting + fSwapsDeferred >= swapQueue() ? mach_absolute_time() : 0;
	while (fSwapsWaiting + fSwapsDeferred >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting + fSwapsDeferred >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	if (heldFrom != 0) {
		fStatHeldTime += mach_absolute_time() - heldFrom;
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	uint64_t took = mach_absolute_time() - now;

	fStatCalls++;
	fStatCallTime += took;
	fStatCallMax = took > fStatCallMax ? took : fStatCallMax;
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS];
	bool bound = false;

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		if (!bound) {
			bound = true;           /* (at the first frame: every core is up by then) */
			bindDrawer(0, "the presenter");
		}
		show(swap, surfaces);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/*
 * fb_scanout: the swap's surface onto the panel without a copy. True: the display block is fetching it (the frame is on the
 * panel at the next refresh and all of the frame is done as far as this driver is concerned); false: the caller copies the frame
 * as ever (the pipe is back on the loader's framebuffer first if it was on a surface).
 */
static void
scanoutRelease(void)
{
	MiniIOSurface * held[2] = { gScanoutHeld, gScanoutPrev };

	gScanoutHeld = gScanoutPrev = NULL;
	for (unsigned i = 0; i < 2; i++) {
		if (held[i] != NULL) {
			MiniIOSurfaceKernelUse(held[i], -1);
			MiniIOSurfaceDrop(held[i]);
		}
	}
	SCANOUT_WAKE();
}

/*
 * With gScanoutLock. The surface before the last flip may be let go. Ring 0: when the flush is seen taken over. Ring 2: at the first refresh
 * interrupt after that was seen -- one whole refresh later, so that the panel cannot still be scanning it when the window server gets it back
 * (the taking over is at a refresh's start, the interrupt a line after it; a flip seen taken over at its own interrupt waits for the next).
 * Without the interrupt, 17 ms after it was seen.
 */
static bool
scanoutReleasable(void)
{
	uint64_t now = mach_absolute_time(), te;

	if (!hakios_display_scanout_latched()) {
		gScanoutLatchSeenAt = 0;
		return false;
	}
	if (gScanoutRing != 2 || gScanoutRelease != 2) {
		return true;
	}
	te = hakios_display_te_irqs();
	if (gScanoutLatchSeenAt == 0) {
		gScanoutLatchSeenAt = now;
		gScanoutLatchTe = te;
	}
	return te != 0 ? te > gScanoutLatchTe : now - gScanoutLatchSeenAt >= usToAbs(17000);
}

/*
 * Is a surface one the display may still fetch (fb_scanout=2, ring 2)? 1: the latest flip's (on the panel, or about to be); 2: the
 * one before it, not let go yet (scanoutLetGo). For the GPU's driver (BoardGPU submit): nothing kept the window server from drawing
 * its next frame into a surface the panel still showed -- the use count, which it does not heed, aside. Read without the lock: a
 * look, the pointers compared and never used.
 */
extern "C" int
MiniIOMobileFramebufferScanoutHolds(const MiniIOSurface * s)
{
	if (s == NULL) {
		return 0;
	}
	if (__atomic_load_n(&gScanoutHeld, __ATOMIC_ACQUIRE) == s) {
		return 1;
	}
	return __atomic_load_n(&gScanoutPrev, __ATOMIC_ACQUIRE) == s ? 2 : 0;
}

/* How long ago (us) the latest flip was kicked, for the GPU driver's lines about a submission drawing into a held surface */
extern "C" uint64_t
MiniIOMobileFramebufferSinceFlipUs(void)
{
	uint64_t at = __atomic_load_n(&gScanoutKickAt, __ATOMIC_ACQUIRE), ns;

	if (at == 0) {
		return 0;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - at, &ns);
	return ns / 1000;
}

/* With gScanoutLock: the display has taken the last flip over, so nothing fetches the surface before it any more: let it go. */
static void
scanoutLetGo(void)
{
	if (gScanoutPrev != NULL && scanoutReleasable()) {
		MiniIOSurface * previous = gScanoutPrev;

		gScanoutPrev = NULL;
		MiniIOSurfaceKernelUse(previous, -1);
		MiniIOSurfaceDrop(previous);
		SCANOUT_WAKE();
	}
}

/*
 * fb_swapwait=2: swap K is done when every swap before it has latched (its flip taken over), not when K itself has: the surface K replaced
 * is let go then, which is all CoreAnimation needs (can_update_ waits for the swap before the one it draws, 1 ms of budget in all, and
 * skips the tick when it is not done). With the lock: how many swaps before id are still on their way to the panel.
 */
unsigned
IOMobileFramebuffer::swapsBefore(uint32_t id)
{
	unsigned n = 0;

	for (unsigned i = 0; i < fSwapsDeferred + fSwapsWaiting; i++) {
		unsigned slot = (fSwapFirst + SWAP_QUEUE - fSwapsDeferred + i) % SWAP_QUEUE;

		n += (int32_t) (swapWord(fSwap[slot], SWAP_ID) - id) < 0;
	}
	return n;
}

/* fb_swapwait=1: SwapWait(id): until swap id is done. Nothing in flight, or an id never begun: done. */
void
IOMobileFramebuffer::swapWaitFor(uint32_t id)
{
	AbsoluteTime deadline;

	clock_interval_to_deadline(SWAPWAIT_MS, kMillisecondScale, &deadline);
	IOLockLock(fSwapLock);
	while ((int32_t) (id - fSwapID) <= 0 && (gSwapWait >= 2 ? swapsBefore(id) != 0 :
	    ((int32_t) (id - fSwapDone) > 0 && fSwapsWaiting + fSwapsDeferred != 0))) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::scanoutComplete(void)
{
	IOLockLock(fSwapLock);
	if (fSwapsDeferred != 0) {
		/* (the oldest one deferred: the slots before fSwapFirst, still as they were put there) */
		uint32_t id = swapWord(fSwap[(fSwapFirst + SWAP_QUEUE - fSwapsDeferred) % SWAP_QUEUE], SWAP_ID);

		fSwapDone = fSwapDone < id ? id : fSwapDone;
		fSwapsDeferred--;
	}
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
}

/* The refresh interrupt saw a flip taken over (interrupt context): the thread call looks at what can be let go. */
static void
scanoutOnLatch(void)
{
	if (gScanoutCall != NULL) {
		thread_call_enter(gScanoutCall);
	}
}

static void
scanoutTimer(thread_call_param_t unused0 __unused, thread_call_param_t unused1 __unused)
{
	bool again;
	IOMobileFramebuffer * complete = NULL;

	IOLockLock(gScanoutLock);
	if (gScanoutPrev != NULL && scanoutReleasable()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - gScanoutKickAt, &ns);
		gScanoutReleaseSum += ns;
		gScanoutReleaseN++;
		gScanoutReleaseMax = ns > gScanoutReleaseMax ? ns : gScanoutReleaseMax;
	}
	scanoutLetGo();
	if (gScanoutDeferred != 0) {
		bool late = mach_absolute_time() - gScanoutDeferredAt >= usToAbs(34000);   /* (two refreshes: never wait longer for a latch) */

		if (hakios_display_scanout_latched() || gScanoutGaveUp || late) {
			gScanoutTimedOut += late && !hakios_display_scanout_latched() && !gScanoutGaveUp;
			gScanoutDeferred--;
			gScanoutDeferredAt = mach_absolute_time();      /* (the next one's time counts from now) */
			complete = gScanoutDeferredFb;
		}
	}
	again = gScanoutPrev != NULL || gScanoutDeferred != 0;
	IOLockUnlock(gScanoutLock);
	if (complete != NULL) {
		complete->scanoutComplete();
		/* (a second one deferred, with the flip after the first latched already: the next call of this finds it) */
		IOLockLock(gScanoutLock);
		again = again || gScanoutDeferred != 0;
		IOLockUnlock(gScanoutLock);
	}
	if (again) {
		AbsoluteTime deadline;

		clock_interval_to_deadline(2, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gScanoutCall, deadline);
	}
}

static void
scanoutWhy(unsigned why, const char * what, uint32_t sid)
{
	if (why < 9 && gScanoutWhy[why]++ < 2) {
		IOLog("MiniIOMobileFramebuffer: fb_scanout: surface %u is copied: %s\n", sid, what);
	}
}

/* The ring: three contiguous buffers below 4 GB, the display's SMMU context mapping them to themselves. Once; false: not to be had. */
static bool
scanoutRingMake(uint32_t bytes)
{
	if (gScanoutRingMemory[0] != NULL && gScanoutRingBytes == bytes) {
		return true;
	}
	if (gScanoutRingFailed || gScanoutRingMemory[0] != NULL) {
		return false;
	}
	gScanoutRingFailed = true;
	for (unsigned i = 0; i < SCANOUT_RING; i++) {
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0xfffff000ULL);
		IOByteCount length = 0;
		addr64_t phys = memory != NULL ? memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;

		if (memory == NULL || phys == 0 || length < bytes || phys + bytes > (1ULL << 32) || !hakios_display_scanout_reaches(phys, bytes)) {
			IOLog("MiniIOMobileFramebuffer: fb_scanout: ring buffer %u of %u bytes: %s\n", i, bytes,
			    memory == NULL ? "no contiguous memory below 4 GB" : phys == 0 ? "no address" : "not mapped to itself by the display's SMMU context");
			OSSafeReleaseNULL(memory);
			for (unsigned j = 0; j < i; j++) {
				OSSafeReleaseNULL(gScanoutRingMemory[j]);
			}
			return false;
		}
		bzero(memory->getBytesNoCopy(), bytes);
		gScanoutRingMemory[i] = memory;
		gScanoutRingAddress[i] = (uint32_t) phys;
	}
	gScanoutRingBytes = bytes;
	gScanoutRingFailed = false;
	IOLog("MiniIOMobileFramebuffer: fb_scanout: ring of %u buffers of %u bytes at %#x %#x %#x\n", SCANOUT_RING, bytes,
	    gScanoutRingAddress[0], gScanoutRingAddress[1], gScanoutRingAddress[2]);
	return true;
}

/* fb_video_pipe: the display's video layer is asked for once (adreno.c: its registers are saved then); false: it is not there */
static bool
videoOpened(void)
{
	if (!gVideoAsked) {
		gVideoAsked = true;
		gVideoOpened = hakios_display_video_open();
		if (!gVideoOpened) {
			IOLog("MiniIOMobileFramebuffer: fb_video_pipe=1: the display's video layer is not taken: videos are drawn by the CPU\n");
		}
	}
	return gVideoOpened;
}

/*
 * fb_video_pipe: the video slots, FB_VIDEO_RING buffers of the largest part (FB_VIDEO_MAX_W x FB_VIDEO_MAX_H, NV12) below 4 GB and mapped to
 * themselves by the display's SMMU context, as the scan-out ring is. Once, at start; false: not to be had (and not tried again).
 */
static bool
videoMake(void)
{
	const uint32_t bytes = fb_video_layout_of(FB_VIDEO_MAX_W, FB_VIDEO_MAX_H).bytes;

	if (gVideoMemory[0] != NULL) {
		return true;
	}
	if (gVideoFailed) {
		return false;
	}
	gVideoFailed = true;
	for (unsigned i = 0; i < FB_VIDEO_RING; i++) {
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0xfffff000ULL);
		IOByteCount length = 0;
		addr64_t phys = memory != NULL ? memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone) : 0;

		if (memory == NULL || phys == 0 || length < bytes || phys + bytes > (1ULL << 32) || !hakios_display_scanout_reaches(phys, bytes)) {
			IOLog("MiniIOMobileFramebuffer: fb_video_pipe: video slot %u of %u bytes: %s\n", i, bytes,
			    memory == NULL ? "no contiguous memory below 4 GB" : phys == 0 ? "no address" : "not mapped to itself by the display's SMMU context");
			OSSafeReleaseNULL(memory);
			for (unsigned j = 0; j < i; j++) {
				OSSafeReleaseNULL(gVideoMemory[j]);
			}
			return false;
		}
		bzero(memory->getBytesNoCopy(), bytes);
		gVideoMemory[i] = memory;
		gVideoAddress[i] = (uint32_t) phys;
	}
	gVideoFailed = false;
	IOLog("MiniIOMobileFramebuffer: fb_video_pipe: %u video slots of %u bytes at %#x %#x %#x\n", FB_VIDEO_RING, bytes,
	    gVideoAddress[0], gVideoAddress[1], gVideoAddress[2]);
	return true;
}

static bool
videoInSwap(MiniIOSurface ** surfaces)
{
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && surfaces[layer]->info.planeCount == 2) {
			return true;
		}
	}
	return false;
}

/*
 * fb_video_pipe: the layers of a swap with a video in it, for the display to show it: exactly one video (8-bit NV12, video range, planes
 * 4:2:0) whose part fits a slot and whose scale the pipe takes, and exactly one surface of 4 bytes a pixel on top of it, and no other layer;
 * zero copy (fb_scanout=2, ring 2), the pipe open and a slot to be had. Returns the surface on top (scanoutFrame checks it as it checks any
 * surface of the display), or NULL with why, and vwhy the reason (kVideoWhy...): the frame is then copied as before.
 */
MiniIOSurface *
IOMobileFramebuffer::scanoutVideoGate(const uint8_t * swap, MiniIOSurface ** surfaces, struct videoPick * pick, const char ** why, unsigned * vwhy)
{
	unsigned videos = 0, tops = 0, vr = kVideoWhyLayers;
	const char * fail = NULL;

	pick->video = NULL;
	pick->layer = pick->ui = 0;
	for (unsigned layer = 0; fail == NULL && layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * t = surfaces[layer];

		if (swapWord(swap, SWAP_SURFACE(layer)) == 0) {
			continue;
		}
		if (t == NULL) {
			fail = "a layer's surface is missing";
		} else if (t->info.planeCount == 2) {
			videos++;
			pick->video = t;
			pick->layer = layer;
		} else if (t->info.planeCount == 0 && t->info.bytesPerElement == 4) {
			tops++;
			pick->ui = layer;
		} else {
			fail = "another layer";
		}
	}
	if (fail == NULL && videos != 1) {
		fail = videos > 1 ? "two videos in one swap" : "no video";
		vr = videos > 1 ? kVideoWhyTwo : kVideoWhyLayers;
	}
	if (fail == NULL && tops != 1) {
		fail = "no surface on top of the video";
		vr = kVideoWhyUI;
	}
	const minisurf_plane * luma = fail == NULL ? &pick->video->planes[0] : NULL, * chroma = fail == NULL ? &pick->video->planes[1] : NULL;

	if (fail == NULL && pick->video->info.pixelFormat == FOURCC('4', '2', '0', 'f')) {
		fail = "a full-range video (the pipe has no table for it)";
		vr = kVideoWhyFormat;
	} else if (fail == NULL && (pick->video->info.pixelFormat != FOURCC('4', '2', '0', 'v') || luma->width == 0 || luma->height == 0 ||
	    chroma->bytesPerElement != 2 || chroma->width * 2 != luma->width || chroma->height * 2 != luma->height)) {
		fail = "not 8-bit NV12 in video range";
		vr = kVideoWhyFormat;
	}
	if (fail == NULL) {
		int32_t src[4], dst[4], x0, x1, y0, y1;
		struct fb_video_geom g;

		memcpy(src, swap + SWAP_SOURCE(pick->layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(pick->layer), sizeof(dst));
		if (dst[2] <= 0 || dst[3] <= 0) {
			dst[0] = dst[1] = 0;            /* (as drawYUV: the whole display) */
			dst[2] = (int32_t) fWidth;
			dst[3] = (int32_t) fHeight;
		}
		g.width = luma->width;
		g.height = luma->height;
		g.sx = src[0];
		g.sy = src[1];
		g.sw = src[2];
		g.sh = src[3];
		if (!panelSpan(dst[0], dst[2], fWidth, fPanelWidth, &x0, &x1) || !panelSpan(dst[1], dst[3], fHeight, fPanelHeight, &y0, &y1)) {
			fail = "the destination is off the panel";
			vr = kVideoWhyRect;
		} else {
			g.dx = x0;
			g.dw = x1 - x0;
			g.dy = y0;
			g.dh = y1 - y0;
			g.panel_w = fPanelWidth;
			g.panel_h = fPanelHeight;
			if (!fb_video_clip(&g, &pick->clip)) {
				fail = "the part shown is not a scale the pipe takes";
				vr = kVideoWhyRect;
			}
		}
	}
	if (fail == NULL && !fb_video_fits(pick->clip.src_w, pick->clip.src_h)) {
		fail = "the part shown is larger than a slot";
		vr = kVideoWhySize;
	}
	/* (the MDP clock as the firmware left it; 0 when it could not be read: nothing is refused then, and the underrun count says.
	 * The vtotal is the panel timing's: vSync 8, vBack 42, vFront 32 lines below the active area, as the timing above gives them) */
	if (fail == NULL && hakios_display_video_mdp_hz() != 0 &&
	    fb_video_clock_need(pick->clip.dst_w, pick->clip.dst_h, pick->clip.src_h, fHeight + 8 + 42 + 32, refreshHz()) >
	    hakios_display_video_mdp_hz()) {
		fail = "the MDP clock is too slow for the video's scale";
		vr = kVideoWhyRect;
	}
	if (fail == NULL) {
		/* (the rows the copy reads, from the surface's planes: the luma rows, then the chroma rows, each to the part's right edge) */
		const uint32_t sx = pick->clip.src_x, sy = pick->clip.src_y, sw = pick->clip.src_w, sh = pick->clip.src_h;

		if (!pick->video->holds(luma->offset + (uint64_t) sy * luma->bytesPerRow, (uint64_t) (sh - 1) * luma->bytesPerRow + sx + sw) ||
		    !pick->video->holds(chroma->offset + (uint64_t) (sy / 2) * chroma->bytesPerRow,
		    (uint64_t) (sh / 2 - 1) * chroma->bytesPerRow + sx + sw)) {
			outside(pick->video, "a video for the pipe");
			fail = "the video's planes are not in its surface's memory";
			vr = kVideoWhyMemoryOut;
		}
	}
	if (fail == NULL && (gScanout != 2 || gScanoutRing != 2)) {
		fail = "not zero copy (fb_scanout=2 and fb_scanout_ring=2)";
		vr = kVideoWhyScanout;
	}
	if (fail == NULL && !videoOpened()) {
		fail = "the pipe's video layer is not open";
		vr = kVideoWhyPipe;
	}
	if (fail == NULL && !videoMake()) {
		fail = "no video slots below 4 GB";
		vr = kVideoWhyMemory;
	}
	if (fail != NULL) {
		*why = fail;
		*vwhy = vr;
		return NULL;
	}
	fb_video_steps(pick->clip.src_w, pick->clip.src_h, pick->clip.dst_w, pick->clip.dst_h, pick->plan.step);
	pick->plan.src_w = pick->clip.src_w;
	pick->plan.src_h = pick->clip.src_h;
	pick->plan.dst_x = pick->clip.dst_x;
	pick->plan.dst_y = pick->clip.dst_y;
	pick->plan.dst_w = pick->clip.dst_w;
	pick->plan.dst_h = pick->clip.dst_h;
	return surfaces[pick->ui];
}

/*
 * The video's part (pick->clip) out of its two planes into a slot: the luma rows, then the chroma rows, each as wide as the part (so the
 * pipe's pitch is the part's width), and cleaned out of the cache for the display. The planes are read with the surface held in use.
 */
void
IOMobileFramebuffer::videoCopy(MiniIOSurface * v, const struct fb_video_clip * c, uint8_t * to)
{
	const minisurf_plane * luma = &v->planes[0], * chroma = &v->planes[1];
	const uint8_t * base = v->pixels();
	const struct fb_video_layout l = fb_video_layout_of(c->src_w, c->src_h);

	OSIncrementAtomic((volatile SInt32 *) &v->shownReading);
	for (uint32_t r = 0; r < c->src_h; r++) {
		memcpy(to + (size_t) r * c->src_w, base + luma->offset + (size_t) (c->src_y + r) * luma->bytesPerRow + c->src_x, c->src_w);
	}
	for (uint32_t r = 0; r < c->src_h / 2; r++) {
		memcpy(to + l.uv_offset + (size_t) r * c->src_w, base + chroma->offset + (size_t) (c->src_y / 2 + r) * chroma->bytesPerRow + c->src_x,
		    c->src_w);
	}
	OSDecrementAtomic((volatile SInt32 *) &v->shownReading);
	SCANOUT_WAKE();
	cleanCopy(to, l.bytes);
}

/* The bytes of a surface's memory the display reads: its rows, or for a compressed surface the pixels and their flag plane */
static uint64_t
scanoutSpan(const MiniIOSurface * s)
{
	return s->compressed ? (uint64_t) s->ubwc.total : (uint64_t) s->info.bytesPerRow * s->info.height;
}

/* The display's registers for a compressed surface (fb_ubwc_plan), as offset, value pairs; 0 for a linear one */
static unsigned
scanoutPlan(const MiniIOSurface * s, uint32_t * pairs)
{
	struct fb_ubwc_write w[FB_UBWC_WRITES];
	uint32_t format, opmode;
	unsigned n;

	if (!s->compressed) {
		return 0;
	}
	hakios_display_scanout_firmware(&format, &opmode);
	n = fb_ubwc_plan(&s->ubwc, s->scanoutAddr, format, opmode, true, gUbwcSwizzle, w);
	for (unsigned i = 0; i < n; i++) {
		pairs[2 * i] = w[i].off;
		pairs[2 * i + 1] = w[i].val;
	}
	return n;
}

/* Whether a swap has a compressed surface in any of its layers: its rows are not pixels, so the frame is never copied */
static bool
swapHasCompressed(MiniIOSurface ** surfaces)
{
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && surfaces[layer]->compressed) {
			return true;
		}
	}
	return false;
}

bool
IOMobileFramebuffer::scanoutFrame(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	MiniIOSurface * s = surfaces[0];
	bool fit = gScanoutReady && !gScanoutGaveUp;
	const char * why = NULL;
	unsigned reason = 0;
	/* fb_video_pipe: a swap with a video in it is gated as a whole (videoGate); the rest of this is the same for both */
	bool video = gVideoPipe != 0 && videoInSwap(surfaces);
	struct videoPick pick;
	unsigned vwhy = kVideoWhyNone;
	uint32_t uiLayer = 0;

	if (!fit) {
		if (video) {
			gVideoWhy[kVideoWhyScanout]++;
		}
		return false;
	}
	if (video) {
		s = scanoutVideoGate(swap, surfaces, &pick, &why, &vwhy);
		uiLayer = pick.ui;
	}
	/* the UI alone on a higher layer (layer 0 cleared, as around a video): that surface is the picture */
	for (unsigned layer = 1; !video && s == NULL && swapWord(swap, SWAP_SURFACE(0)) == 0 && layer < SWAP_LAYERS; layer++) {
		s = surfaces[layer];
		uiLayer = s != NULL ? layer : 0;
	}
	if (!video && (s == NULL || (swapWord(swap, SWAP_LAYERS_SET) & (1u << uiLayer)) == 0)) {
		why = "no surface in the bottom layer";
		reason = 0;
	}
	for (unsigned layer = 0; !video && why == NULL && layer < SWAP_LAYERS; layer++) {
		if (layer != uiLayer && (surfaces[layer] != NULL || swapWord(swap, SWAP_SURFACE(layer)) != 0)) {
			why = "another layer";
			reason = 1;
		}
	}
	if (why == NULL && s != NULL && s->compressed && gScanoutRing == 1) {
		why = "a compressed surface is not copied (fb_scanout_ring=1)";
		reason = 8;
	}
	if (why == NULL && (fBackBuffer != NULL || hakios_backlight_dim() < 256)) {
		why = "the panel's light is made here or there is a backbuffer";
		reason = 2;
	}
	if (why == NULL) {
		int32_t src[4], dst[4];

		memcpy(src, swap + SWAP_SOURCE(uiLayer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(uiLayer), sizeof(dst));
		if (s->info.width != fWidth || s->info.height != fHeight || s->info.bytesPerElement != 4 || s->info.planeCount != 0 ||
		    !s->holds(0, scanoutSpan(s))) {
			why = "not a plain surface of the display's size";
			reason = 3;
		} else if (((src[2] > 0 && src[3] > 0 && (src[0] != 0 || src[1] != 0 || src[2] != (int32_t) fWidth ||
		    src[3] != (int32_t) fHeight)) || (dst[2] > 0 && dst[3] > 0 && (dst[0] != 0 || dst[1] != 0 ||
		    dst[2] != (int32_t) fWidth || dst[3] != (int32_t) fHeight)))) {
			why = "not the whole surface onto the whole display";
			reason = 4;
		} else if (gScanoutRing == 1) {
			/* (the surface is only read, by the processor: any memory will do) */
		} else if (s->scanoutAddr == 0) {
			why = "its memory is not in one piece below 4 GB";
			reason = 5;
		} else if (s->scanoutState == 0) {
			s->scanoutState = hakios_display_scanout_reaches(s->scanoutAddr, scanoutSpan(s)) ? 1 : 2;
			IOLog("MiniIOMobileFramebuffer: fb_scanout: surface %u at %#x (%u bytes a row, %ux%u): %s\n", s->sid, s->scanoutAddr,
			    s->info.bytesPerRow, s->info.width, s->info.height,
			    s->scanoutState == 1 ? "the display's SMMU context maps it to itself" : "NOT mapped to itself by the display's SMMU context");
		}
		if (why == NULL && gScanoutRing != 1 && s->scanoutState != 1) {
			why = "the display's SMMU context does not map it to itself";
			reason = 6;
		}
	}
	IOLockLock(gScanoutLock);
	if (why != NULL) {
		if (gScanoutRestoreLate != 0 && gScanoutHeld != NULL && !gScanoutRingOn) {
			gScanoutRestorePending = true;          /* (done in show() once this frame is copied: scanoutRestoreLate) */
			gScanoutRestoreWhy = why;
		} else if (gScanoutHeld != NULL || gScanoutRingOn) {
			hakios_display_scanout_restore();
			gScanoutRingOn = false;
			scanoutRelease();
			IOLog("MiniIOMobileFramebuffer: fb_scanout: back to copying (%s)\n", why);
		}
		IOLockUnlock(gScanoutLock);
		if (video) {
			if (vwhy == kVideoWhyNone) {
				vwhy = reason == 2 ? kVideoWhyScanout : kVideoWhyUI;     /* (the common checks: the light or a backbuffer, else the surface) */
			}
			gVideoWhy[vwhy]++;
			if (gVideoLogged[vwhy]++ < 2) {
				IOLog("MiniIOMobileFramebuffer: fb_video_pipe: a video frame is copied: %s\n", why);
			}
		} else {
			scanoutWhy(reason, why, s != NULL ? s->sid : 0);
		}
		gScanoutCopied++;
		return false;
	}
	gScanoutLayer = uiLayer;                /* (the surface on the panel, for record() and the log: show() reads it) */
	if (gScanoutRing == 1) {
		uint32_t bytes = s->info.bytesPerRow * s->info.height;
		unsigned k = gScanoutRingNext;
		uint64_t began = mach_absolute_time();

		if (!scanoutRingMake(bytes)) {
			if (gScanoutRingOn) {
				hakios_display_scanout_restore();
				gScanoutRingOn = false;
			}
			IOLockUnlock(gScanoutLock);
			scanoutWhy(7, "no ring of buffers for the display", s->sid);
			gScanoutCopied++;
			return false;
		}
		/* the picture into buffer k (neither fetched nor flipping, see fb_scanout_ring), out of the cache for the display */
		ringCopy((uint8_t *) gScanoutRingMemory[k]->getBytesNoCopy(), s->pixels(), bytes);
		began = mach_absolute_time() - began;
		gScanoutCopyTime += began;
		gScanoutCopyMax = began > gScanoutCopyMax ? began : gScanoutCopyMax;
		gScanoutRingNext = (k + 1) % SCANOUT_RING;
		gScanoutFlipK = k;
		gScanoutStride = s->info.bytesPerRow;
		gScanoutW = s->info.width;
		gScanoutH = s->info.height;
		gScanoutRingOn = true;
		if (!fGraphics) {
			fGraphics = true;
			PE_initialize_console(NULL, kPEGraphicsMode);
			PE_initialize_console(NULL, kPEReleaseScreen);
		}
		IOLockUnlock(gScanoutLock);
		gScanoutFrames++;
		if (!gScanoutLate) {
			scanoutFlip();          /* (the swap is completed after it) */
		}
		return true;
	}
	/*
	 * what the processor has drawn into the surface is in memory before the display reads it there (fb_scanout_clean: not again for a surface no
	 * write lock has touched since it was cleaned, and the clean shared out with the helpers)
	 */
	if (!s->compressed) {               /* (a compressed surface is drawn by the GPU, in UBWC: there is no CPU picture to clean) */
		const uint8_t * base = s->pixels();
		size_t bytes = (size_t) s->info.bytesPerRow * s->info.height;
		uint64_t cleanBegan = mach_absolute_time();

		if (!gScanoutClean) {
			for (uintptr_t line = (uintptr_t) base & ~(uintptr_t) 63; line < (uintptr_t) base + bytes; line += 64) {
				__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
			}
			__asm__ volatile ("dsb sy" ::: "memory");
		} else {
			uint32_t seed = s->shared()->seed;      /* (read before the clean: a write lock after it moves it again) */
			unsigned slot = SCANOUT_CLEAN_SLOTS;
			bool skip = false;

			for (unsigned i = 0; i < SCANOUT_CLEAN_SLOTS; i++) {
				if (gScanoutCleaned[i].valid && gScanoutCleaned[i].surface == s && gScanoutCleaned[i].sid == s->sid) {
					slot = i;
					break;
				}
			}
			if (slot == SCANOUT_CLEAN_SLOTS) {
				slot = gScanoutCleanNext++ % SCANOUT_CLEAN_SLOTS;
				gScanoutCleaned[slot].surface = s;
				gScanoutCleaned[slot].sid = s->sid;
				gScanoutCleaned[slot].valid = false;
			} else if (gScanoutCleaned[slot].valid && gScanoutCleaned[slot].seed == seed && gScanoutCleaned[slot].since < SCANOUT_CLEAN_EVERY) {
				skip = true;
			}
			if (skip) {
				gScanoutCleaned[slot].since++;
				gScanoutCleanSkipped++;
			} else {
				cleanCopy(base, bytes);
				gScanoutCleaned[slot].seed = seed;
				gScanoutCleaned[slot].since = 0;
				gScanoutCleaned[slot].valid = true;
				gScanoutCleanDone++;
			}
		}
		cleanBegan = mach_absolute_time() - cleanBegan;
		gScanoutCleanTime += cleanBegan;
		gScanoutCleanMax = cleanBegan > gScanoutCleanMax ? cleanBegan : gScanoutCleanMax;
	}
	/* the flip before this one has latched (or is waited for, here, before the pipe's registers are written) */
	uint64_t waitBegan = mach_absolute_time();
	bool latched = hakios_display_scanout_latched();
	bool settled;

	if (latched) {
		gScanoutSettled++;
	} else {
		gScanoutWaits++;
	}
	/* (a flip not yet taken over is waited for here: settled once that wait succeeds, dropped only when it times out) */
	settled = hakios_display_scanout_settle();
	waitBegan = mach_absolute_time() - waitBegan;
	gScanoutWaited += waitBegan;
	gScanoutWaitedMax = waitBegan > gScanoutWaitedMax ? waitBegan : gScanoutWaitedMax;
	scanoutLetGo();
	if (!settled) {
		/*
		 * The flip before has not been taken over: nothing is torn down for that. This frame is dropped -- its swap completes without it
		 * being shown, as a display does when frames come faster than it refreshes -- and the next one flips. Only 10 in a row mean
		 * the pipe is stuck (then as any failure below).
		 */
		static uint32_t reported;

		gScanoutFails++;
		if (gScanoutFails < SCANOUT_FAILS_MAX) {
			if (reported++ < 5) {
				IOLog("MiniIOMobileFramebuffer: fb_scanout: the flip before surface %u is not taken over yet: this frame is dropped (%u in a row)\n",
				    s->sid, gScanoutFails);
			}
			gScanoutDropped++;
			IOLockUnlock(gScanoutLock);
			return true;
		}
	}
	/*
	 * fb_video_pipe: once the flip before has latched (settled) the video is copied into the next slot and staged on vig1, which the
	 * flush below takes over with the surface; a frame without a video takes the one before away with the same flush (adreno.c).
	 */
	unsigned slot = gVideoNext;
	bool staged = true;

	if (gVideoPipe != 0 && settled) {
		if (video) {
			videoCopy(pick.video, &pick.clip, (uint8_t *) gVideoMemory[slot]->getBytesNoCopy());
			pick.plan.luma = gVideoAddress[slot];
			pick.plan.chroma = gVideoAddress[slot] + fb_video_layout_of(pick.clip.src_w, pick.clip.src_h).uv_offset;
			staged = hakios_display_video_stage(&pick.plan);
			gVideoLayer = pick.layer;
		} else if ((swapWord(swap, SWAP_LAYERS_SET) & (1u << gVideoLayer)) == 0) {
			gVideoKept++; /* (a layer the swap does not name stays as it is: taking the video away here made it flicker) */
		} else {
			hakios_display_video_stage(NULL);
		}
	}
	uint64_t showBegan = mach_absolute_time();
	uint32_t plan[2 * FB_UBWC_WRITES];
	unsigned nplan = scanoutPlan(s, plan);
	bool shown = settled && staged && hakios_display_scanout_show(s->scanoutAddr, s->info.bytesPerRow, s->info.width, s->info.height,
	    gScanoutAsync == 0, plan, nplan);

	showBegan = mach_absolute_time() - showBegan;
	gScanoutShowTime += showBegan;
	gScanoutShowMax = showBegan > gScanoutShowMax ? showBegan : gScanoutShowMax;
	if (!shown) {
		/* a miss is not for good: the pipe goes back to the firmware's picture, this frame is copied, the next tries again */
		const char * reason = hakios_display_scanout_why();

		if (video) {
			gVideoWhy[kVideoWhyPipe]++;
		}
		gScanoutFails++;
		scanoutRelease();
		hakios_display_scanout_restore();
		hakios_display_scanout_rearm();
		IOLog("MiniIOMobileFramebuffer: fb_scanout: the display did not take a frame (settled %d, surface %u at %#x stride %u: %s), "
		    "miss %u of %u in a row: this frame is copied\n", settled, s->sid, s->scanoutAddr, s->info.bytesPerRow, reason, gScanoutFails,
		    SCANOUT_FAILS_MAX);
		if (gScanoutFails >= SCANOUT_FAILS_MAX) {
			gScanoutFails = 0;
			if (s->compressed) {
				/* (no give-up for a compressed surface: the next compressed frame tries the pipe again, the frames in between are dropped) */
				static uint32_t ubwcRetries;

				if (ubwcRetries++ < 4) {
					IOLog("MiniIOMobileFramebuffer: fb_ubwc: the display missed %u frames in a row: the next compressed frame tries again\n",
					    SCANOUT_FAILS_MAX);
				}
			} else if (gScanoutRing == 2) {
				gScanoutRing = 1;               /* (the ring copy, as the default does) */
				hakios_display_scanout_irq_wait(false);
				IOLog("MiniIOMobileFramebuffer: fb_scanout: ring 2 gives up: the ring copy (ring 1) from now on\n");
			} else {
				gScanoutGaveUp = true;
				IOLog("MiniIOMobileFramebuffer: fb_scanout: the display did not take frames: frames are copied from now on\n");
			}
		}
		IOLockUnlock(gScanoutLock);
		return false;
	}
	gScanoutFails = 0;
	if (video) {
		gVideoShown++;
		gVideoNext = (slot + 1) % FB_VIDEO_RING;
		if (gVideoShown <= 3) {
			IOLog("MiniIOMobileFramebuffer: fb_video_pipe: frame %u: video %u '%c%c%c%c' %ux%u, part %u,%u %ux%u shown at %u,%u %ux%u on the panel "
			    "(slot %u at %#x, chroma %#x), surface %u on top\n", gVideoShown - 1, surfaces[pick.layer]->sid,
			    (int) (surfaces[pick.layer]->info.pixelFormat >> 24 & 0xff), (int) (surfaces[pick.layer]->info.pixelFormat >> 16 & 0xff),
			    (int) (surfaces[pick.layer]->info.pixelFormat >> 8 & 0xff), (int) (surfaces[pick.layer]->info.pixelFormat & 0xff),
			    surfaces[pick.layer]->info.width, surfaces[pick.layer]->info.height, pick.clip.src_x, pick.clip.src_y, pick.clip.src_w,
			    pick.clip.src_h, pick.clip.dst_x, pick.clip.dst_y, pick.clip.dst_w, pick.clip.dst_h, slot, gVideoAddress[slot],
			    pick.plan.chroma, s->sid);
		}
	}
	if (!fGraphics) {
		/* the first picture: the kernel's text console must stop drawing over it */
		fGraphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
		PE_initialize_console(NULL, kPEReleaseScreen);
	}
	/*
	 * Held, and in use to the window server, while the display fetches it: this surface from now, the one before it until this one has
	 * latched (then scanoutLetGo(): at once if the flip was waited for, else by the timer or the next flip).
	 */
	uint64_t holdBegan = mach_absolute_time();

	gScanoutKickAt = holdBegan;
	gScanoutLatchSeenAt = 0;
	bool prevDropped = gScanoutPrev != NULL;        /* (a surface not let go before is no longer held by anything: its waiters go on) */

	gScanoutPrev = gScanoutHeld;
	gScanoutHeld = MiniIOSurfaceCopy(s->sid);
	if (gScanoutHeld != NULL) {
		MiniIOSurfaceKernelUse(gScanoutHeld, 1);
	}
	scanoutLetGo();         /* (wakes the waiters if it lets the surface go) */
	if (prevDropped) {
		SCANOUT_WAKE();
	}
	if (gScanoutPrev != NULL) {
		AbsoluteTime deadline;

		clock_interval_to_deadline(10, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gScanoutCall, deadline);
	}
	gScanoutHoldTime += mach_absolute_time() - holdBegan;
	IOLockUnlock(gScanoutLock);
	gScanoutFrames++;
	return true;
}

/*
 * (fb_scanout_ring) the flip to the ring buffer the picture was copied into: after the flip before it has latched, and (fb_scanout_late) after the
 * swap has been completed, so that the window server's next frame is not made to wait for the next refresh (the latch) as well as for the GPU
 * and the copy: with the wait inside the swap, a frame that took a little more than 16.7 ms from its start missed the refresh after it and
 * came out at 33 (logs/150829-run.log: 23 to 46 frames a second with the GPU 50 to 67% busy, 60 where 286 of 301 flips waited ~9.5 ms).
 */
void
IOMobileFramebuffer::scanoutFlip(void)
{
	if (gScanoutLock == NULL) {
		return;
	}
	IOLockLock(gScanoutLock);
	uint32_t k = gScanoutFlipK;

	gScanoutFlipK = ~0u;
	if (k >= SCANOUT_RING || gScanoutGaveUp || gScanoutRingMemory[k] == NULL) {
		IOLockUnlock(gScanoutLock);
		return;
	}
	uint64_t waitBegan = mach_absolute_time();

	if (hakios_display_scanout_latched()) {
		gScanoutSettled++;
	} else {
		gScanoutWaits++;
	}
	bool settled = hakios_display_scanout_settle();

	waitBegan = mach_absolute_time() - waitBegan;
	gScanoutWaited += waitBegan;
	gScanoutWaitedMax = waitBegan > gScanoutWaitedMax ? waitBegan : gScanoutWaitedMax;
	if (!settled || !hakios_display_scanout_show(gScanoutRingAddress[k], gScanoutStride, gScanoutW, gScanoutH, gScanoutAsync == 0, NULL, 0)) {
		gScanoutGaveUp = true;
		gScanoutRingOn = false;
		IOLockUnlock(gScanoutLock);
		IOLog("MiniIOMobileFramebuffer: fb_scanout: the display did not take a frame: frames are copied from now on\n");
		return;
	}
	IOLockUnlock(gScanoutLock);
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, composed, drawn, firstTouch;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	/*
	 * A swap can come before the GPU work that draws its surface has reached the kernel (the render server swaps once its
	 * command buffer is scheduled, and the runtime or Turnip may hand it over later): the surface's last submission is then the one
	 * of its frame two or three swaps ago, long done, and that old picture went on the panel -- the flicker of everything that moves
	 * (still frames are the same picture). A surface whose last submission has not changed since it was last shown is waited for, up
	 * to SWAP_NEW_MS, to be named by a newer one; then for the GPU, as before.
	 */
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		unsigned slot;

		if (s == NULL) {
			continue;
		}
		for (slot = 0; slot < SHOWN_SLOTS && fShown[slot].sid != s->sid; slot++) {
		}
		if (slot < SHOWN_SLOTS && fShown[slot].drawn == s->drawn && s->drawn != 0) {
			uint64_t waited = 0;

			if (gFbEvWait != 0) {
				/* fb_evwait: asleep until the submit path names the surface again (the wait is put down before the look, so no wake is lost) */
				uint64_t limit;

				nanoseconds_to_absolutetime(SWAP_NEW_MS * NSEC_PER_MSEC, &limit);
				limit += mach_absolute_time();
				while (*(volatile uint32_t *) &s->drawn == fShown[slot].drawn) {
					wait_result_t wr;

					assert_wait_deadline((event_t) &hakios_surface_drawn_event, THREAD_UNINT, limit);
					if (*(volatile uint32_t *) &s->drawn != fShown[slot].drawn) {
						clear_wait(current_thread(), THREAD_AWAKENED);
						break;
					}
					wr = thread_block(THREAD_CONTINUE_NULL);
					if (wr == THREAD_TIMED_OUT) {
						break;
					}
				}
			} else if (gFlipSettle != 0) {
				/* flip_settle: polled every 200 us, for the same SWAP_NEW_MS in all */
				uint64_t waitedUs = 0;

				while (s->drawn == fShown[slot].drawn && waitedUs < SWAP_NEW_MS * 1000) {
					delay_for_interval(200, NSEC_PER_USEC);
					waitedUs += 200;
				}
			} else {
				while (s->drawn == fShown[slot].drawn && waited < SWAP_NEW_MS) {
					IOSleep(1);
					waited++;
				}
			}
			fStatStale++;
			if (s->drawn == fShown[slot].drawn) {
				fStatStaleShown++;
			}
		}
		if (slot == SHOWN_SLOTS) {
			slot = fShownNext++ % SHOWN_SLOTS;
			fShown[slot].sid = s->sid;
		}
		fShown[slot].drawn = s->drawn;
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			static unsigned unfinishedReports;

			if (unfinishedReports < 4) {
				unfinishedReports++;
				/* (printf, as the swap lines below: a serial console shows them) */
				printf("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; dropped, the "
				    "frame on the panel stays\n", swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
			}
			fStatWaiting += mach_absolute_time() - began;
			/* nothing of it is read: only its queue slot is given back (the presenter drops its surfaces) */
			IOLockLock(fSwapLock);
			fSwapDone = fSwapDone < swapWord(fSwap[fSwapFirst], SWAP_ID) ? swapWord(fSwap[fSwapFirst], SWAP_ID) : fSwapDone;
			fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
			fSwapsWaiting--;
			fStatLost++;
			IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	if (gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	bool direct = gScanout != 0 && scanoutFrame(swap, surfaces);

	if (!direct && swapHasCompressed(surfaces)) {
		/*
		 * A compressed surface's rows are UBWC, not pixels: a frame the display does not take directly is not copied. Only the swap is
		 * dropped (queue slot given back), as a frame whose GPU work is not done is. The pipe keeps the last surface it took, held, while
		 * it is there: a swap with another layer (or a rotated one) is no reason to put the firmware's picture back on the panel. Nothing
		 * is restored here: a miss has done that already (scanoutFrame), and a copy would not undo UBWC on the pipe.
		 */
		static unsigned droppedLogged;

		IOLockLock(gScanoutLock);
		gScanoutRestorePending = false;
		if (gScanoutHeld == NULL) {
			/* (nothing on the pipe: the firmware's picture is on it already, or was never taken off) */
			hakios_display_scanout_restore();
			gScanoutRingOn = false;
			scanoutRelease();
		}
		IOLockUnlock(gScanoutLock);
		if (droppedLogged++ < 4 || droppedLogged % 256 == 0) {
			IOLog("MiniIOMobileFramebuffer: fb_ubwc: swap %u is dropped: a compressed surface is not copied (scan-out did not take it): "
			    "%u so far, surfaces %u %u %u %u (found %d %d %d %d), set %#x cleared %#x\n", swapWord(swap, SWAP_ID), droppedLogged,
			    swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
			    swapWord(swap, SWAP_SURFACE(3)), surfaces[0] != NULL, surfaces[1] != NULL, surfaces[2] != NULL, surfaces[3] != NULL,
			    swapWord(swap, SWAP_LAYERS_SET), swapWord(swap, 0x108));
		}
		IOLockLock(fSwapLock);
		fSwapDone = fSwapDone < swapWord(fSwap[fSwapFirst], SWAP_ID) ? swapWord(fSwap[fSwapFirst], SWAP_ID) : fSwapDone;
		fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
		fSwapsWaiting--;
		fStatLost++;
		IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
		IOLockUnlock(fSwapLock);
		return;
	}
	shown = began;
	/*
	 * The panel's readout this frame is for: the first that begins a lead after now. The lead grows
	 * by half a millisecond after a frame with a stripe written too late for it, and shrinks by a
	 * tenth of one after 60 frames in a row in time (a video panel: after 10): as little delay as
	 * there is room for. (A video panel's next readout begins as this one ends; a lead grown to 4.9 ms
	 * by 4 late frames in 1591 had every other frame miss the readout after it: the home screen's pages
	 * at 56 frames a second, logs/103400-run.log.)
	 */
	fScanTarget = 0;
	fScanLate = 0;
	if (gPanel.ok && fGraphics && !direct) {
		scanObserve();
		if (gPanel.ok) {
			uint64_t target = scanNextStart(began + fScanLead);

			/*
			 * Never the readout the frame before is for: that one would never be seen, written over
			 * before its readout. The one after it, then -- its stripes wait for that readout to
			 * pass, and the window server, its swap held meanwhile, keeps to the panel's pace.
			 */
			if (fScanLastTarget != 0 && target < fScanLastTarget + gPanel.period / 2) {
				target = fScanLastTarget + gPanel.period;
			}
			fScanTarget = fScanLastTarget = target;
		}
	}
	IOLockLock(fLock);
	firstTouch = hakios_touch_first_take();   /* (every frame, so that the next pause starts afresh) */
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			uint64_t lastTouch, window;
			uint32_t fingers = hakios_touch_fingers(&lastTouch);

			fFramePauses++;
			fFramePauseLongest = nanos > fFramePauseLongest ? (uint32_t) nanos : fFramePauseLongest;
			/* (touching: a finger is down, or one sent a sample after this pause began or within a moment before) */
			nanoseconds_to_absolutetime(FRAME_TOUCH_MS * NSEC_PER_MSEC, &window);
			if (fingers != 0 || (lastTouch != 0 && lastTouch + window >= fLastFrame)) {
				fFrameTouched++;
				fFrameDown += fingers != 0;
				fFrameTouchedLongest = nanos > fFrameTouchedLongest ? (uint32_t) nanos : fFrameTouchedLongest;
				/*
				 * The pause is IDLE up to the touch that ended it (the first finger sample since the last frame) and the
				 * RESPONSE from that touch to this frame: only the response is a freeze (the screen was asked for
				 * something and did not answer). Judged by the last sample at the pause's end, a 19 s idle that ended in
				 * a touch was a "19309 ms freeze, last touch 19308 ms after it began" (logs/015157-run.log: 45.6 of
				 * the 65.4 s the freeze lines added up to). A pause with no finger sample in it (a finger held still
				 * from before, or one that lifted just before it began) has no response: the screen was not asked.
				 */
				{
					uint64_t idle = nanos, resp = 0;

					if (firstTouch != 0 && firstTouch >= fLastFrame && firstTouch <= began) {
						uint64_t idleNs, respNs;

						absolutetime_to_nanoseconds(firstTouch - fLastFrame, &idleNs);
						absolutetime_to_nanoseconds(began - firstTouch, &respNs);
						idle = idleNs / NSEC_PER_MSEC;
						resp = respNs / NSEC_PER_MSEC;
					}
					fFrameIdleMs += (uint32_t) idle;
					fFrameRespLongest = resp > fFrameRespLongest ? (uint32_t) resp : fFrameRespLongest;
					if (resp >= FRAME_FREEZE) {
						uint64_t at;

						fFrameFreezes++;
						absolutetime_to_nanoseconds(firstTouch, &at);
						/* (IOLog here is hakios_tl: the line goes into the loader's log whole, under its own short lock; "N ms" is the
						 * response and "at" the touch's time, the start of the freeze; tools/abrep.py reads the line's first part) */
						IOLog("MiniIOMobileFramebuffer: freeze: %llu ms at %llu.%03llu s, %s (response from the first touch; idle before it %llu ms, pause %llu ms)\n",
						    resp, at / NSEC_PER_SEC, at / NSEC_PER_MSEC % 1000, fingers != 0 ? "finger down" : "finger up", idle, nanos);
					}
				}
			}
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	if (hakios_mtstate_on) {
		hakios_mtstate_frame(fLastFrame, began);        /* (atomics only: the sampler thread says the line) */
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		printf("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	fOver = false;
	if (direct && gScanoutFrames <= 3) {
		printf("MiniIOMobileFramebuffer: swap %u: surface %u goes to the panel without a copy (fb_scanout, frame %u)\n",
		    swapWord(swap, SWAP_ID), surfaces[gScanoutLayer]->sid, gScanoutFrames);
	}
	recorded = direct ? surfaces[gScanoutLayer] : NULL;
	/* fb_yuv: the video layers first, under the rest (see gYUV) */
	for (unsigned layer = 0; !direct && gYUV != 0 && layer < SWAP_LAYERS; layer++) {
		MiniIOSurface * s = surfaces[layer];
		int32_t src[4], dst[4];

		if (s == NULL || s->info.planeCount != 2) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
		if (drawYUV(s, src, dst)) {
			fOver = true;
		}
		OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
		SCANOUT_WAKE();
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		if (direct) {
			continue;
		}
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics && !fOver) {        /* (fb_yuv: not over the video drawn) */
				/*
				 * Plain aligned stores, not bzero: the panel's memory is device memory under the phone's
				 * hypervisor, and bzero's DC ZVA and unaligned stores fault there ("Unaligned kernel data
				 * abort" in IOMobileFramebuffer::show, the first time SpringBoard dropped the bottom layer).
				 */
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					if (fBackBuffer != NULL) {
						bzero(fBackBuffer + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
					} else {
						volatile uint64_t *row = (volatile uint64_t *) (fBase + (size_t) y * fRowBytes);
						for (uint32_t x = 0; x < fPanelWidth / 2; x++) {
							row[x] = 0;
						}
					}
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			printf("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0 && fOver && !s->compressed) {
			/* fb_yuv: how much of this layer lets the video through, row by row, for the first swaps with one */
			static unsigned profiled;

			if (profiled < 3 && s->info.height != 0 &&
			    s->holds((uint64_t) (s->info.height - 1) * s->info.bytesPerRow, (uint64_t) s->info.width * 4)) {
				char line[512];
				size_t n = 0;
				const uint8_t * px = s->pixels();

				profiled++;
				for (uint32_t y = 0; px != NULL && y < s->info.height && n + 16 < sizeof(line); y += s->info.height >= 24 ? s->info.height / 24 : 1) {
					const uint32_t * row = (const uint32_t *) (px + (size_t) y * s->info.bytesPerRow);
					uint32_t clear = 0, solid = 0;

					for (uint32_t x = 0; x < s->info.width; x += 8) {
						uint32_t a = row[x] >> 24;
						clear += a == 0;
						solid += a == 255;
					}
					n += (size_t) snprintf(line + n, sizeof(line) - n, " %u:%u/%u", y, clear, solid);
				}
				IOLog("MiniIOMobileFramebuffer: fb_yuv: layer %u over the video (%ux%u), row: clear/opaque of every 8th pixel:%s\n",
				    layer, s->info.width, s->info.height, line);
			}
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
				PE_initialize_console(NULL, kPEReleaseScreen);
			}
			OSIncrementAtomic((volatile SInt32 *) &s->shownReading);
			drawLayer(s, src, dst);
			OSDecrementAtomic((volatile SInt32 *) &s->shownReading);
			SCANOUT_WAKE();
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
		}
	}
	composed = mach_absolute_time();
	if (!direct) {
		copyBackBuffer();
	}
	if (gScanoutRestorePending) {
		/* this frame is in the panel's memory now: the pipe may go back to it (see gScanoutRestoreLate) */
		static uint32_t told;

		IOLockLock(gScanoutLock);
		if (gScanoutRestorePending) {
			gScanoutRestorePending = false;
			if (!direct && gScanoutHeld != NULL) {
				hakios_display_scanout_restore();
				gScanoutRingOn = false;
				scanoutRelease();
				if (told++ < 20) {
					IOLog("MiniIOMobileFramebuffer: fb_scanout: back to copying (%s), after the frame was copied\n", gScanoutRestoreWhy);
				}
			}
		}
		IOLockUnlock(gScanoutLock);
	}
	if (fScanTarget != 0) {
		uint64_t up = usToAbs(500), down = usToAbs(100), floor = usToAbs(1000), ceiling = usToAbs(8000);

		fStatScanFrames++;
		if (fScanLate != 0) {
			fStatScanLate++;
			fScanCleanFrames = 0;
			fScanLead = fScanLead + up < ceiling ? fScanLead + up : ceiling;
		} else if (++fScanCleanFrames >= (hakios_display_scan_video() ? 10u : 60u)) {
			fScanCleanFrames = 0;
			fScanLead = fScanLead > floor + down ? fScanLead - down : floor;
		}
		scanObserve();
	}
	/*
	 * Only now is the frame in the panel's memory: the swap after it may be handed over. Given back any
	 * earlier, the window server would draw a frame more ahead of the panel than fb_queue says.
	 */
	bool deferred = direct && gScanoutRing == 2 && gScanoutComplete == 0 && gScanoutReady && !gScanoutGaveUp;

	IOLockLock(fSwapLock);
	if (!deferred && fSwapDone < swapWord(swap, SWAP_ID)) {
		fSwapDone = swapWord(swap, SWAP_ID);
	}
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	if (deferred) {
		fSwapsDeferred++;               /* (given back when its flip has latched: scanoutComplete()) */
	} else {
		IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	}
	IOLockUnlock(fSwapLock);
	if (deferred) {
		IOLockLock(gScanoutLock);
		gScanoutDeferredFb = this;
		if (gScanoutDeferred++ == 0) {
			gScanoutDeferredAt = mach_absolute_time();
		}
		gScanoutDeferredCount++;
		IOLockUnlock(gScanoutLock);
		thread_call_enter(gScanoutCall);        /* (at once if the flip has latched already, else on the refresh interrupt or the poll) */
	}
	gFramesAt = mach_absolute_time();
	__atomic_fetch_add(&gFramesOut, 1, __ATOMIC_SEQ_CST);
	if (direct && gScanoutLate && gScanoutRing == 1) {
		scanoutFlip();
	}
	drawn = mach_absolute_time();
	if (recorded != NULL && gRecSeconds != 0) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu composed %llu target %llu late %u lead %llu\n",
		    swapWord(swap, SWAP_ID), micros(ready), micros(shown), micros(drawn), micros(composed),
		    fScanTarget != 0 ? micros(fScanTarget) : 0, fScanLate, micros(fScanLead));
	}
	if (layers != fLayersShown) {
		printf("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		IOLog("MiniIOMobileFramebuffer: notifications: ports taken for types 5/7/9: %u/%u/%u, %u refused; "
		    "swaps that timed out waiting for a queue slot (%u ms): %u\n", gNotifyPorts[5], gNotifyPorts[7],
		    gNotifyPorts[9], gNotifyRefused, SWAP_HELD_MS, fStatLost);
		IOLockLock(fSwapLock);
		IOLog("MiniIOMobileFramebuffer: SwapEnd: %u calls returned after %llu us on average (%llu at most), %llu us of that held for a free queue slot (%u held); "
		    "the presenter is not what the window server waits for unless this is large\n", fStatCalls,
		    fStatCalls ? micros(fStatCallTime / fStatCalls) : 0, micros(fStatCallMax), micros(fStatHeldTime), fStatHeld);
		fStatCalls = 0;
		fStatCallTime = fStatCallMax = fStatHeldTime = 0;
		IOLockUnlock(fSwapLock);
		IOLog("MiniIOMobileFramebuffer: %u swaps came before the GPU work of their surface, %u of them shown without it\n",
		    fStatStale, fStatStaleShown);
		if (surfaces[0] != NULL) {
			IOLog("MiniIOMobileFramebuffer: the last swap's surface %u: its last GPU submission %u (0: none ever named it)\n",
			    surfaces[0]->sid, surfaces[0]->drawn);
		}
		if (gScanout != 0) {
			IOLog("MiniIOMobileFramebuffer: fb_scanout=%u: %u frames fetched by the display itself, %u copied%s\n", gScanout,
			    gScanoutFrames, gScanoutCopied, gScanoutGaveUp ? " (the display did not take a frame: off)" : "");
			if (gVideoPipe != 0) {
				IOLog("MiniIOMobileFramebuffer: fb_video_pipe=1: %u video frames shown by the pipe, %u copied by the CPU (%s %u, %s %u, %s %u, "
				    "%s %u, %s %u, %s %u, %s %u, %s %u, %s %u, %s %u); %u swaps without the video left it on the pipe\n", gVideoShown, gVideoWhy[kVideoWhyScanout] + gVideoWhy[kVideoWhyTwo] +
				    gVideoWhy[kVideoWhyFormat] + gVideoWhy[kVideoWhyLayers] + gVideoWhy[kVideoWhyUI] + gVideoWhy[kVideoWhyRect] +
				    gVideoWhy[kVideoWhySize] + gVideoWhy[kVideoWhyMemory] + gVideoWhy[kVideoWhyMemoryOut] + gVideoWhy[kVideoWhyPipe],
				    kVideoWhyName[kVideoWhyScanout], gVideoWhy[kVideoWhyScanout], kVideoWhyName[kVideoWhyTwo], gVideoWhy[kVideoWhyTwo],
				    kVideoWhyName[kVideoWhyFormat], gVideoWhy[kVideoWhyFormat], kVideoWhyName[kVideoWhyLayers], gVideoWhy[kVideoWhyLayers],
				    kVideoWhyName[kVideoWhyUI], gVideoWhy[kVideoWhyUI], kVideoWhyName[kVideoWhyRect], gVideoWhy[kVideoWhyRect],
				    kVideoWhyName[kVideoWhySize], gVideoWhy[kVideoWhySize], kVideoWhyName[kVideoWhyMemory], gVideoWhy[kVideoWhyMemory],
				    kVideoWhyName[kVideoWhyMemoryOut], gVideoWhy[kVideoWhyMemoryOut], kVideoWhyName[kVideoWhyPipe], gVideoWhy[kVideoWhyPipe], gVideoKept);
				gVideoShown = 0;
				gVideoKept = 0;
				memset(gVideoWhy, 0, sizeof(gVideoWhy));
			}
			IOLog("MiniIOMobileFramebuffer: fb_scanout%s: %u flips found the one before latched, %u waited for it, %llu us on average (%llu at most)\n",
			    gScanoutAsync ? " (async)" : "", gScanoutSettled, gScanoutWaits,
			    gScanoutSettled + gScanoutWaits ? micros(gScanoutWaited / (gScanoutSettled + gScanoutWaits)) : 0, micros(gScanoutWaitedMax));
			if (gScanoutRing != 1) {
				unsigned n = gScanoutSettled + gScanoutWaits;

				IOLog("MiniIOMobileFramebuffer: fb_scanout presenter steps (fb_scanout_clean=%u), us a frame on average (at most): clean %llu (%llu), "
				    "%u cleaned %u skipped; flip registers %llu (%llu); hold and let go %llu\n", gScanoutClean,
				    n ? micros(gScanoutCleanTime / n) : 0, micros(gScanoutCleanMax), gScanoutCleanDone, gScanoutCleanSkipped,
				    n ? micros(gScanoutShowTime / n) : 0, micros(gScanoutShowMax), n ? micros(gScanoutHoldTime / n) : 0);
				gScanoutCleanTime = gScanoutCleanMax = gScanoutShowTime = gScanoutShowMax = gScanoutHoldTime = 0;
				gScanoutCleanDone = gScanoutCleanSkipped = 0;
			}
			if (gScanoutRing == 1) {
				IOLog("MiniIOMobileFramebuffer: fb_scanout ring: the picture copied into the ring buffer in %llu us on average (%llu at most); "
				    "no surface of the window server's is fetched\n", gScanoutFrames ? micros(gScanoutCopyTime / gScanoutFrames) : 0,
				    micros(gScanoutCopyMax));
				gScanoutCopyTime = gScanoutCopyMax = 0;
			}
			{
				uint64_t pc[6];

				hakios_display_panel_pacing(pc);
				IOLog("MiniIOMobileFramebuffer: panel pacing: %llu frames/s, interval avg/p99/max %llu/%llu/%llu us (ring %u, release %u, complete %u)\n",
				    pc[1] ? pc[0] * NSEC_PER_SEC / pc[1] : 0, pc[3] ? pc[2] / pc[3] / 1000 : 0, pc[4] / 1000, pc[5] / 1000, gScanoutRing,
				    gScanoutRelease, gScanoutComplete);
			}
			{
				uint64_t st[13];

				hakios_display_scanout_stats(st);
				IOLog("MiniIOMobileFramebuffer: fb_scanout flips: %llu flips, taken over seen by the refresh interrupt %llu, by poll %llu; "
				    "flip to taken over %llu us on average (%llu at most); %llu waits on the interrupt, %llu of them timed out (20 ms); "
				    "ring=%u: surface let go %llu us after its successor's flip on average (%llu at most) over %llu; %llu swaps deferred, %llu completed by the 34 ms limit without a seen latch, %llu frames dropped (the flip before not taken over yet); kick (fb_kick): %llu drains of autorefresh before a flush, %llu us on average (%llu at most), %llu us of that spun in all, %llu flushes not taken in 60 ms\n", st[0], st[1], st[2],
				    st[5] ? st[3] / st[5] / 1000 : 0, st[4] / 1000, st[6], st[7], gScanoutRing,
				    gScanoutReleaseN ? gScanoutReleaseSum / gScanoutReleaseN / 1000 : 0, gScanoutReleaseMax / 1000, gScanoutReleaseN, gScanoutDeferredCount, gScanoutTimedOut, gScanoutDropped, st[8], st[8] ? st[9] / st[8] / 1000 : 0, st[10] / 1000, st[12] / 1000, st[11]);
				{
					uint64_t at[16], n = hakios_display_underruns(at), ns;
					char when[200] = "";
					size_t w = 0;

					for (int i = 0; i < 16 && (uint64_t) i < n && w + 16 < sizeof(when); i++) {
						absolutetime_to_nanoseconds(at[i], &ns);
						w += (size_t) snprintf(when + w, sizeof(when) - w, " %llu.%03llu", ns / NSEC_PER_SEC, ns / NSEC_PER_MSEC % 1000);
					}
					printf("MiniIOMobileFramebuffer: display underruns: %llu so far (first at s:%s)\n", n, when);
				}
				IOLog("MiniIOMobileFramebuffer: fb_scanout drops: %llu frames dropped (flip before not taken over in 60 ms), %llu drains, %llu us on average (%llu at most)\n",
				    gScanoutDropped, st[8], st[8] ? st[9] / st[8] / 1000 : 0, st[10] / 1000);
				gScanoutDeferredCount = gScanoutTimedOut = gScanoutDropped = 0;
				gScanoutReleaseSum = gScanoutReleaseMax = gScanoutReleaseN = 0;
			}
			gScanoutSettled = gScanoutWaits = 0;
			gScanoutWaited = gScanoutWaitedMax = 0;
			gScanoutFrames = gScanoutCopied = 0;
		}
		fStatSwapsLate = fStatStale = fStatStaleShown = 0;
		/*
		 * The last swap as it came, every five seconds rather than for the first eight: the
		 * first ones are lost from a long run's log, and with CoreAnimation's GPU renderer the
		 * panel stayed on the loader's picture through hundreds of swaps that each cost 0 us
		 * here -- swaps with no surface in them, or with one not found. The words of the header
		 * that are not zero, offset:value, for what the window server put where.
		 */
		{
			char words[400];
			unsigned at = 0;

			for (unsigned off = 0; off < 0x110 && at < sizeof(words) - 24; off += 4) {
				uint32_t w = swapWord(swap, off);

				if (w != 0) {
					at += (unsigned) snprintf(words + at, sizeof(words) - at, " %x:%x", off, w);
				}
			}
			words[at] = '\0';
			IOLog("MiniIOMobileFramebuffer: the last swap: surfaces %u %u %u %u (found %d %d %d %d); words%s\n",
			    swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
			    swapWord(swap, SWAP_SURFACE(3)), surfaces[0] != NULL, surfaces[1] != NULL, surfaces[2] != NULL,
			    surfaces[3] != NULL, words);
		}
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/*
	 * (held, not only named: the send rights it makes go into this task's space. A program that hands its connection to
	 * another and exits is gone before the connection is, and the other's calls must not find a task that has been freed)
	 */
	fTask = owningTask;
	task_reference(fTask);
	{
		char procname[32] = "?";
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: opened by %s[%d], type %u\n", procname, proc_selfpid(), (unsigned) type);
	}
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		gNotifyRefused++;
		return kIOReturnBadArgument;
	}
	gNotifyPorts[type]++;
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	if (type == kFBNotifyVSync && port != NULL && fCallbacks[type] != 0 && !fVSyncRunning && !fClosed) {
		/* (the refreshes asked for before there was a port to send them to stopped at the first: started again) */
		fVSyncRunning = true;
		armVSync();
	}
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	teWatch();
	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	if (gPanel.ok) {
		/*
		 * The panel's own refresh: the next of its readouts to begin, at least half a refresh after
		 * the one told last (none twice, and none left out for a timer that ran late)
		 */
		scanObserve();
		period = gPanel.period;
		if (gPanel.ok) {
			uint64_t next = scanNextStart(now + usToAbs(500));

			if (fVSyncTime != 0 && next < fVSyncTime + period / 2) {
				next += period;
			}
			fVSyncTime = next;
			/* (TE-fed: a little after the interrupt it is for, so that vsync() finds its time) */
			thread_call_enter_delayed(fVSyncCall, fVSyncTime + (gTe.fed ? usToAbs(300) : 0));
			return;
		}
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;
	bool send = false;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (gTe.fed && gPanel.ok) {
		/* the panel's own interrupt for this refresh, when it has come: its time, not the prediction from the one before */
		uint64_t real = gTe.irqAt, half = gPanel.period / 2;

		if (real != 0 && real + half > now && real < now + half) {
			now = real;
		}
	}
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		send = true;
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under it and lets the old one go after, and
		 * a send after the lock was let go could be to a port freed meanwhile. (The send drops rather than waits: it does
		 * not hold the lock for long.)
		 */
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	}
	IOLockUnlock(fLock);
	if (send) {
		uint64_t late;

		absolutetime_to_nanoseconds(mach_absolute_time() - now, &late);
		if (gTouchLat && late > NSEC_PER_MSEC) {
			/* tl: y COUNT due DUE late US: a refresh told to the window server over a millisecond late */
			hakios_tl("tl: y %llu due %llu late %llu\n", fVSyncCount, micros(now), late / NSEC_PER_USEC);
		}
	} else if (gTouchLat) {
		hakios_tl("tl: Y off at %llu\n", micros(mach_absolute_time()));
	}
}

/*
 * A call made asynchronously hands over a send right to its wake port, which is the driver's once the call succeeds
 * (MIG takes it back only on an error). None of these calls keeps it -- the answers go to the notification ports -- so it
 * is given back here, or every such call would leave a port behind for good.
 */
IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn result;
	HKAllocScope scope("IOMobileFB", selector);

	/*
	 * (closed: its program is gone, or let go of it. Whoever else has the connection still -- it was handed on -- is not
	 * served in its place: the answers would be made in the space of the task that opened it)
	 */
	IOLockLock(fLock);
	result = fClosed ? kIOReturnNotOpen : kIOReturnSuccess;
	IOLockUnlock(fLock);
	if (result == kIOReturnSuccess) {
		result = method(selector, args);
	}

	(void) dispatch;
	(void) target;
	(void) reference;
	if (result == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	return result;
}

IOReturn
IOMobileFramebufferUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		/* printf and not IOLog: both reach the kernel's log, which the loader brings back from the
		 * phone, and only printf reaches a serial console -- QEMU's, where these lines are how one
		 * sees whether the window server swaps at all */
		printf("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		if (args->structureInputSize >= SWAP26_SIZE) {
			/*
			 * Darwin 26's request (0x588 bytes) is Darwin 16.5's with 0x48 bytes more ahead of the swap's own
			 * fields: the ID, the layers' surfaces, source rectangles, flags, destination rectangles and the
			 * masks of the layers set and cleared all sit 0x48 further on (kern_SwapBegin/SwapSetLayer in
			 * IOMobileFramebuffer.framework). Seen from there it is the old one.
			 */
			uint8_t old[SWAP_SIZE];

			memcpy(old, (const uint8_t *) args->structureInput + SWAP26_SHIFT, SWAP_SIZE);
			fOwner->present(old);
			return kIOReturnSuccess;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made (fb_swapwait=1: when it is done) */
		if (gSwapWait != 0 && args->scalarInputCount > 0 && in[0] != 0) {
			fOwner->swapWaitFor((uint32_t) in[0]);
		}
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			gNotifyRefused++;
			return kIOReturnBadArgument;
		}
		{
			static uint32_t notified;

			if (notified < 24 && true) {
				notified++;
				IOLog("MiniIOMobileFramebuffer: notifications: type %llu callback %#llx\n", in[2], in[0]);
			}
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && gTouchLat) {
			hakios_tl("tl: Y %s at %llu\n", in[0] != 0 ? (fVSyncRunning ? "on-running" : "on") : "asked-off",
			    micros(mach_absolute_time()));
		}
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("hakios,framebuffer", sizeof("hakios,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 *
 * With boot-arg metal=1 the service names our Metal plug-in from the start: MetalPluginName
 * "HakiosMetal", MetalPluginClassName "HakiosMetalDevice" (components/metal/plugin/plugin/HakiosMetalCA.m, installed as
 * /System/Library/Extensions/HakiosMetal.bundle), and a program that asks Metal for a device gets
 * ours -- CoreAnimation in backboardd among them, which then draws the screen with the GPU. A user
 * process may also remove the two, or put them back as they were (setProperties below): removing
 * them is the way back to the software renderer without a reboot. Without metal=1 (the default)
 * nothing changes: CoreAnimation keeps its software renderer, as in the RAM-only release. See
 * Documentation/metal-glass.md.
 */

/* Metal's step 2 reads exactly these two, in this order, off this service (docs/metal.md 1). */
#define kAcceleratorPluginNameKey      "MetalPluginName"
#define kAcceleratorPluginClassNameKey "MetalPluginClassName"
/* ... and the only values they take here: our plug-in's (components/metal/plugin) */
#define kAcceleratorPluginName         "HakiosMetal"
#define kAcceleratorPluginClassName    "HakiosMetalDevice"

static bool gAcceleratorTakesProperties;        /* boot-arg metal=1 */

class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

/*
 * Switch Metal's own device discovery on, from user space: IORegistryEntrySetCFProperties() with
 * MetalPluginName and MetalPluginClassName. Metal reads the first (getMetalPluginClassForService,
 * 0x181a39ba4), builds "/System/Library/Extensions/" + it + ".bundle", opens that with NSBundle
 * and takes the class the second names; with the first missing it returns nil before it even
 * reads the second, and that single `cbz` is where the chain breaks on this port today.
 *
 * This method is the only thing that was in the way. IORegistryEntry::setProperties is
 * "return kIOReturnUnsupported" (IORegistryEntry.cpp) and IOService does not override it; the
 * MAC check in front of the call has no policy to ask, because this kernel registers no iokit
 * hook (bsd/kern/kern_minimac.c); and this service carries no property whitelist.
 *
 * Why it is gated on a boot-arg, which is a measured risk and not caution in general
 * (docs/metal.md 10.14): the conditions Metal puts on a device object are asserts, not soft
 * refusals (10.2-10.3). A process that asks Metal and is handed a half-made device does not
 * degrade to another renderer -- it aborts ("Assertion failed: ([self
 * conformsToProtocol:@protocol(MTLDeviceSPI)])", "failed assertion _limits.maxColorAttachments
 * > 0"), and an aborting daemon is restarted by launchd, which is a loop. Published instead at
 * registerService() time, the properties would exist before launchd, backboardd and SpringBoard
 * are born, so each of the three would take the Metal road on its first call, with nobody left
 * to read the log. Behind a boot-arg, a machine that has them is a machine booted on purpose to
 * have them, and the first such boot is meant to be RC=rc.darwin, where launchd is never born.
 *
 * An empty string removes a property rather than setting it. That is the way out of the loop
 * above without a reboot: the properties live only in the registry, so processes started after
 * they are gone go back to the software road.
 *
 * Everything else is refused, and refused whole, before anything is set: every process on the
 * machine can reach this method and the only thing it exists for is this one switch. That goes for
 * the values too: each property is either our plug-in's own name (kAcceleratorPluginName,
 * kAcceleratorPluginClassName) or empty. Metal makes a path of the first, so any other string
 * -- "../../../tmp/x", say -- would have every process that asks Metal for a device afterwards
 * load a bundle of the sender's choosing; compared whole with our name, no "/" or ".." gets by.
 */
IOReturn
IOAcceleratorES::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;
	char who[32] = "?";

	if (!gAcceleratorTakesProperties) {
		static unsigned said;

		if (said++ < 4) {
			proc_selfname(who, sizeof(who));
			IOLog("IOAcceleratorES: %s asks to set properties on it; boot-arg metal=1 was not given\n", who);
		}
		return kIOReturnUnsupported;
	}
	if (dict == NULL || dict->getCount() == 0) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	proc_selfname(who, sizeof(who));
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);

		if (key == NULL || (!key->isEqualTo(kAcceleratorPluginNameKey) &&
		    !key->isEqualTo(kAcceleratorPluginClassNameKey))) {
			IOLog("IOAcceleratorES: refusing what %s sent: only " kAcceleratorPluginNameKey " and "
			    kAcceleratorPluginClassNameKey " are taken here\n", who);
			keys->release();
			return kIOReturnUnsupported;
		}
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value == NULL) {
			IOLog("IOAcceleratorES: refusing \"%s\" from %s: Metal reads it as a CFString\n",
			    key->getCStringNoCopy(), who);
			keys->release();
			return kIOReturnBadArgument;
		}
		if (value->getLength() != 0 && !value->isEqualTo(key->isEqualTo(kAcceleratorPluginNameKey) ?
		    kAcceleratorPluginName : kAcceleratorPluginClassName)) {
			IOLog("IOAcceleratorES: refusing %s from %s: it is \"%s\" or nothing\n", key->getCStringNoCopy(), who,
			    key->isEqualTo(kAcceleratorPluginNameKey) ? kAcceleratorPluginName : kAcceleratorPluginClassName);
			keys->release();
			return kIOReturnBadArgument;
		}
	}
	keys->reset();
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSString * value = OSDynamicCast(OSString, dict->getObject(key));

		if (value->getLength() == 0) {
			removeProperty(key);
			IOLog("IOAcceleratorES: %s removed by %s\n", key->getCStringNoCopy(), who);
		} else if (setProperty(key, value)) {
			IOLog("IOAcceleratorES: %s = %s, set by %s\n", key->getCStringNoCopy(),
			    value->getCStringNoCopy(), who);
		} else {
			IOLog("IOAcceleratorES: %s could not be set\n", key->getCStringNoCopy());
			keys->release();
			return kIOReturnNoMemory;
		}
	}
	keys->release();
	return kIOReturnSuccess;
}

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);
	uint32_t metal = 0;

	gAcceleratorTakesProperties = PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0;
	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		accelerator->setName("sgx");
		/* (before registerService: whoever finds the service finds it with them) */
		if (gAcceleratorTakesProperties) {
			accelerator->setProperty(kAcceleratorPluginNameKey, kAcceleratorPluginName);
			accelerator->setProperty(kAcceleratorPluginClassNameKey, kAcceleratorPluginClassName);
			/* the first line to look for in the log of such a boot */
			IOLog("IOAcceleratorES: metal=%u: Metal's plug-in is HakiosMetal (HakiosMetalDevice); user space may "
			    "remove or restore " kAcceleratorPluginNameKey " and " kAcceleratorPluginClassNameKey "\n", metal);
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	static bool graphics = false;
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	if (!graphics) {
		/* Direct GPU presentation bypasses drawLayer's console handover. */
		graphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
		PE_initialize_console(NULL, kPEReleaseScreen);
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

/* The panel's size in pixels, as MiniIOMobileFramebufferShow() cuts to it (0 x 0: there is no framebuffer to show on). */
extern "C" void
MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height)
{
	bool usable = vinfo.v_baseaddr != 0 && vinfo.v_depth == 32;

	*width = usable ? (uint32_t) vinfo.v_width : 0;
	*height = usable ? (uint32_t) vinfo.v_height : 0;
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
