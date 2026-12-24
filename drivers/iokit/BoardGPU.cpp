/*
 * HakiosGPU: the phone's Adreno for programs to draw with.
 *
 * bsd/dev/board/adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: components/metal/tools/mesa/darwin-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * Not here yet: interrupts (waiting is asking again five times a millisecond), more than one
 * program's worth of care (every client's buffers are in the one address space; a client that
 * goes takes its own away), fences and buffers as file descriptors. A GPU that has stopped
 * answering is reported (hakios_gpu_report()) and, with boot-arg gpu_recover=1, reset and
 * started again, so that the submission that hung is all that is lost: what that does and
 * which source says so is at hakios_gpu_recover() in bsd/dev/board/adreno.c. Without the
 * boot-arg it stays stopped and nothing is waited for again.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
extern "C" int hakios_scanout_event;
extern "C" int hakios_scanout_waiters;                  /* MiniIOMobileFramebuffer.cpp: asleep (or about to be) on hakios_scanout_event */
extern "C" uint64_t hakios_scanout_changed_at;          /* MiniIOMobileFramebuffer.cpp: when what a waiter waits for last changed */
extern "C" int hakios_cpu_is_slow(int cpu);             /* arch/arm64/kernel/psci_smp.c */             /* MiniIOMobileFramebuffer.cpp: woken where the display lets a surface go / finishes a copy */
extern "C" int hakios_surface_drawn_event;      /* MiniIOMobileFramebuffer.cpp */
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
#include <sys/systm.h>

#include "MiniIOSurface.h"
#include <vm/vm_kern_xnu.h>             /* kmem_alloc for the allocation diagnostic (gemNew) */
extern "C" unsigned int vm_page_free_count, vm_page_wire_count;
/* every client's buffers together (the 5 s line "gpu memory"): what the GPU's clients hold in the kernel, wired and kept, against the pages left */
static int64_t gAllBuffers, gAllBufferBytes, gAllKeptBytes;
/*
 * Boot-arg gpu_drop_maps=0: a buffer that is an IOSurface's memory is given back with the program's mappings of it that are still in
 * this connection's list left alone (as before). Default 1: they are let go with the buffer -- see dropUserMaps().
 */
static TUNABLE(uint32_t, gGPUDropMaps, "gpu_drop_maps", 1);
static int64_t gStaleMaps, gStaleMapBytes;      /* (memtop: such mappings let go, and their bytes) */
static TUNABLE(uint32_t, gGPUUnwire, "gpu_unwire", 1);   /* gpu_unwire=0: a freed buffer's pages are left to the descriptor's own free (as before) */
static int64_t gLeakResult[4] = { -1000000, -1000000, -1000000, -1000000 };   /* (leaktest: wired pages left over, kept for the 5 s line: the log's start is lost to its ring) */
extern "C" size_t debug_iomalloc_size, debug_iomallocpageable_size, debug_container_malloc_size;
static int64_t gLeftBytes, gStuckBytes;
static int64_t gGemMadeWire, gGemMade, gGemFreedWire, gGemFreed;   /* (memtop: wired pages gained making a buffer / lost freeing one, noisy: others wire too) */   /* (memtop: given back while the GPU was busy; kept for good because the GPU could not be shown to be done) */
static struct hk_alloc_site {
	uint64_t key;                   /* the client's name and the selector (0: free) */
	const char * who;
	uint32_t selector;
	int64_t net;
	uint64_t calls;
} gAllocSites[64];

extern "C" void
hakios_alloc_note(const char * who, uint32_t selector, int64_t delta)
{
	const uint64_t key = (((uint64_t) (uintptr_t) who & 0xffffffffffffull) << 8 | (selector & 0xff)) | 1ull << 63;

	for (unsigned i = 0; i < sizeof(gAllocSites) / sizeof(gAllocSites[0]); i++) {
		uint64_t k = gAllocSites[i].key;

		if (k == 0 && OSCompareAndSwap64(0, key, (volatile UInt64 *) &gAllocSites[i].key)) {
			gAllocSites[i].who = who;
			gAllocSites[i].selector = selector;
			k = key;
		}
		if (k == key) {
			OSAddAtomic64(delta, (volatile SInt64 *) &gAllocSites[i].net);
			OSAddAtomic64(1, (volatile SInt64 *) &gAllocSites[i].calls);
			return;
		}
	}
}

extern "C" void MiniIOSurfaceSuspects(char * buf, size_t len);
extern "C" int MiniIOMobileFramebufferScanoutHolds(const MiniIOSurface * s);
extern "C" uint64_t MiniIOMobileFramebufferSinceFlipUs(void);
/*
 * Boot-arg gpu_scanout_wait=1: a submission that draws into the surface the display let go of last (fb_scanout=2 ring 2: the one
 * before the panel's, released once its successor's flip is taken over) waits until it is let go, 34 ms at most. Counted either way
 * (and one that draws into the panel's own surface, which it cannot wait for: its successor needs this submission's frame).
 * gpu_scanout_wait=2 (the default since run 152109): one that draws into the panel's own surface waits too, 50 ms at most, until
 * the next flip lets it go. That was the black area and the torn frames at an application's launch and in the app switcher
 * (backboardd drawing into the surface on the panel 12 to 54 ms after its flip): gone by eye, 13 to 65 waits per 5 s, 3 to 6 ms
 * each on average, 23 ms at most, none given up. gpu_scanout_wait=0: no wait (as before).
 */
static TUNABLE(uint32_t, gGPUScanoutWait, "gpu_scanout_wait", 2);
/* Boot-arg gpu_scanout_ev (default 1): the two submit-side waits for the display (a surface it is copying, a surface it still fetches) sleep
 * on hakios_scanout_event, woken by MiniIOMobileFramebuffer.cpp where the display lets the surface go (TE latch or its 10 ms timer), takes a
 * new flip or ends a copy, instead of polling every 50-100 us (~2000 wakes per 5 s). The wait is put down before the condition is looked at
 * again; the existing limits (GPU_SHOWN_WAIT_MS, GPU_SCANOUT_*_MS) are the backstop, so a lost wake costs that limit, never a hang.
 * Counted in the "scanout:" line (ev wakes / timeouts). gpu_scanout_ev=0: the polls as before. */
static TUNABLE(uint32_t, gGPUScanoutEv, "gpu_scanout_ev", 1);
static uint32_t gScanoutEvWakes, gScanoutEvTimeouts, gScanoutEvSpurious;
/* after a wake: how long until the waiter ran (us, sum and most), and how many of the waiters then ran on a slower core */
static uint64_t gScanoutEvLatSum, gScanoutEvLatMax;
static uint32_t gScanoutEvOnSlow;

/* a waiter counts itself in before the look that decides to sleep, and out when it is awake (the waker sees no waiter: no thread_wakeup) */
static inline void
scanoutEvEnter(void)
{
	__atomic_add_fetch(&hakios_scanout_waiters, 1, __ATOMIC_SEQ_CST);
}

static inline void
scanoutEvLeave(void)
{
	__atomic_sub_fetch(&hakios_scanout_waiters, 1, __ATOMIC_SEQ_CST);
}

static void
scanoutEvWoken(void)
{
	uint64_t now = mach_absolute_time(), at = hakios_scanout_changed_at, ns = 0;

	gScanoutEvWakes++;
	if (at != 0 && now > at) {
		absolutetime_to_nanoseconds(now - at, &ns);
	}
	gScanoutEvLatSum += ns / 1000;
	if (ns / 1000 > gScanoutEvLatMax) {
		gScanoutEvLatMax = ns / 1000;
	}
	gScanoutEvOnSlow += hakios_cpu_is_slow(cpu_number()) != 0;
}
/* Boot-arg gpu_pool2=1 (default 0, off: davinci A/B/A/B 2026-12-11, pool2 on 56.7 fps / 1% low 14.9 against pool2 off 57.15 fps / 18.6, so on was
 * the slower side; logs/154514, 160241 on, 155356, 161034 off, headline window with idle tails out): gpuWait()/scanout waits look every 50 us for 8 tries, every 100 us for 8 more,
 * then at the long interval; the kept-buffer pool is 96 buffers / 192 MB, from 16 KB up (earlier: flat wait; 48 / 160 MB / 256 KB). */
static TUNABLE(uint32_t, gGPUPool2, "gpu_pool2", 0);
struct scanout_hit {
	char name[17];
	uint8_t which;
	uint32_t pid, sid, fence, drawn, bos, sinceFlip, flags;
};
static struct scanout_hit gScanoutHits[8];
static unsigned gScanoutHitCount;
#define GPU_SCANOUT_WAIT_MS     34
#define GPU_SCANOUT_HELD_MS     50
extern "C" void MiniIOSurfaceExtra(uint64_t * snapshots, uint64_t * held, uint64_t * kept);
/* The 5 s `memtop` lines: how many of the IOKit objects that hold memory there are alive, and what of it our own drivers know of
 * (the IOKit tag's total is in the memtags line; what is neither here nor in the GPU and surface figures is somebody else's) */
extern "C" void
hakios_iokit_line(char * buf, size_t len)
{
	static const char * const names[] = { "IOBufferMemoryDescriptor", "IOGeneralMemoryDescriptor", "IOSubMemoryDescriptor",
		                              "IOMemoryMap", "MiniIOSurface", "IOSurfaceRootUserClient", "HakiosGPUUserClient" };
	static const char * const shown[] = { "IOBMD", "IOGenMD", "IOSubMD", "IOMap", "surfaces", "IOSurfClients", "GPUClients" };
	uint64_t snap = 0, held = 0, kept = 0;
	size_t at;

	MiniIOSurfaceExtra(&snap, &held, &kept);
	at = (size_t) snprintf(buf, len, "iokit: GPU buffers %lld (%lld MB), kept %lld MB, left %lld MB, stuck %lld MB; surface snapshots %llu MB, "
	    "client memory held %llu MB, kept pieces %llu MB; live:", gAllBuffers, gAllBufferBytes >> 20, gAllKeptBytes >> 20,
	    gLeftBytes >> 20, gStuckBytes >> 20, snap >> 20, held >> 20, kept >> 20);
	at += (size_t) snprintf(buf + at, len - at, " [gem made %lld: %lld KB wired each; freed %lld: %lld KB each]", gGemMade,
	    gGemMade ? gGemMadeWire * (int64_t) PAGE_SIZE / 1024 / gGemMade : 0, gGemFreed,
	    gGemFreed ? gGemFreedWire * (int64_t) PAGE_SIZE / 1024 / gGemFreed : 0);
	at += (size_t) snprintf(buf + at, len - at, " [IOMalloc %lu MB, IOMallocPageable %lu MB (IOBMD pageable and IOMallocPageable), containers %lu MB]",
	    (unsigned long) (debug_iomalloc_size >> 20), (unsigned long) (debug_iomallocpageable_size >> 20),
	    (unsigned long) (debug_container_malloc_size >> 20));
	{
		/* the 5 entry points of our user clients with the most IOMalloc bytes gained over their calls */
		bool shown[64] = { false };

		at += (size_t) snprintf(buf + at, len - at, " [IOMalloc net by call, KB (calls):");
		for (int n = 0; n < 5 && at < len; n++) {
			int best = -1;

			for (unsigned i = 0; i < 64; i++) {
				if (gAllocSites[i].key != 0 && !shown[i] && (best < 0 || gAllocSites[i].net > gAllocSites[best].net)) {
					best = (int) i;
				}
			}
			if (best < 0 || gAllocSites[best].net <= 0) {
				break;
			}
			shown[best] = true;
			at += (size_t) snprintf(buf + at, len - at, " %s/%u %lld (%llu)", gAllocSites[best].who, gAllocSites[best].selector,
			    gAllocSites[best].net >> 10, gAllocSites[best].calls);
		}
		at += (size_t) snprintf(buf + at, len - at, "]");
	}
	{
		char held[200] = "";

		MiniIOSurfaceSuspects(held, sizeof(held));
		at += (size_t) snprintf(buf + at, len - at, " [surface memory still held after its surface went:%s]", held);
		at += (size_t) snprintf(buf + at, len - at, " [stale mappings of surface buffers let go at their close: %lld (%lld MB)]", gStaleMaps,
		    gStaleMapBytes >> 20);
	}
	if (gLeakResult[0] > -1000000) {
		at += (size_t) snprintf(buf + at, len - at, " [leaktest, wired pages left over by 200 buffers: prepare %lld, +kernel map %lld, +flush %lld, prepare+complete %lld]",
		    gLeakResult[0], gLeakResult[1], gLeakResult[2], gLeakResult[3]);
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && at < len; i++) {
		const OSSymbol * name = OSSymbol::withCString(names[i]);
		const OSMetaClass * mc = name != NULL ? OSMetaClass::getMetaClassWithName(name) : NULL;

		if (mc != NULL) {
			at += (size_t) snprintf(buf + at, len - at, " %s %u", shown[i], mc->getInstanceCount());
		}
		OSSafeReleaseNULL(name);
	}
}

/*
 * Boot-arg gpu_leaktest=1 (said by memtop once, 30 s in): the kernel half of a buffer's life, alone -- pageable memory made and
 * wired as gemNew does it, mapped into the kernel and let go, 200 times -- and how many wired pages are left over.
 */
extern "C" void hakios_gpu_to_memory(void * start, uint64_t size);
extern "C" void
hakios_gpu_leaktest(void)
{
	for (int variant = 0; variant < 4; variant++) {
		const int64_t before = (int64_t) vm_page_wire_count;

		for (int i = 0; i < 200; i++) {
			IOBufferMemoryDescriptor * m = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable |
			    kIOMapWriteCombineCache, 65536, PAGE_SIZE);

			if (m == NULL) {
				continue;
			}
			if (m->prepare() == kIOReturnSuccess && variant >= 1 && variant <= 2) {
				IOMemoryMap * map = m->map(kIOMapAnywhere | kIOMapDefaultCache);

				if (map != NULL) {
					bzero((void *) map->getVirtualAddress(), 65536);
					if (variant == 2) {
						hakios_gpu_to_memory((void *) map->getVirtualAddress(), 65536);
					}
					map->release();
				}
			}
			if (variant == 3) {
				m->complete();      /* (variant 3: the prepare() above undone by name, as freeBuffer now does) */
			}
			m->release();
		}
		gLeakResult[variant] = (int64_t) vm_page_wire_count - before;
		printf("HakiosGPU: leaktest variant %d (%s): 200 buffers of 64 KB made and let go, wired pages left over: %lld (%lld KB)\n",
		    variant, variant == 0 ? "prepare" : variant == 1 ? "prepare, kernel map" : variant == 2 ? "prepare, kernel map, cache flush" : "prepare, complete",
		    (int64_t) vm_page_wire_count - before, ((int64_t) vm_page_wire_count - before) * (int64_t) PAGE_SIZE / 1024);
	}
}

extern "C" int64_t hakios_gpu_buffer_bytes(void) { return gAllBufferBytes + gAllKeptBytes; }   /* (memtop: the GPU's wired buffers, kept ones too, all clients) */

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

extern "C" {
/* bsd/dev/board/adreno.c ("the GPU kept on"; declared in bsd/sys/board/input.h, which is not seen from here) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
void hakios_gpu_space(uint64_t * used, uint32_t * live, uint64_t * largest, unsigned * holes, unsigned * most,
    uint64_t * lost, uint32_t * refused);
extern uint32_t gpu_va;                 /* boot-arg gpu_va: 0 as before, 1 describe the addresses, 2 also guard them */
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void hakios_gpu_mapped(void);
bool hakios_gpu_unmap(uint64_t address, uint64_t size);
void hakios_gpu_to_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
void hakios_gpu_fence_times(uint32_t fence, uint64_t out[8]);
void hakios_gpu_watchdog(void);
void hakios_gpu_sample(uint64_t out[8]);
void hakios_gpu_note_enter(uint64_t enter_ns, uint64_t locked_ns, uint32_t pid);
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
bool hakios_gpu_irq_on(void);
void hakios_gpu_noticed(uint32_t fence);
extern "C" void hakios_gpu_irq_wake(void);
extern "C" void hakios_gpu_irq_wake_fence(uint32_t fence);
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
uint64_t hakios_gpu_ring_wait(void);
void hakios_gpu_report(const char * why);
bool hakios_gpu_recover(void);
void hakios_gpu_stop(void);

void HakiosGPUStart(void);
void HakiosGPUStop(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
void MiniIOMobileFramebufferPanel(uint32_t * width, uint32_t * height);
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosUserMemory      = 0x7b,         /* ours: pages of the caller's own as a buffer (Linux's userptr: hakios-metal, Turnip) */
	kHakiosFenceTimes      = 0x7a,         /* ours: the path of a submission (when it came in, the ring, the core's start and end, the interrupt) */
	kHakiosHost            = 0x7c,         /* ours: pages of the caller's own memory as a buffer (Metal's no-copy buffers) */
	kHakiosGPUWorked       = 0x7d,         /* ours: how long the 3D core itself has worked, and on how many */
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
	kHakiosLog             = 0x80,         /* ours: a line of text of the caller's for the kernel log (a sandboxed process has no console) */
};
#define HAKIOS_LOG_MAX          1000u           /* kHakiosLog: longest line taken */
#define HAKIOS_LOG_LINES        200u            /* ... and how many lines one client may send */

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
/*
 * kHakiosHost: `bytes` of the caller's memory from `address` (both 4 KB aligned) as a buffer: the pages are wired and entered
 * into the GPU's address space for as long as the buffer is there, and pushed out of the cache before every submission that
 * names the buffer (the memory is the program's ordinary, cached memory). Back: the buffer.
 */
struct hakios_host {
	uint64_t address;
	uint64_t bytes;
	uint32_t handle;
	uint32_t flags;                         /* MSM_BO_GPU_READONLY, or 0 */
};
#define GPU_BUFFER_HOST         0x40000000u     /* in gpu_buffer.flags: a kHakiosHost buffer (never kept for another) */

struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
	uint32_t compressed, flagOffset, flagPitch;     /* fb_ubwc: 1 for the screen's own UBWC surface, whose flag plane lies flagOffset bytes past the
	                                                 * pixels and flagPitch bytes a row (MiniIOSurface.h's ubwc); 0 for any other. A 40-byte request gets none */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};
/*
 * kHakiosGPUWorked: the GPU's own side of a measurement a program makes with its own clock.
 *
 * A program timing this driver (components/metal/src/metal_drv_test.m --time) can measure only wall
 * time: the whole of a draw, which is its own work, this ioctl, the submission, the core's
 * execution and the wait. Nothing it can reach says how much of that was the core -- and the
 * kernel has known all along, because bsd/dev/board/adreno.c times every submission off
 * CP_ALWAYS_ON_COUNTER (19.2 ticks a microsecond) and until now only ever printed it. This
 * request hands the same three numbers to the program, so the subtraction happens where the
 * two halves are both in hand instead of in whoever reads the log afterwards.
 *
 * It RESETS what it reports, which is hakios_gpu_worked()'s own contract ("since this was
 * last asked") and is what makes it useful: a caller reads once to zero the counters, does the
 * work it wants to price, and reads again. Two consequences, and they are the whole of the
 * sharp edge: two programs asking at once each get a part of the truth, and the kernel's own
 * five-second report in submit() below shares the same counters -- so a boot that reads this
 * will see gaps in those lines, and that is expected rather than a fault.
 */
struct hakios_fence_times {
	uint32_t fence, pad;
	uint64_t enter_ns, locked_ns, ring_ns, start_ns, end_ns, irq_ns;       /* the kernel's clock (mach_absolute_time, ns); 0: not known */
	uint32_t ahead, ahead_other, pid, pad2;                                /* in the ring ahead of it, of which another program's; its program */
};
struct hakios_worked {
	uint64_t microseconds;                  /* the core's own time on the submissions counted here */
	uint32_t submissions;                   /* how many of them it timed; 0 means nothing finished since */
	uint32_t by[7];                         /* ... of which under 0.1, 0.25, 0.5, 1, 2, 4 ms, and longer */
};

#define kHakiosDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_SET_IOVA       4
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define MSM_SUBMIT_BO_READ      0x0001          /* a submission's buffer flags: read by it ... */
#define MSM_SUBMIT_BO_WRITE     0x0002          /* ... written by it */
#define GPU_BUFFERS             8192            /* a client's, at most */
#define GPU_BUFFER_MAX          (256u << 20)
#define GPU_SUBMIT_CMDS         128
#define GPU_IB_WORDS_MOST       0xfffffu        /* CP_INDIRECT_BUFFER's size field: 20 bits */

/*
 * Whether a refusal of a client's request is still said in the log: the first 64 of a boot. Any program may open the GPU
 * and ask what it likes as often as it likes, and every refusal was a line -- the kernel's log filled by one loop.
 */
static bool
gpuRefusalSaid(void)
{
	static volatile uint32_t said;

	return OSIncrementAtomic((volatile SInt32 *) &said) < 64;
}
#define GPU_SUBMIT_BOS          8192
#define GPU_SHOWN_WAIT_MS       30              /* a submission waits for the display's copy of its surface this long at most */
#define GPU_SUBMIT_BO_TRACK     0x8000u         /* a submission's buffer flag (Turnip's darwin transport): named for the surface's
                                                 * "drawn" mark only, not to be pushed out of the cache here (the plugin does) */
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        200             /* while waiting for the core: how long between two looks at how far it is */
#define GPU_IRQ_BACKSTOP_US     2000            /* with the core's interrupt: a look anyway this often, should one be lost */
/* Boot-arg gpu_backstop_us=N (default GPU_IRQ_BACKSTOP_US, 2000): with gpu_wait=1 and the core's interrupt on, how long a fence wait sleeps
 * before it looks anyway. Since 1a1f379a (2026-12-11) this was MIN(2000, the poll interval) = 200 us, so every wait for the GPU, the
 * presenter's included, woke every 200 us although the interrupt wakes it (155412: the presenter ran 4,100-5,200 times per 5 s, 250-400
 * GPU waits of 7-13 ms each per 5 s). gpu_backstop_us=200: as in that run (the A/B). */
static TUNABLE(uint32_t, gGPUBackstopUs, "gpu_backstop_us", GPU_IRQ_BACKSTOP_US);
#define GPU_PUSH_AGAIN_MS       16              /* a surface is pushed out of the cache again for a submission this long after the last (4 ms was 8 MB a submission, 2.4 GB/s on the home screen; 100 ms left a writer that does not say so stale for a tenth of a second, black or old blocks that flicker: one frame) */

static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */
/*
 * boot-arg gpu_fair_ms=N: the GPU has one ring and no preemption, so a program that hands it frame after frame (the wallpaper's
 * 40-55 ms ones, widgets) has the window server's frames wait behind all of them. Every program but the window server
 * (backboardd) then submits only once its last submission is done, or N milliseconds have gone by: at most one of its
 * submissions is ahead of the window server's next. (0: off.)
 */
static uint32_t gGPUFairMs;
/*
 * boot-arg gpu_prio=N (default 30; 0: off): the core has one ring and no preemption, so what another program has put in it is ahead of the
 * window server's next frame whatever it is. A program but the window server (backboardd) hands the core a submission only when at
 * most one is unfinished, or after N ms: what is ahead of the window server's frame is then one submission at most. (SLOW CB path
 * lines of run 204332: 5 s of the slow buffers' time was between the ring write and the core's start.)
 */
static uint32_t gGPUPrioMs = 30;
static uint64_t gGPUPrioWaits, gGPUPrioWaited;
extern "C" void hakios_cputop_start(void);
extern "C" void hakios_sleep_stats_start(void);
static uint64_t gGPUFairWaits, gGPUFairWaited;  /* submissions that waited so, and for how long together (absolute time) */
static TUNABLE(uint32_t, gGPUClientSnapshot, "gpu_client_snapshot", 1);
static bool gGPUSaidSetIova;                    /* MSM_INFO_SET_IOVA has been refused out loud once */

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking;      /* times of the processor's clock */
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint32_t submissions, commands, buffers, surfaces, waits, over;
	uint32_t made, given_again;             /* buffers of their own made for programs, and of those kept ones given again */
	uint64_t making;                        /* ... and the time it took to make the others */
	uint32_t shownWaits;                    /* submissions that waited for the display's copy of a surface they draw into */
	uint32_t heldWrites, prevWrites;        /* submissions that drew into the surface on the panel / the one before it, still held */
	uint32_t prevWaits, prevTimeouts;       /* ... of the latter, those that waited (gpu_scanout_wait=1), and those that gave up */
	uint64_t prevWaited, prevWaitedMax;     /* ns */
} gGPUStat;

/*
 * Where a submission stalls, per 5 s window (printed with the submissions summary), and any single one over 50 ms at once.
 * Under gGPULock, all of it: the time to take the lock is measured outside it and noted once it is held.
 */
enum { STALL_LOCK_WAIT, STALL_LOCK_HELD, STALL_RING_WAIT, STALL_SHOWN_WAIT, STALL_KINDS };
#define STALL_SAY_US 50000
static struct { uint64_t n, total, max, at; } gStall[STALL_KINDS];     /* us; at: uptime ms of the max */
static const char * const gStallName[STALL_KINDS] = { "LOCK WAIT", "LOCK HELD", "RING WAIT", "SHOWN WAIT" };

static void
stallNote(int kind, uint64_t ns, const char * program)
{
	uint64_t us = ns / NSEC_PER_USEC, now;

	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	gStall[kind].n++;
	gStall[kind].total += us;
	if (us >= gStall[kind].max) {
		gStall[kind].max = us;
		gStall[kind].at = now / NSEC_PER_MSEC;
	}
	if (us > STALL_SAY_US) {
		IOLog("HakiosGPU: STALL %s %llu us at %llu ms (program %s)\n", gStallName[kind], us, now / NSEC_PER_MSEC, program);
	}
}

/* gGPULock taken, the time it took noted; *heldFrom: when it was got (stallUnlock() notes how long it was held) */
static void
stallLock(uint64_t * heldFrom, const char * program)
{
	uint64_t began = mach_absolute_time(), ns;

	IOLockLock(gGPULock);
	*heldFrom = mach_absolute_time();
	absolutetime_to_nanoseconds(*heldFrom - began, &ns);
	stallNote(STALL_LOCK_WAIT, ns, program);
}

static uint64_t
heldNs(uint64_t heldFrom)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - heldFrom, &ns);
	return ns;
}

static void
stallUnlock(uint64_t heldFrom, const char * program)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - heldFrom, &ns);
	stallNote(STALL_LOCK_HELD, ns, program);
	IOLockUnlock(gGPULock);
}

/*
 * Boot-arg gpu_wait=N: how a wait for the core spends its time between two looks. 0: spinning 200 us (as before: a thread that
 * spins uses up its share and, with the processors busy, is not run again for a long while -- fences noticed a second late);
 * 1 (default): asleep until the core's interrupt wakes it (or, with no interrupt, 200 us); 2: asleep 200 us.
 */
static TUNABLE(uint32_t, gGPUWaitMode, "gpu_wait", 1);
#define GPU_FENCE_EVENTS 16
static int gGPUFenceEvents[GPU_FENCE_EVENTS];   /* the events a wait sleeps on, one for each fence modulo 16: the interrupt wakes the fences it finds done, not every waiter of every program */
static int gGPUFenceEvent;                      /* the event a wait sleeps on; the core's interrupt wakes it */

extern "C" void
hakios_gpu_irq_wake(void)
{
	thread_wakeup((event_t) &gGPUFenceEvent);
}

/* The core's interrupt found submission `fence` done: its waiters (and those of others on the same event: fence modulo 16) wake. */
extern "C" void
hakios_gpu_irq_wake_fence(uint32_t fence)
{
	thread_wakeup((event_t) &gGPUFenceEvents[fence % GPU_FENCE_EVENTS]);
}


/*
 * Who has the ring (boot-arg gpu_busywait=0 turns the sampling off). Each submission is noted as it is made -- the program, and where its
 * indirect buffers are in the GPU's address space and in ours -- and, in every wait for a fence, while the oldest unfinished submission has held
 * the core for more than 20 ms: the core is sampled (which blocks of it are busy, the indirect buffers it is reading, and by walking the packets from
 * the buffer's start to where it has read to, the packet it is in: a CP_WAIT_* there is the core waiting for something and not working) and one line
 * says so, "gpu busy-wait". And every time the waits look, the time since the last look is added to the program that holds the ring's head while the
 * window server has a submission behind it: "gpu ring held" in the 5 s line.
 */
#define GPU_SUBLOG 64
static struct gpu_sublog {
	uint32_t fence, pid, count;
	bool window_server;
	char name[17];
	uint64_t address[4];
	uint32_t words[4];
	const uint8_t * kernel[4];
} gSubLog[GPU_SUBLOG];
static uint32_t gBusyWaitOn = 0;   /* diagnostic sampler: gpu_busywait=1 turns it on (it costs CPU on every fence wait) */
static uint64_t gBusyWaitLast, gBusyWaitAt;            /* the last look, and the last line */
static uint32_t gBusyWaitLines;
static struct { char name[17]; uint64_t ns; } gHeld[8];

static const char *
packetName(uint32_t op)
{
	switch (op) {
	case 0x10: return "CP_NOP";
	case 0x12: return "CP_WAIT_MEM_WRITES";
	case 0x13: return "CP_WAIT_FOR_ME";
	case 0x14: return "CP_WAIT_MEM_GTE";
	case 0x15: return "CP_WAIT_REG_EQ";
	case 0x16: return "CP_WAIT_REG_GTE";
	case 0x1d: return "CP_SKIP_IB2_ENABLE_GLOBAL";
	case 0x26: return "CP_WAIT_FOR_IDLE";
	case 0x2c: return "CP_BLIT";
	case 0x30: return "CP_LOAD_STATE6_GEOM";
	case 0x32: return "CP_LOAD_STATE6_FRAG";
	case 0x33: return "CP_EXEC_CS";
	case 0x34: return "CP_LOAD_STATE6";
	case 0x38: return "CP_DRAW_INDX_OFFSET";
	case 0x3c: return "CP_WAIT_REG_MEM";
	case 0x3d: return "CP_MEM_WRITE";
	case 0x3e: return "CP_REG_TO_MEM";
	case 0x3f: return "CP_INDIRECT_BUFFER";
	case 0x43: return "CP_SET_DRAW_STATE";
	case 0x44: return "CP_COND_EXEC";
	case 0x46: return "CP_EVENT_WRITE";
	case 0x47: return "CP_COND_REG_EXEC";
	case 0x5c: return "CP_CONTEXT_REG_BUNCH";
	case 0x63: return "CP_SET_MODE";
	case 0x65: return "CP_SET_MARKER";
	case 0x6c: return "CP_SET_VISIBILITY_OVERRIDE";
	case 0x73: return "CP_MEM_TO_MEM";
	default: return NULL;
	}
}

/* The packet that holds dword POSITION of the stream of WORDS dwords at STREAM, as "OPCODE (+N dwords in)", walked from the start. */
static void
packetAt(const uint8_t * stream, uint32_t words, uint32_t position, char * out, size_t outSize)
{
	const volatile uint32_t * w = (const volatile uint32_t *) stream;
	uint32_t at = 0;

	snprintf(out, outSize, "?");
	if (stream == NULL || position >= words) {
		return;
	}
	hakios_gpu_to_memory((void *) stream, (uint64_t) words * 4);
	for (uint32_t steps = 0; at < words && steps < 100000; steps++) {
		uint32_t h = w[at], size, op = 0;
		bool t7 = (h >> 28) == 7;

		if (t7) {
			size = 1 + (h & 0x7fff);
			op = (h >> 16) & 0x7f;
		} else if ((h >> 28) == 4) {
			size = 1 + (h & 0x7f);
		} else {
			snprintf(out, outSize, "not a packet at dword %u (%#x)", at, h);
			return;
		}
		if (position < at + size) {
			const char * name = t7 ? packetName(op) : "register writes";

			if (name != NULL) {
				snprintf(out, outSize, "%s (dword %u of %u, packet of %u)", name, position - at, words, size);
			} else {
				snprintf(out, outSize, "opcode %#x (dword %u of %u, packet of %u)", op, position - at, words, size);
			}
			return;
		}
		at += size;
	}
}

/*
 * Boot-arg gpu_blame=0 turns off the line that says which program a stopped GPU was working for (default 1: log only, it never
 * signals or stops anything). When the core has stopped answering ("no answer", "the ring is full") the oldest unfinished
 * submission in gSubLog is the one the core was reading, and its program is named before the reset (which gives that submission
 * up): "gpu blame". The same program again within GPU_BLAME_S s says "repeats". Costs nothing outside a stop: the lookup walks
 * gSubLog once, there and only there. After oosexgang's e0a081ab (gpuOwnerNote/gpuStuckOwner/gpuBlame), without its 512-entry
 * table (gSubLog has the owner of the last 64 fences already) and without its SIGKILL of a repeat offender.
 */
#define GPU_BLAME_S 60
static TUNABLE(uint32_t, gGPUBlame, "gpu_blame", 1);
static int gGPUGuiltyPid;
static uint64_t gGPUGuiltyAt;
struct gpu_owner {
	uint32_t fence, pid;
	bool window_server;
	char name[17];
};

static bool
gpuStuckOwner(struct gpu_owner * owner)
{
	uint32_t last = hakios_gpu_last(), head;

	if (last == 0 || hakios_gpu_done(last)) {
		return false;
	}
	for (head = last; head > 1 && head + (GPU_SUBLOG - 1) > last && !hakios_gpu_done(head - 1); head--) {
	}
	const struct gpu_sublog * s = &gSubLog[head % GPU_SUBLOG];

	if (s->fence != head || s->pid == 0) {
		return false;
	}
	owner->fence = head;
	owner->pid = s->pid;
	owner->window_server = s->window_server;
	strlcpy(owner->name, s->name, sizeof(owner->name));
	return true;
}

static void
gpuBlame(const struct gpu_owner * owner, const char * why, bool recovered)
{
	uint64_t now, ns = 0;
	bool again;

	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	again = (int)owner->pid == gGPUGuiltyPid && gGPUGuiltyAt != 0 && now - gGPUGuiltyAt < (uint64_t)GPU_BLAME_S * NSEC_PER_SEC;
	ns = gGPUGuiltyAt != 0 ? now - gGPUGuiltyAt : 0;
	gGPUGuiltyPid = (int)owner->pid;
	gGPUGuiltyAt = now;
	IOLog("HakiosGPU: gpu blame: the GPU stopped (%s) with %s[%u] the oldest unfinished submission, fence %u%s; the core was %s (log only: nothing is signalled)\n",
	    why, owner->name, owner->pid, owner->fence, owner->window_server ? ", the window server's" : "", recovered ? "reset" : "not reset");
	if (again) {
		IOLog("HakiosGPU: gpu blame: repeats: %s[%u] stopped it again, %llu s after the last time (within %d s)\n", owner->name, owner->pid, ns / NSEC_PER_SEC, GPU_BLAME_S);
	}
}

/* the core has stopped answering: the owner is taken first (a reset gives its submission up), the state put down, the reset tried, and then the blame */
static void
gpuStopped(const char * why)
{
	struct gpu_owner owner;
	bool have = gGPUBlame != 0 && gpuStuckOwner(&owner);

	hakios_gpu_report(why);
	gGPUReported = !hakios_gpu_recover();
	if (have) {
		gpuBlame(&owner, why, !gGPUReported);
	}
}

static void
busyWaitLook(void)
{
	static const char * const blocks[24] = { "CX-AHB", "CP-AHB", "CP", "DBGC", "VBIF", "TSE", "RAS", "RB", "CCU", "A2D", "LRZ", "COM_DCOM",
		"PC_DCALL", "PC_VSD", "TESS", "VFD", "VPC", "UCHE", "SP", "TPL1", "VSC", "HLSQ", "GPU-ign-CP", "GPU-ign" };
	uint32_t last, head;
	uint64_t now, ns, t[8], f[8];

	if (!gBusyWaitOn) {
		return;
	}
	last = hakios_gpu_last();
	if (last == 0 || hakios_gpu_done(last)) {
		gBusyWaitLast = 0;
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	for (head = last; head > 1 && head > last - (GPU_SUBLOG - 1) && !hakios_gpu_done(head - 1); head--) {
	}
	struct gpu_sublog * s = &gSubLog[head % GPU_SUBLOG];

	if (s->fence != head) {
		return;
	}
	/* the ring held by a program that is not the window server while the window server has a submission behind it: the time since the last look */
	if (gBusyWaitLast != 0 && !s->window_server) {
		bool behind = false;

		for (uint32_t g = head + 1; g <= last && g - head < GPU_SUBLOG; g++) {
			behind = behind || (gSubLog[g % GPU_SUBLOG].fence == g && gSubLog[g % GPU_SUBLOG].window_server);
		}
		if (behind) {
			uint64_t dt = MIN(now - gBusyWaitLast, 10 * NSEC_PER_MSEC);
			int slot = -1;

			for (int i = 0; i < 8; i++) {
				if (gHeld[i].name[0] != 0 && strncmp(gHeld[i].name, s->name, 16) == 0) {
					slot = i;
					break;
				}
				if (slot < 0 && gHeld[i].name[0] == 0) {
					slot = i;
				}
			}
			if (slot >= 0) {
				strlcpy(gHeld[slot].name, s->name, sizeof(gHeld[slot].name));
				gHeld[slot].ns += dt;
			}
		}
	}
	gBusyWaitLast = now;
	hakios_gpu_fence_times(head, f);
	if (f[2] == 0 || now - f[2] < 20 * NSEC_PER_MSEC || now - gBusyWaitAt < 20 * NSEC_PER_MSEC || gBusyWaitLines >= 300) {
		return;
	}
	ns = now - f[2];
	gBusyWaitAt = now;
	gBusyWaitLines++;
	hakios_gpu_sample(t);
	{
		char busy[200] = "", in1[120] = "?", in2[120] = "?";
		size_t n = 0;
		uint32_t queued = 0, mine = 0;

		for (int b = 0; b < 24; b++) {
			if ((t[0] >> b) & 1) {
				n += (size_t) snprintf(busy + n, sizeof(busy) - n, " %s", blocks[b]);
			}
		}
		for (uint32_t i = 0; i < s->count && i < 4; i++) {
			if (t[1] >= s->address[i] && t[1] < s->address[i] + 4ull * s->words[i] + 4) {
				uint32_t position = s->words[i] >= t[2] ? (uint32_t) (s->words[i] - t[2]) : 0;

				packetAt(s->kernel[i], s->words[i], position, in1, sizeof(in1));
			}
		}
		if (t[3] != 0) {
			snprintf(in2, sizeof(in2), "ib2 at %#llx, %llu dwords to read", t[3], t[4]);
		} else {
			snprintf(in2, sizeof(in2), "no ib2");
		}
		for (uint32_t g = head + 1; g <= last && g - head < GPU_SUBLOG; g++) {
			queued++;
			mine += (gSubLog[g % GPU_SUBLOG].fence == g && gSubLog[g % GPU_SUBLOG].window_server) ? 1 : 0;
		}
		IOLog("HakiosGPU: gpu busy-wait: executing %s pid %u submission %u for %llu ms (ring write to now); rbbm %#llx, blocks busy:%s; ib1 at %#llx with %llu dwords "
		    "to read, in %s; %s; rptr %llu wptr %llu; %u submissions behind it, %u of the window server's\n", s->name, s->pid, head, ns / NSEC_PER_MSEC, t[0], busy, t[1], t[2], in1,
		    in2, t[5], t[7], queued, mine);
	}
}

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (uint32_t iter = 0;; iter++) {
		if (hakios_gpu_done(fence)) {
			if (iter != 0) {
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
				hakios_gpu_noticed(fence);
			}
			return true;
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		const uint32_t askUs = gGPUPool2 == 0 ? GPU_ASK_AGAIN_US : iter < 8 ? 50 : iter < 16 ? 100 : GPU_ASK_AGAIN_US;

		IOLockUnlock(gGPULock);
		if (gGPUWaitMode == 0) {
			delay_for_interval(askUs, NSEC_PER_USEC);
		} else {
			/* asleep: the wait is put down first and the core looked at again, so that an interrupt in between is not lost */
			assert_wait_timeout((event_t) &gGPUFenceEvents[fence % GPU_FENCE_EVENTS], THREAD_UNINT, (gGPUWaitMode == 1 && hakios_gpu_irq_on()) ?
			    (gGPUBackstopUs > askUs ? gGPUBackstopUs : askUs) : askUs, NSEC_PER_USEC);
			if (hakios_gpu_done(fence)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
		IOLockLock(gGPULock);
		hakios_gpu_watchdog();
		busyWaitLook();
	}
	/*
	 * A wait of a second or more that came to nothing: the core has stopped answering. What it
	 * and its SMMU context say is put down, and then, with boot-arg gpu_recover=1, the core is
	 * reset and started again, which gives up the submission that hung and leaves later ones
	 * the core's own. Without that -- or if it does not work -- nothing is waited for again in
	 * this run: a GPU that may yet write memory of ours is given nothing more. Either way this
	 * wait has failed, and says so: the submission did not finish.
	 */
	if (milliseconds >= 1000 && !gGPUReported) {
		gpuStopped("no answer");
	}
	return false;
}

/*
 * With two rings: every one of `fences` (0s left out) done, in `milliseconds` together -- as gpuWait, of which this is
 * one call a fence, each with what is left of the time.
 */
static bool
gpuWaitList(const uint32_t * fences, unsigned count, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), ns, used;

	for (unsigned i = 0; i < count; i++) {
		if (fences[i] == 0) {
			continue;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
		used = ns / NSEC_PER_MSEC;
		if (!gpuWait(fences[i], used < milliseconds ? milliseconds - used : 0)) {
			return false;
		}
	}
	return true;
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint32_t fence = surface->drawn;
	bool done = true;

	if (fence != 0 && gGPULock != NULL) {
		IOLockLock(gGPULock);
		done = !hakios_gpu_ready() || gpuWait(fence, milliseconds);
		IOLockUnlock(gGPULock);
	}
	return done;
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left, end;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	/* the seconds are the caller's: a number too big to be nanoseconds is a time far ahead (or far behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) || __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;                       /* (the clock's reading is never negative: this is past) */
	}
	left = end - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	(void)PE_parse_boot_argn("gpu_fair_ms", &gGPUFairMs, sizeof(gGPUFairMs));
	(void)PE_parse_boot_argn("gpu_prio", &gGPUPrioMs, sizeof(gGPUPrioMs));
	(void)PE_parse_boot_argn("gpu_busywait", &gBusyWaitOn, sizeof(gBusyWaitOn));
	gGPUPrioMs = MIN(gGPUPrioMs, 200u);
	hakios_sleep_stats_start();                    /* (boot-arg sleep_stats=0: off; bsd/dev/board/sleep_stats.c) */
	hakios_cputop_start();                         /* (boot-arg cputop=S: who the CPUs work for; bsd/dev/board/cputop.c) */
	gGPUFairMs = MIN(gGPUFairMs, 500u);             /* (a wait of a second is taken for a GPU that has stopped: gpuWait) */
	gGPULock = IOLockAlloc();
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
}

/* The run is ending (board/adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	IOLockLock(gGPULock);
	hakios_gpu_stop();
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	bool                            client;         /* the client's own pages (no kernel view: out of the cache by their physical addresses) */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	uint64_t                        flushSize;      /* what of it is pushed out of the cache, when not all (0: all) */
	IOMemoryMap *                   map;            /* a kHakiosHost buffer's pages in the kernel (for the cache pushes) */
	uint32_t                        flushed;        /* the submission (fFlushes) that last looked at it for the cache: once a submission */
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	IOMemoryMap *                   map;            /* gpu_buffer's */
	MiniIOSurface *                 surface;
	bool                            client;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                64

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
};
#define GPU_KEPT                96              /* array size; the limit in use is gpuKeptMax() */
#define GPU_KEPT_BYTES          (192ull << 20)  /* (gpu_pool2=0: 160 MB, see gpuKeptBytes()) */
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEEP_FROM           (16u << 10)     /* bytes: smaller ones are not worth it (gpu_pool2=0: 256 KB, see gpuKeepFrom()) */
static inline uint32_t gpuKeptMax(void) { return gGPUPool2 != 0 ? GPU_KEPT : 48; }
static inline uint64_t gpuKeptBytes(void) { return gGPUPool2 != 0 ? GPU_KEPT_BYTES : (160ull << 20); }
static inline uint32_t gpuKeepFrom(void) { return gGPUPool2 != 0 ? GPU_KEEP_FROM : (256u << 10); }
/* boot-arg flip_settle (default 1; MiniIOMobileFramebuffer.cpp reads the same one): the wait for the display's copy of a surface
 * (submit() below) looks again at once before its first 100 us sleep, the copy often being done by then; flip_settle=0: sleeps first, as before */
static TUNABLE(uint32_t, gGPUFlipSettle, "flip_settle", 1);
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	bool                    fClosed;                /* clientClose() gives everything back: nothing more is made (under gGPULock) */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fFlushes;               /* submissions that pushed buffers out of the cache (gpu_buffer.flushed; never 0) */
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	uint32_t                fLastFence;             /* this client's last submission */
	char                    fProcName[17];
	uint32_t                fPid;
	uint32_t                fLogLines;              /* kHakiosLog lines taken from this client (at most HAKIOS_LOG_LINES) */
	bool                    fYields;                /* ... which the next waits for (gpu_fair_ms): not the window server */
	struct gpu_left         fLeft[GPU_LEFT];
	uint32_t                fLeftCount;
	struct gpu_kept         fKept[GPU_KEPT];
	uint64_t                fKeptBytes;

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
	    uint64_t shift = 0, uint64_t length = 0);
	void freeBuffer(struct gpu_buffer * b);
	void dropUserMaps(MiniIOSurface * s, IOMemoryDescriptor * owner);
	void giveBack(void);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags);
	IOReturn hostBuffer(struct hakios_host * request);
	IOReturn userBuffer(struct hakios_user_memory * request);
	void dropKept(struct gpu_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn clientSurfaceBuffer(MiniIOSurface * s, struct hakios_surface * request, uint64_t began);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct hakios_show * request);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

/* The names of the processes that have opened the GPU, each once, for the 5 s line (adreno_a618.c): the boot's first
 * minutes are gone from the log that comes back, and a process's first connection with them. */
static char gGpuClients[384];

static void
gpu_client_named(const char * name)
{
	char key[40];

	snprintf(key, sizeof(key), ",%s,", name);
	if (strnstr(gGpuClients, key, sizeof(gGpuClients)) == NULL && strlen(gGpuClients) + strlen(key) < sizeof(gGpuClients)) {
		if (gGpuClients[0] == 0) {
			strlcpy(gGpuClients, key, sizeof(gGpuClients));
		} else {
			strlcat(gGpuClients, key + 1, sizeof(gGpuClients));
		}
	}
}

extern "C" const char *
hakios_gpu_clients(void)
{
	return gGpuClients;
}

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/* (held: the requests that wire its pages name it, and a request from whoever has the connection may come after it is gone) */
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	{
		char name[32] = "";

		proc_name(proc_selfpid(), name, sizeof(name));
		fYields = strcmp(name, "backboardd") != 0;
		strlcpy(fProcName, name, sizeof(fProcName));
		fPid = (uint32_t) proc_selfpid();
		/* (which processes open the GPU: an application's own lines may reach no log -- its sandbox -- and this says
		 * whether it got as far as a Metal device at all) */
		IOLog("gpu: a connection for %s[%u]\n", fProcName, fPid);
		gpu_client_named(fProcName);
	}
	return fBuffers != NULL;
}

/*
 * A buffer that is an IOSurface's memory is given back (with the lock held): the mappings of its memory that this connection still
 * lists (IOUserClient::mappings, which IOConnectMapMemory64 puts them in) are let go with it.
 *
 * Why: the program unmaps with IOConnectUnmapMemory64, and XNU finds the mapping to take away by asking this driver for the buffer's
 * memory and making a mapping "by reference" of it in the program's task (kIOMapReference | kIOMapAnywhere): which takes the first
 * mapping of those pages in that task that is merely compatible, not the one at the address given (IOMemoryDescriptor::makeMapping,
 * IOMemoryMap::copyCompatible, which skips the address for kIOMapAnywhere). The surface's own view in the same program (a client's
 * mapping of the whole memory, MiniIOSurface addRef) comes first in the list and holds the buffer's range, so it is what is found, as
 * a mapping inside it: the program's mapping of the buffer is not the one taken out of this connection's list, and it stays there,
 * with its hold on the memory and, being made inside the surface's view (its fSuperMap), the view's as well. When the surface and
 * the buffer are both given back the memory is still held twice, for as long as the program keeps its connection: the window
 * server's, for the whole run (run 223150: ~450 surfaces, 1.2 GB, backboardd's footprint 1.9 GB; the 5 s line's "still held after
 * its surface went" always said 2 holders). The buffer is being given back: the program has no use for a mapping of it.
 */
void
HakiosGPUUserClient::dropUserMaps(MiniIOSurface * s, IOMemoryDescriptor * owner)
{
	OSIncrementAtomic((volatile SInt32 *) &s->gpuClosed);
	if (!gGPUDropMaps || owner == NULL) {
		return;
	}
	/*
	 * The mappings are found by the memory alone, not by the buffer: if this connection has a buffer of the same surface
	 * again (taken anew while this one was left for the GPU to finish -- reap() -- or while freeBuffer() waited with the lock
	 * let go), its live mapping is one of them and must stay. Then all are left to that buffer's own close, which lets them
	 * all go. (A connection that is closing has nothing live left: no look.)
	 */
	if (!fClosed) {
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
				return;
			}
		}
	}
	for (unsigned n = 0; n < 32; n++) {
		IOMemoryMap * map = removeMappingForDescriptor(owner);

		if (map == NULL) {
			break;
		}
		static uint32_t said;

		OSIncrementAtomic((volatile SInt32 *) &s->gpuStale);
		gStaleMaps++;
		gStaleMapBytes += (int64_t) map->getLength();
		if (said++ < 16) {
			char procname[32] = "?";

			proc_selfname(procname, sizeof(procname));
			IOLog("HakiosGPU: %s[%d] gave back the buffer of surface %u (%ux%u, %llu bytes) with its mapping still listed (%llu bytes at %#llx): "
			    "let go with it (%lld so far)\n", procname, proc_selfpid(), s->sid, s->info.width, s->info.height,
			    (uint64_t) owner->getLength(), (uint64_t) map->getLength(), (uint64_t) map->getAddress(), gStaleMaps);
		}
		map->release();
	}
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * slot)
{
	/*
	 * gpuWait() below lets go of the lock: take the buffer out of its handle first and work on a copy, so that
	 * a second close of the same handle (or the client's closing) cannot free the same memory and address twice.
	 */
	struct gpu_buffer saved = *slot;
	struct gpu_buffer * b = &saved;

	slot->memory = NULL;
	slot->surface = NULL;
	slot->map = NULL;
	slot->client = false;
	fBufferCount--;
	fBufferBytes -= b->size;
	gAllBuffers--;
	gAllBufferBytes -= (int64_t) b->size;

	bool busy = hakios_gpu_ready() && b->fence != 0 && !hakios_gpu_done(b->fence);
	bool stuck = false;     /* the GPU may still reach the pages: they stay wired, and the buffer's own */

	if (busy && fLeftCount == GPU_LEFT) {
		busy = !gpuWait(b->fence, 1000);        /* (nowhere to keep it: this one is waited for) */
	}
	if (busy && fLeftCount < GPU_LEFT) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		gLeftBytes += (int64_t) b->size;
		left->map = b->map;
		left->surface = b->surface;
		left->client = b->client;
		left->address = b->address;
		left->size = b->size;
		left->fence = b->fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			/*
			 * The GPU may still write it, its SMMU mapping is left: the pages under it are kept for good -- the buffer's own
			 * memory (for a surface made around its maker's memory that is the snapshot or the maker's pages, not the
			 * surface's state page), and the surface itself, whose going would free the snapshot and let the maker's
			 * pages go
			 */
			b->memory->retain();
			stuck = true;
			gStuckBytes += (int64_t) b->size;
			if (b->surface != NULL) {
				b->surface->retain();
			}
			if (said++ < 8) {
				IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && !b->client && hakios_gpu_ready() &&
		    keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (hakios_gpu_ready()) {
			if (hakios_gpu_unmap(b->address, b->size)) {
				hakios_gpu_address_free(b->address, b->size);
			} else {
				if (b->memory != NULL) { stuck = true; gStuckBytes += (int64_t) b->size; b->memory->retain(); }    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		const int64_t wireBefore = (int64_t) vm_page_wire_count;
		const bool pageable = b->memory != NULL && !b->client && b->surface == NULL && b->map == NULL;

		if (b->surface != NULL) {
			dropUserMaps(b->surface, b->surface->client == NULL ? (IOMemoryDescriptor *) b->surface->memory : b->memory);
		}
		if (b->map != NULL) {
			b->map->release();
		}
		if (b->memory != NULL) {
			/*
			 * The memory gemNew made was wired by prepare(): unwired here, by name, whatever else still holds the descriptor
			 * (a mapping in a program that has not let go yet keeps it alive, and then its pages stayed wired for as long: run
			 * 000453, a gigabyte of IOKit-tagged wired pages with no buffer or descriptor to show for it).
			 */
			if (!stuck && gGPUUnwire && !b->client && b->surface == NULL && !(b->flags & GPU_BUFFER_HOST)) {
				b->memory->complete();
			}
			b->memory->release();
		}
		if (pageable) {
			gGemFreedWire += (int64_t) vm_page_wire_count - wireBefore;
			gGemFreed++;
		}
		if (b->surface != NULL) {
			MiniIOSurfaceDrop(b->surface);
		}
	}
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];
		bool leftStuck = false;

		if (hakios_gpu_ready() && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && !left->client && hakios_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (hakios_gpu_ready()) {
			if (hakios_gpu_unmap(left->address, left->size)) {
				hakios_gpu_address_free(left->address, left->size);
			} else {
				if (left->memory != NULL) { leftStuck = true; gStuckBytes += (int64_t) left->size; left->memory->retain(); } /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
			}
		}
		if (left->surface != NULL) {
			dropUserMaps(left->surface, left->surface->client == NULL ? (IOMemoryDescriptor *) left->surface->memory : left->memory);
		}
		if (left->map != NULL) {
			left->map->release();
		}
		if (left->memory != NULL) {
			if (gGPUUnwire && !left->client && left->surface == NULL && !(left->flags & GPU_BUFFER_HOST) && !leftStuck) {
				left->memory->complete();
			}
			left->memory->release();
		}
		if (left->surface != NULL) {
			MiniIOSurfaceDrop(left->surface);
		}
		gLeftBytes -= (int64_t) left->size;
		*left = fLeft[--fLeftCount];
	}
}

/*
 * Everything of the client's given back, with the lock held (which freeBuffer() may let go of for a while): its buffers,
 * those given back early that the GPU is done with now, and those kept for it.
 */
void
HakiosGPUUserClient::giveBack(void)
{
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			freeBuffer(&fBuffers[i]);
		}
	}
	reap();
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		dropKept(&fKept[i]);
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		/*
		 * Closed before anything is given back, not after: the waits here and in freeBuffer() let go of the lock, and a call
		 * on its way that took it then put its buffer into a place already passed, which nobody gave back -- wired pages,
		 * GPU addresses and a surface held for good. Now nothing is put into the table once this is set (newBuffer,
		 * gemNew) and nothing more is kept (keep).
		 */
		fClosed = true;
		/*
		 * what the client had the GPU do last may still be going on, in these buffers (its own last submission: every fence
		 * of its buffers is one of its own. Not all the GPU had been given -- another program's second of work queued behind
		 * it was waited for here, and then said to be a GPU that had stopped answering, reset or given up for the run)
		 */
		if (hakios_gpu_ready() && fLastFence != 0) {
			gpuWait(fLastFence, 1000);
		}
		giveBack();
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{
	if (fBuffers != NULL) {
		/*
		 * (what is still here: a buffer given back by a call that was waiting for the GPU while the client closed -- early,
		 * to be freed once the GPU is done -- or everything, for a client that never was closed. Given back as at close;
		 * the table is empty after clientClose() otherwise, as nothing is put into it once it has closed.)
		 */
		if (gGPULock != NULL) {
			IOLockLock(gGPULock);
			fClosed = true;
			giveBack();
			IOLockUnlock(gGPULock);
		}
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle,
    uint64_t shift, uint64_t length)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;

	/*
	 * (the client has closed: clientClose() is giving its buffers back, or has, and one put in now -- the memory of a call
	 * that was on its way, prepared before the lock was taken -- would be nobody's to give back: wired pages, GPU addresses
	 * and a surface held for good. The caller undoes what it made, as for no room.)
	 */
	if (fClosed) {
		return NULL;
	}
	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL || (b->address = hakios_gpu_address(size)) == 0) {
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		}
		return NULL;
	}
	for (uint64_t offset = 0; offset < size && mapped; offset += 4096) {
		IOByteCount got = 0;
		addr64_t phys;

		/*
		 * `shift`: memory that does not start on a page of the GPU's (a program's own, which a
		 * surface was made around): GPU page n holds the physical page that byte n * 4096 - shift
		 * of the memory is in, so the memory's first byte is at the buffer's `shift`. No byte past
		 * `length` is asked for: the last page is the one the last byte is in.
		 */
		if (shift != 0 || length != 0) {
			uint64_t at = offset > shift ? offset - shift : 0;

			if (length != 0 && at >= length) {
				at = length - 1;
			}
			phys = memory->getPhysicalSegment(from + at, &got, kIOMemoryMapperNone) & ~(addr64_t) 4095;
		} else {
			phys = memory->getPhysicalSegment(from + offset, &got, kIOMemoryMapperNone);
		}

		mapped = phys != 0 && hakios_gpu_map(b->address + offset, phys, flags & MSM_BO_GPU_READONLY);
	}
	hakios_gpu_mapped();
	if (!mapped) {
		(void)hakios_gpu_unmap(b->address, size);
		hakios_gpu_address_free(b->address, size);
		IOLog("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	b->flushSize = 0;
	b->flushed = 0;
	b->surface = NULL;
	b->map = NULL;
	b->client = false;
	fBufferCount++;
	fBufferBytes += size;
	gAllBuffers++;
	gAllBufferBytes += (int64_t) size;
	return b;
}

/* With the lock held. */
void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	bool stuck = false;

	if (k->memory == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		if (hakios_gpu_unmap(k->address, k->size)) {
			hakios_gpu_address_free(k->address, k->size);
		} else {
			stuck = true;
			gStuckBytes += (int64_t) k->size;
			k->memory->retain();    /* (the 3D core may still reach them: the pages, and the addresses, stay its own) */
		}
	}
	if (!stuck && gGPUUnwire && !(k->flags & GPU_BUFFER_HOST)) {
		k->memory->complete();  /* (kept ones are the kernel's own pageable buffers, wired by gemNew's prepare()) */
	}
	k->memory->release();
	k->memory = NULL;
	fKeptBytes -= k->size;
	gAllKeptBytes -= (int64_t) k->size;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags)
{
	if (flags & GPU_BUFFER_HOST) {
		return false;                   /* the program's own pages: never another's */
	}
	if (fClosed) {
		return false;                   /* (the kept ones were given back as the client closed: none is kept after) */
	}
	struct gpu_kept * place = NULL;

	if (gGPUKeep == 0 || size < gpuKeepFrom() || size > gpuKeptBytes() / 4 || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;

		place = NULL;
		for (uint32_t i = 0; i < gpuKeptMax(); i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (oldest == NULL || fKept[i].since < oldest->since) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && fKeptBytes + size <= gpuKeptBytes()) {
			break;
		}
		dropKept(oldest);
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	fKeptBytes += size;
	gAllKeptBytes += (int64_t) size;
	return true;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	if (fClosed) {
		IOLockUnlock(gGPULock);
		return kIOReturnNotOpen;                /* (nothing is put in the table once the client has closed: newBuffer) */
	}
	struct gpu_kept * found = NULL;
	uint64_t old;

	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began - k->since > old) {
			dropKept(k);
		}

		if (k->memory != NULL && k->size == size && k->flags == request->flags && (found == NULL || k->since > found->since)) {
			found = k;
		}
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = found->size;
			b->flags = found->flags;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += size;
			gAllBuffers++;
			gAllBufferBytes += (int64_t) size;
			request->handle = h + 1;
			found->memory = NULL;
			fKeptBytes -= size;
			gAllKeptBytes -= (int64_t) size;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2 && b->kernel != NULL) {
				bzero(b->kernel, (size_t) b->size);
			}
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(gGPULock);
	/*
	 * The memory is no task's (pageable, wired here by prepare(), mapped only into the client that asks for it), not
	 * the kernel's: kernel buffers come from the kernel's shared data range, which the Metal clients' buffers filled until
	 * every allocation of the system's, IOSurfaces' too, failed with KERN_NO_SPACE. The zeroes are pushed out of the cache
	 * through a passing kernel mapping.
	 */
	const int64_t wireBefore = (int64_t) vm_page_wire_count;
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(NULL, kIODirectionInOut | kIOMemoryPageable |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
	if (memory != NULL && memory->prepare() != kIOReturnSuccess) {
		memory->release();
		memory = NULL;
	}
	if (memory != NULL) {
		IOMemoryMap * passing = memory->map(kIOMapAnywhere | kIOMapDefaultCache);
		if (passing != NULL) {
			bzero((void *) passing->getVirtualAddress(), (size_t) size);
			hakios_gpu_to_memory((void *) passing->getVirtualAddress(), size);
			passing->release();
		}
	}
	if (memory != NULL) {
		gGemMadeWire += (int64_t) vm_page_wire_count - wireBefore;
		gGemMade++;
	}
	if (memory == NULL) {
		/* Why: the same size from the kernel's shared data range directly, for its error */
		static uint32_t asked;
		if (asked++ < 6) {
			vm_offset_t probe = 0;
			kern_return_t kr = kmem_alloc(kernel_map, &probe, (vm_size_t) size, (kma_flags_t)(KMA_DATA_SHARED | KMA_ZERO), VM_KERN_MEMORY_IOKIT);
			IOLog("HakiosGPU: kmem_alloc of the same %llu bytes: %d; free pages %u, wired %u\n", size, kr, vm_page_free_count,
			    vm_page_wire_count);
			if (kr == KERN_SUCCESS) {
				kmem_free(kernel_map, probe, (vm_size_t) size);
			}
		}
		IOLog("HakiosGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size, fBufferCount,
		    fBufferBytes >> 20);
		return kIOReturnNoMemory;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = NULL;               /* (no kernel mapping is kept: gpu_cached=1 and gpu_keep=2 have nothing to clear) */
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::hostBuffer(struct hakios_host * request)
{
	const uint64_t start = trunc_page_64(request->address), end = round_page_64(request->address + request->bytes);
	const uint64_t from = request->address - start, size = (request->bytes + 4095) & ~4095ull;
	struct gpu_buffer * b;
	IOMemoryDescriptor * memory;
	IOReturn ret;

	/*
	 * (the size before it is rounded: bytes within 4095 of 2^64 round to a size of 0, which passed, and the GPU address
	 * given for it was given again to the next buffer)
	 */
	if (request->bytes == 0 || request->bytes > GPU_BUFFER_MAX || (request->address & 4095) != 0 || size == 0 ||
	    size > GPU_BUFFER_MAX || end <= start) {
		return kIOReturnBadArgument;
	}
	memory = IOMemoryDescriptor::withAddressRange(start, end - start, kIODirectionInOut, fTask);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	if ((ret = memory->prepare()) != kIOReturnSuccess) {
		memory->release();
		return ret;
	}
	IOMemoryMap * map = memory->map(kIOMapAnywhere);       /* the kernel's view, to push the program's writes out of the cache */
	if (map == NULL) {
		memory->complete();
		memory->release();
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, from, size, GPU_BUFFER_HOST | (request->flags & MSM_BO_GPU_READONLY), &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->map = map;
		b->kernel = (uint8_t *) map->getVirtualAddress() + from;
		b->flushSize = request->bytes;
		b->seen = true;                 /* the program writes it whenever it likes: pushed out for every submission */
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		map->release();
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopyForCaller(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		return clientSurfaceBuffer(s, request, began);
	}
	size = round_page_64(s->info.allocSize);
	memory = IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	/*
	 * (the GPU's buffer runs past the surface: freedreno lays an image out with its height aligned to four
	 * rows, and SpringBoard's 2622x1206 surfaces -- 1208 rows of 10496 bytes -- were refused for wanting
	 * 14 KB more than they have; the pages past the end repeat the last one, as for a program's memory)
	 */
	uint64_t mapped = round_page_64(size + 4 * (uint64_t)s->info.bytesPerRow) + PAGE_SIZE;

	/* (`mapped', not `size': the length of a row is the program's word, and four of them could take the whole address space) */
	if (memory == NULL || size == 0 || mapped > GPU_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = mapped;
	request->offset = s->info.offset;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	request->compressed = s->compressed ? 1 : 0;
	request->flagOffset = s->compressed ? s->ubwc.flag_offset : 0;
	request->flagPitch = s->compressed ? s->ubwc.flag_pitch : 0;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(s->memory, PAGE_SIZE, mapped, 0, &request->handle, 0, size)) != NULL) {
		b->memory = memory;
		b->kernel = s->kbase + PAGE_SIZE;
		b->flushSize = size;
		b->surface = s;
		gGPUStat.surfaces++;
		OSIncrementAtomic((volatile SInt32 *) &s->gpuMade);
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * A surface made around memory of a program's own (IOSurfaceAddress): its pages are held in place
 * already (MiniIOSurface's prepare()), so they are entered into the GPU's address space as they
 * are. The memory need not start on a page of the GPU's: the buffer starts on the page its first
 * byte is in, and the pixels at that byte's place in it, which goes back to the program as more of
 * the offset. The rows are the program's and the GPU may not take them; that is for the program's
 * side to see in the description (rowBytes). iconservicesagent and SpringBoard hand the window
 * server every icon this way; refused, the home screen's draws had no textures and it stayed black.
 */
IOReturn
HakiosGPUUserClient::clientSurfaceBuffer(MiniIOSurface * s, struct hakios_surface * request, uint64_t began)
{
	struct gpu_buffer * b = NULL;
	uint64_t length = s->info.allocSize, shift = s->clientAddress & 4095, size;

	/* (a page more than the memory: freedreno lays an image out with its height aligned to four
	 * rows, and a 41-row icon was refused for wanting 44; the page past the end repeats the last
	 * one of the memory, so whatever reads there reads the program's own bytes) */
	size = round_page_64(shift + length) + PAGE_SIZE;
	if (length == 0 || size > GPU_BUFFER_MAX) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = (uint32_t) (s->info.offset + shift);
	if (gGPUClientSnapshot && s->kpixels != NULL) {          /* (as the copy below will be) */
		request->size = round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE;
		request->offset = (uint32_t) s->info.offset;
	}
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	request->compressed = 0;                /* (a program's own memory is never the screen's compressed surface) */
	request->flagOffset = 0;
	request->flagPitch = 0;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		MiniIOSurfaceDrop(s);
	} else if (gGPUClientSnapshot && s->snapshot != NULL) {
		/* the copy made with the surface (MiniIOSurface.h `snapshot`), again if its maker has written it since */
		IOBufferMemoryDescriptor * copy = s->snapshot;

		s->refreshSnapshot();   /* (again if its maker has written it since; with snap_hold, not while a writer holds it) */
		uint64_t mapped = copy->getLength();

		request->size = mapped;
		request->offset = (uint32_t) s->info.offset;
		if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
			copy->retain();
			b->memory = copy;
			b->kernel = (uint8_t *) copy->getBytesNoCopy();
			b->surface = s;
			b->seed = s->snapshotSeed;
			gGPUStat.surfaces++;
			OSIncrementAtomic((volatile SInt32 *) &s->gpuMade);
		}
	} else if (gGPUClientSnapshot && s->kpixels != NULL) {
		/*
		 * (boot-arg gpu_client_snapshot, default 1) The pixels as they are now, copied into memory of the GPU's
		 * own, rather than the program's pages themselves: iconservicesagent hands the window server an icon
		 * made around its own memory and then draws the next picture -- a label -- into that same memory, and the
		 * icons on the home screen had the labels of other icons in their lower part. The
		 * window server takes such a surface when it has been drawn; what it is to show is what was there then.
		 */
		IOBufferMemoryDescriptor * copy = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared | (gGPUCached ? 0 : kIOMapWriteCombineCache),
		    (vm_size_t) round_page_64(length + 4 * (uint64_t) s->info.bytesPerRow) + PAGE_SIZE, PAGE_SIZE);

		if (copy != NULL) {
			uint64_t mapped = copy->getLength();

			memcpy(copy->getBytesNoCopy(), s->kpixels, (size_t) length);
			request->size = mapped;
			request->offset = (uint32_t) s->info.offset;
			if ((b = newBuffer(copy, 0, mapped, 0, &request->handle)) != NULL) {
				b->memory = copy;
				b->kernel = (uint8_t *) copy->getBytesNoCopy();
				b->surface = s;
				gGPUStat.surfaces++;
				OSIncrementAtomic((volatile SInt32 *) &s->gpuMade);
			} else {
				copy->release();
			}
		}
	} else if ((b = newBuffer(s->client, 0, size, s->clientReadOnly ? MSM_BO_GPU_READONLY : 0, &request->handle, shift,
	    length)) != NULL) {
		/* (pages its maker may only read are the GPU's to read only: it reaches them past the maker's mapping, and they
		 * may be a file's, shared with every other program that maps it) */
		s->client->retain();
		b->memory = s->client;
		b->kernel = s->kpixels;
		b->flushSize = length;
		b->surface = s;
		gGPUStat.surfaces++;
		OSIncrementAtomic((volatile SInt32 *) &s->gpuMade);
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space, and seen by the kernel through a mapping of its own (for the
 * cache: they are ordinary memory, pushed out of this processor's cache at every submission that
 * names them). Vulkan's VK_EXT_external_memory_host over it (Turnip, components/metal/tools/mesa/darwin-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
HakiosGPUUserClient::userBuffer(struct hakios_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* pages the client may only read (a window server's view of another program's backing store): the GPU reads them only */
	IOReturn prepared = kIOReturnNoMemory;
	for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
		    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
		if (memory == NULL) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no descriptor\n", request->address, request->size);
			return kIOReturnNoMemory;
		}
		prepared = memory->prepare();
		if (prepared != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		} else if (pass == 1) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;             /* (its pages unwired as it goes: IOGeneralMemoryDescriptor::free) */
		b->kernel = NULL;
		b->client = true;
		b->seen = true;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		memory->complete();
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		/*
		 * The address the buffer was given when it was made, and the buffer's until it is
		 * given back. Nothing here ever moves a live buffer, so a caller may ask once and
		 * keep the answer -- which is what freedreno does (fd_bo_init_common).
		 */
		request->value = b->address;
	} else if (request->info == MSM_INFO_SET_IOVA) {
		/*
		 * Where a buffer goes is not the program's to choose here: every client is in the
		 * one SMMU context 0, so an address one program picked would be a place in every
		 * other program's space as well. Linux draws the line in the same place for the
		 * two parameters that describe a space -- VA_START and VA_SIZE are refused unless
		 * the client has page tables of its own (adreno_gpu.c, adreno_get_param) -- and
		 * placing a buffer is the stronger request of the two. Said once, by name, rather
		 * than returned as a bare code nobody can look up.
		 */
		if (!gGPUSaidSetIova) {
			gGPUSaidSetIova = true;
			IOLog("HakiosGPU: a program asked to place buffer %u at %#llx itself: refused. There is one "
			    "page table here for every client, so addresses are the kernel's to give and "
			    "MSM_INFO_GET_IOVA is how to learn them\n", request->handle, request->value);
		}
		ret = kIOReturnUnsupported;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	uint64_t addresses[GPU_SUBMIT_CMDS];
	const uint8_t * kernels[GPU_SUBMIT_CMDS];
	uint32_t words[GPU_SUBMIT_CMDS], count = 0;
	uint64_t began, nanos, again, enteredNs, heldFrom = 0, shownBegan = 0;
	IOReturn ret = kIOReturnBadArgument;

	absolutetime_to_nanoseconds(mach_absolute_time(), &enteredNs);
	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		}
		return kIOReturnBadArgument;
	}
	bos = IONew(struct msm_gem_submit_bo, request->nr_bos);
	cmds = IONew(struct msm_gem_submit_cmd, request->nr_cmds);
	if (bos == NULL || cmds == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0 ||
	    copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	stallLock(&heldFrom, fProcName);
	/*
	 * A surface this submission draws into that the display's driver is copying to the panel right now: waited for, the
	 * lock let go meanwhile (MiniIOSurface shownReading). A copy takes some 10 ms at most; past GPU_SHOWN_WAIT_MS the
	 * submission goes on all the same, as before.
	 */
	uint64_t shownDeadline;

	nanoseconds_to_absolutetime(GPU_SHOWN_WAIT_MS * NSEC_PER_MSEC, &shownDeadline);
	shownDeadline += mach_absolute_time();
	for (uint32_t waited = 0; gGPUScanoutEv != 0 ? mach_absolute_time() < shownDeadline : waited < GPU_SHOWN_WAIT_MS * 10; waited++) {
		bool reading = false;

		for (uint32_t i = 0; i < request->nr_bos && !reading; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);
			uint32_t flags = bos[i].flags;

			reading = b != NULL && b->surface != NULL && b->surface->shownReading != 0 &&
			    ((flags & MSM_SUBMIT_BO_WRITE) != 0 || (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0);
		}
		if (!reading) {
			break;
		}
		if (waited == 0) {
			shownBegan = mach_absolute_time();
		}
		/* (flip_settle: a wait is counted once the first look again still finds the copy going on) */
		if (gGPUFlipSettle != 0 ? waited == 1 : waited == 0) {
			gGPUStat.shownWaits++;
		}
		if (gGPUScanoutEv != 0 && (gGPUFlipSettle == 0 || waited != 0)) {
			/* asleep until the display ends its copy: the wait is down before the look again (lock held: buffer()), so no wake is lost.
			 * (the held time is noted before the wait is put down: stallNote() may IOLog, which is not to run with a wait asserted) */
			stallNote(STALL_LOCK_HELD, heldNs(heldFrom), fProcName);
			heldFrom = mach_absolute_time();
			scanoutEvEnter();
			assert_wait_deadline((event_t) &hakios_scanout_event, THREAD_UNINT, shownDeadline);
			bool again = false;

			for (uint32_t i = 0; i < request->nr_bos && !again; i++) {
				struct gpu_buffer * b = buffer(bos[i].handle);
				uint32_t flags = bos[i].flags;

				again = b != NULL && b->surface != NULL && b->surface->shownReading != 0 &&
				    ((flags & MSM_SUBMIT_BO_WRITE) != 0 || (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0);
			}
			if (!again) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				scanoutEvLeave();
				continue;
			}
			IOLockUnlock(gGPULock);         /* (stallUnlock() without its note: taken above) */
			wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
			scanoutEvLeave();
			stallLock(&heldFrom, fProcName);
			if (wr == THREAD_TIMED_OUT) {
				gScanoutEvTimeouts++;
			} else {
				scanoutEvWoken();
			}
			continue;
		}
		stallUnlock(heldFrom, fProcName);
		if (gGPUFlipSettle == 0 || waited != 0) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
		stallLock(&heldFrom, fProcName);
	}
	if (shownBegan != 0) {
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - shownBegan, &ns);
		stallNote(STALL_SHOWN_WAIT, ns, fProcName);
	}
	{
		/* the surfaces the display may still fetch (MiniIOMobileFramebufferScanoutHolds), drawn into: counted, and waited for */
		int worst = 0;
		uint64_t began = mach_absolute_time();
		bool waited = false;
		uint32_t polls = 0;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);
			uint32_t flags = bos[i].flags;

			if (b != NULL && b->surface != NULL &&
			    ((flags & MSM_SUBMIT_BO_WRITE) != 0 || (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0)) {
				int h = MiniIOMobileFramebufferScanoutHolds(b->surface);
				if (h != 0) {
					/* who draws into a surface the panel may still fetch: the first ones of each 5 s, said with the summary */
					unsigned k = gScanoutHitCount++;

					if (k < 8) {
						struct scanout_hit * x = &gScanoutHits[k];

						memcpy(x->name, fProcName, sizeof(x->name));
						x->pid = fPid;
						x->sid = b->surface->sid;
						x->which = (uint8_t) h;
						x->fence = request->fence;
						x->drawn = b->surface->drawn;
						x->bos = request->nr_bos;
						x->sinceFlip = (uint32_t) MiniIOMobileFramebufferSinceFlipUs();
						x->flags = flags;
					}
				}
				worst = h == 1 || worst == 1 ? 1 : (h != 0 ? h : worst);
			}
		}
		if (worst == 1) {
			gGPUStat.heldWrites++;
		} else if (worst == 2) {
			gGPUStat.prevWrites++;
		}
		/* gpu_scanout_wait=2: the panel's own surface too, until the flip after it has taken over (backboardd draws its next
		 * frame into the surface on the panel when its frames come late: torn pictures, black bands with clear2d) */
		const uint64_t limit = (worst == 1 ? GPU_SCANOUT_HELD_MS : GPU_SCANOUT_WAIT_MS) * NSEC_PER_MSEC;

		while ((worst == 2 && gGPUScanoutWait != 0) || (worst == 1 && gGPUScanoutWait >= 2)) {
			uint64_t ns;
			bool still = false, evWoken = false;

			absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
			if (ns >= limit) {
				gGPUStat.prevTimeouts++;
				break;
			}
			waited = true;
			if (gGPUScanoutEv != 0) {
				/* asleep until the display lets a surface go or the limit: the wait is down before the look again (lock held) */
				uint64_t dl = began;
				bool held = false;

				nanoseconds_to_absolutetime(limit, &dl);
				stallNote(STALL_LOCK_HELD, heldNs(heldFrom), fProcName);       /* (before the wait is down: it may IOLog) */
				heldFrom = mach_absolute_time();
				scanoutEvEnter();
				assert_wait_deadline((event_t) &hakios_scanout_event, THREAD_UNINT, began + dl);
				for (uint32_t i = 0; i < request->nr_bos && !held; i++) {
					struct gpu_buffer * b = buffer(bos[i].handle);
					uint32_t flags = bos[i].flags;

					held = b != NULL && b->surface != NULL &&
					    ((flags & MSM_SUBMIT_BO_WRITE) != 0 || (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0) &&
					    MiniIOMobileFramebufferScanoutHolds(b->surface) >= worst;
				}
				if (!held) {
					clear_wait(current_thread(), THREAD_AWAKENED);
					scanoutEvLeave();
					break;
				}
				IOLockUnlock(gGPULock);         /* (stallUnlock() without its note: taken above) */
				wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
				scanoutEvLeave();
				stallLock(&heldFrom, fProcName);
				if (wr == THREAD_TIMED_OUT) {
					gScanoutEvTimeouts++;
				} else {
					scanoutEvWoken();
					evWoken = true;
				}
			} else {
				stallUnlock(heldFrom, fProcName);
				delay_for_interval(gGPUPool2 != 0 && polls++ < 8 ? 50 : 100, NSEC_PER_USEC);
				stallLock(&heldFrom, fProcName);
			}
			for (uint32_t i = 0; i < request->nr_bos && !still; i++) {
				struct gpu_buffer * b = buffer(bos[i].handle);
				uint32_t flags = bos[i].flags;

				still = b != NULL && b->surface != NULL &&
				    ((flags & MSM_SUBMIT_BO_WRITE) != 0 || (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0) &&
				    MiniIOMobileFramebufferScanoutHolds(b->surface) >= worst;
			}
			if (!still) {
				break;
			}
			gScanoutEvSpurious += evWoken;          /* (woken, and what it waits for is still there) */
		}
		if (waited) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
			gGPUStat.prevWaits++;
			gGPUStat.prevWaited += ns;
			gGPUStat.prevWaitedMax = ns > gGPUStat.prevWaitedMax ? ns : gGPUStat.prevWaitedMax;
		}
	}
	if (gGPUFairMs != 0 && fYields && fLastFence != 0 && !hakios_gpu_done(fLastFence)) {
		uint64_t waited = mach_absolute_time();

		stallNote(STALL_LOCK_HELD, (heldNs(heldFrom)), fProcName);   /* (gpuWait() lets the lock go while it waits: what was held ends here) */
		(void)gpuWait(fLastFence, gGPUFairMs);
		heldFrom = mach_absolute_time();
		gGPUFairWaits++;
		gGPUFairWaited += mach_absolute_time() - waited;
	}
	if (gGPUPrioMs != 0 && fYields) {
		/* gpu_prio: wait until at most one submission is unfinished (the last's predecessor done), not longer than gpu_prio ms */
		uint32_t last = hakios_gpu_last();
		uint64_t waited = mach_absolute_time();

		if (last >= 2 && !hakios_gpu_done(last - 1)) {
			stallNote(STALL_LOCK_HELD, (heldNs(heldFrom)), fProcName);   /* (gpuWait() lets the lock go while it waits: what was held ends here) */
			(void)gpuWait(last - 1, gGPUPrioMs);
			heldFrom = mach_absolute_time();
			gGPUPrioWaits++;
			gGPUPrioWaited += mach_absolute_time() - waited;
		}
	}
	/*
	 * The GPU reads memory and writes memory. What this processor's cache holds of an IOSurface
	 * (somebody has written it, or has read it, as the display's driver does, and the GPU is to
	 * draw into it again) goes out of the cache now: when the surface is said to have changed
	 * (its seed: who writes one is to lock it, and so does a program that has had the GPU draw
	 * into one: userland/src/eagl.c), and in any case once in a few milliseconds, which is once
	 * a frame and not once a submission: not everybody who draws into a surface says so (an
	 * application drawing a picture that is on the screen meanwhile). A surface this program
	 * has mapped, every time. The buffers made here need none of that, unless they are
	 * ordinary memory (gpu_cached=1).
	 */
	began = mach_absolute_time();
	nanoseconds_to_absolutetime(GPU_PUSH_AGAIN_MS * NSEC_PER_MSEC, &again);
	if (++fFlushes == 0) {
		fFlushes = 1;
	}
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		/*
		 * (a buffer named again in the same submission is not pushed out again: one 256 MB buffer of the program's own named
		 * 8192 times would be 2 TB pushed out of the cache, with the lock every program's GPU work waits for held all along)
		 */
		if (b == NULL || (bos[i].flags & GPU_SUBMIT_BO_TRACK) || b->flushed == fFlushes) {
			continue;
		}
		b->flushed = fFlushes;
		if (b->surface != NULL) {
			MiniIOSurface * s = b->surface;
			uint32_t seed = s->shared()->seed;

			/* a snapshot of its maker's memory (MiniIOSurface.h): taken again only when the maker has written the
			 * surface under a lock since, and then out of the cache; never merely because time has passed, which
			 * would copy whatever the maker has drawn into that memory since */
			if (s->snapshot != NULL && b->memory == s->snapshot) {
				if (!s->refreshSnapshot()) {
					continue;
				}
				b->seed = s->snapshotSeed;
				b->pushed = began;
			} else if (seed == b->seed && !b->seen && began - b->pushed < again) {
				continue;
			} else {
				b->seed = seed;
				b->pushed = began;
			}
		} else if (b->client) {
			/* the client's own pages are ordinary memory: out of the cache every time, by their physical addresses */
			for (uint64_t offset = 0; offset < b->size;) {
				IOByteCount length = 0;
				addr64_t phys = b->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

				if (phys == 0 || length == 0) {
					break;
				}
				length = MIN(length, b->size - offset);
				flush_dcache64(phys, (unsigned) length, TRUE);
				offset += length;
			}
			gGPUStat.flushed += b->size;
			continue;
		} else if (!(b->flags & GPU_BUFFER_HOST) && (!b->seen || !gGPUCached)) {
			continue;               /* (a kHakiosHost buffer is the program's cached memory: pushed out every time) */
		}
		if (b->kernel == NULL) {
			continue;               /* (a buffer of no kernel mapping: write-combined for the program, nothing cached) */
		}
		hakios_gpu_to_memory(b->kernel, b->flushSize ? b->flushSize : b->size);
		gGPUStat.flushed += b->flushSize ? b->flushSize : b->size;
	}
	hakios_gpu_to_memory(NULL, 0);                 /* (and what was written last is in memory: a barrier) */
	gGPUStat.flushing += mach_absolute_time() - began;
	gGPUStat.buffers += request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		struct gpu_buffer * b = cmds[i].submit_idx < request->nr_bos ? buffer(bos[cmds[i].submit_idx].handle) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		/*
		 * (and no more words than an indirect buffer's size field holds, 20 bits: the ring takes the count as it is, and
		 * the GPU would run it modulo 2^20 -- draws dropped, or a packet cut in two and the rest read as commands)
		 */
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size || cmds[i].size / 4 > GPU_IB_WORDS_MOST) {
			if (gpuRefusalSaid()) {
				IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not taken\n",
				    i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			}
			stallUnlock(heldFrom, fProcName);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		kernels[count] = b->kernel != NULL ? b->kernel + cmds[i].submit_offset : NULL;
		words[count++] = cmds[i].size / 4;
	}
	if (count == 0) {
		/* (every one of another kind: nothing for this GPU to run, and nothing to say it ran) */
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: a submission of %u command buffers, none of them for this GPU: not taken\n", request->nr_cmds);
		}
		stallUnlock(heldFrom, fProcName);
		goto out;
	}
	{
		uint64_t lockedNs;

		absolutetime_to_nanoseconds(mach_absolute_time(), &lockedNs);
		hakios_gpu_note_enter(enteredNs, lockedNs, (uint32_t)proc_selfpid());   /* (lockedNs: when the work before the ring was done under the lock, the lock itself got earlier) */
	}
	request->fence = hakios_gpu_submit(addresses, words, count);
	/*
	 * The ring is full and the core is not reading it: it has stopped. With gpu_recover=1 it is
	 * reset and given this submission again -- after a reset the ring is empty, so there is
	 * room for it. (A wait of a second or more notices a stopped core first, as a rule; this is
	 * for a program that submits without waiting.)
	 */
	if (request->fence == 0 && !gGPUReported) {
		gpuStopped("the ring is full");
		if (!gGPUReported) {
			request->fence = hakios_gpu_submit(addresses, words, count);
		}
	}
	{
		uint64_t ringNs = hakios_gpu_ring_wait();       /* (the wait for room in the ring, a618_gpu_submit(), under the lock) */

		if (ringNs != 0) {
			stallNote(STALL_RING_WAIT, ringNs, fProcName);
		}
	}
	if (request->fence != 0) {
		struct gpu_sublog * log = &gSubLog[request->fence % GPU_SUBLOG];

		log->fence = request->fence;
		log->pid = fPid;
		log->window_server = !fYields;
		strlcpy(log->name, fProcName, sizeof(log->name));
		log->count = count;
		for (uint32_t i = 0; i < count && i < 4; i++) {
			log->address[i] = addresses[i];
			log->words[i] = words[i];
			log->kernel[i] = kernels[i];
		}
	}
	/* (after the submission given again, too: clientClose() and gpu_fair_ms wait for this one) */
	fLastFence = request->fence != 0 ? request->fence : fLastFence;
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	/*
	 * The surfaces named are being drawn into, or read, until this submission is done: the
	 * display's driver waits for that before it puts one on the panel (MiniIOSurfaceDrawn()).
	 * A surface's "drawn" mark is the last submission that WRITES it, where the client says
	 * which (hakios-metal does: an attachment or a copy's destination is written, a texture read).
	 * Marked by a read too, a surface that a later submission only read looked drawn again when
	 * it was swapped before its own frame's submission had come (show() waits for a newer mark
	 * only when there is none), and the panel showed a picture some frames old: a dismissed alert
	 * back for one frame. freedreno names every buffer for reading and writing alike, and a buffer
	 * with neither flag is taken as written, as before.
	 */
	for (uint32_t i = 0; request->fence != 0 && i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);
		uint32_t flags = bos[i].flags;

		if (b != NULL) {
			b->fence = request->fence;
			if (b->surface != NULL && ((flags & (MSM_SUBMIT_BO_WRITE | GPU_SUBMIT_BO_TRACK)) != 0 ||
			    (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == 0)) {
				b->surface->drawn = request->fence;
				thread_wakeup((event_t) &hakios_surface_drawn_event);   /* (fb_evwait: the presenter's stale-surface wait) */
			}
		}
	}
	reap();
	if (fSubmits++ < 4) {
		/* (addresses and words are only set up to `count`: with no command buffer among the commands, the first would be stack garbage) */
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    count != 0 ? addresses[0] : 0ull, count != 0 ? words[0] : 0u);
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		absolutetime_to_nanoseconds(gGPUStat.waiting, &waiting);
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		IOLog("HakiosGPU: buffers: %u made in %llu us each, %u kept ones given again (%llu MB kept)\n", gGPUStat.made,
		    gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0, gGPUStat.given_again, fKeptBytes >> 20);
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB out of the cache "
		    "in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces taken as buffers in %llu us each; %u buffers, %llu MB; %u submissions waited for the display's "
		    "copy of a surface they draw into\n",
		    gGPUStat.submissions, nanos / NSEC_PER_MSEC, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions, flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    gGPUStat.waits, gGPUStat.waits ? waiting / NSEC_PER_USEC / gGPUStat.waits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0, fBufferCount,
		    fBufferBytes >> 20, gGPUStat.shownWaits);
		{
			char said[STALL_KINDS][96];

			for (int k = 0; k < STALL_KINDS; k++) {
				snprintf(said[k], sizeof(said[k]), "%llu avg %llu max %llu us (at %llu ms)", gStall[k].n,
				    gStall[k].n ? gStall[k].total / gStall[k].n : 0, gStall[k].max, gStall[k].at);
			}
			IOLog("HakiosGPU: stalls in these 5 s: lock wait %s; lock held %s; ring wait %s; shown wait %s\n", said[STALL_LOCK_WAIT],
			    said[STALL_LOCK_HELD], said[STALL_RING_WAIT], said[STALL_SHOWN_WAIT]);
			bzero(gStall, sizeof(gStall));
		}
		for (unsigned k = 0; k < gScanoutHitCount && k < 8; k++) {
			const struct scanout_hit * x = &gScanoutHits[k];

			IOLog("HakiosGPU: hit %s[%u] f%u sid %u %s drawn %u bos %u flags %#x flip %u us ago\n", x->name, x->pid, x->fence, x->sid,
			    x->which == 1 ? "panel" : "prev", x->drawn, x->bos, x->flags, x->sinceFlip);
		}
		gScanoutHitCount = 0;
		printf("HakiosGPU: scanout: %u submissions drew into the surface on the panel, %u into the one before it still held; %u of "
		    "those waited (gpu_scanout_wait=%u), %llu us on average, %llu at most, %u gave up at %u ms; gpu_scanout_ev=%u: %u wakes (%u of them found the surface still held; the waiter ran %llu us after the change on average, %llu at most; %u on a slower core), %u timeouts\n", gGPUStat.heldWrites,
		    gGPUStat.prevWrites, gGPUStat.prevWaits, gGPUScanoutWait, gGPUStat.prevWaits ? gGPUStat.prevWaited / gGPUStat.prevWaits / 1000 : 0,
		    gGPUStat.prevWaitedMax / 1000, gGPUStat.prevTimeouts, GPU_SCANOUT_WAIT_MS, gGPUScanoutEv, gScanoutEvWakes, gScanoutEvSpurious,
		    gScanoutEvWakes ? gScanoutEvLatSum / gScanoutEvWakes : 0, gScanoutEvLatMax, gScanoutEvOnSlow, gScanoutEvTimeouts);
		IOLog("HakiosGPU: gpu memory: %lld buffers of all clients, %lld MB, of which %lld MB kept for reuse; pages free %u, wired %u (%u MB)\n", gAllBuffers,
		    gAllBufferBytes >> 20, gAllKeptBytes >> 20, vm_page_free_count, vm_page_wire_count, (unsigned) (((uint64_t) vm_page_wire_count * PAGE_SIZE) >> 20));
		{
			uint64_t syncs, waits, waitedUs;

			MiniIOSurfaceLockReport(&syncs, &waits, &waitedUs);
			if (syncs != 0 || waits != 0) {
				IOLog("HakiosGPU: surface locks (surf_lock_sync): %llu found the GPU's drawing newer than the cache, %llu of them waited for it, %llu us each\n",
				    syncs, waits, waits ? waitedUs / waits : 0);
			}
		}
		{
			char held[200] = "";
			size_t n = 0;

			for (int i = 0; i < 8; i++) {
				if (gHeld[i].name[0] != 0 && gHeld[i].ns != 0) {
					n += (size_t) snprintf(held + n, sizeof(held) - n, " %s %llu ms", gHeld[i].name, gHeld[i].ns / NSEC_PER_MSEC);
					gHeld[i].ns = 0;
				}
			}
			if (n != 0) {
				IOLog("HakiosGPU: gpu ring held while the window server had a submission behind it, in these 5 s:%s\n", held);
			}
		}
		if (gGPUPrioMs != 0) {
			uint64_t waited;

			absolutetime_to_nanoseconds(gGPUPrioWaited, &waited);
			IOLog("HakiosGPU: %llu submissions of other programs than the window server waited for the ring to be nearly empty (gpu_prio=%u), %llu us each\n",
			    gGPUPrioWaits, gGPUPrioMs, gGPUPrioWaits ? waited / 1000 / gGPUPrioWaits : 0);
			gGPUPrioWaits = gGPUPrioWaited = 0;
		}
		if (gGPUFairMs != 0) {
			uint64_t waited;

			absolutetime_to_nanoseconds(gGPUFairWaited, &waited);
			IOLog("HakiosGPU: %llu submissions waited for their program's last first (gpu_fair_ms=%u), %llu us each\n",
			    gGPUFairWaits, gGPUFairMs, gGPUFairWaits ? waited / 1000 / gGPUFairWaits : 0);
			gGPUFairWaits = gGPUFairWaited = 0;
		}
		if (gpu_va != 0) {
			/*
			 * The address space itself, because nothing else said anything about it: what
			 * argument buffers and heaps are built on is that this allocator holds, and
			 * "lost" and "refused" are the two ways it stops holding (bsd/dev/
			 * board/adreno.c, hakios_gpu_address_free).
			 */
			uint64_t used, largest, lost;
			uint32_t live, refused;
			unsigned holes, most;

			hakios_gpu_space(&used, &live, &largest, &holes, &most, &lost, &refused);
			IOLog("HakiosGPU: addresses: %llu MB in %u buffers, longest run free %llu MB, %u holes "
			    "(%u at most, of 1024), %llu KB lost, %u allocations refused\n", used >> 20, live,
			    largest >> 20, holes, most, lost >> 10, refused);
		}
		bzero(&gGPUStat, sizeof(gGPUStat));
	}
	stallUnlock(heldFrom, fProcName);
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	if (bos != NULL) {
		IODelete(bos, struct msm_gem_submit_bo, request->nr_bos);
	}
	if (cmds != NULL) {
		IODelete(cmds, struct msm_gem_submit_cmd, request->nr_cmds);
	}
	return ret;
}

/*
 * Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn.
 *
 * Only for root (the tests run as root, from launchd's demo job): any other program could paint what it liked over
 * every other's on the panel -- a password prompt, say -- and have the kernel take as much memory as it asked for each
 * time. And no more of the picture is taken in than the panel shows: the rows and columns past its edges, which
 * MiniIOMobileFramebufferShow() would cut off, are not copied in at all.
 */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint32_t panelWidth = 0, panelHeight = 0, columns, rows;
	uint64_t size;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	if (clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		static uint32_t said;

		if (said++ < 4) {
			char name[32] = "?";

			proc_name(proc_selfpid(), name, sizeof(name));
			IOLog("HakiosGPU: %s[%d] asks to put pixels on the panel and is not root: refused\n", name, proc_selfpid());
		}
		return kIOReturnNotPrivileged;
	}
	MiniIOMobileFramebufferPanel(&panelWidth, &panelHeight);
	if (panelWidth == 0 || panelHeight == 0) {
		return kIOReturnSuccess;                /* (no panel to show it on: nothing is shown, as before) */
	}
	columns = MIN(request->width, panelWidth);
	rows = MIN(request->height, panelHeight);
	size = (uint64_t) columns * 4 * rows;           /* (at most the panel's own size) */
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (request->rowBytes == 4 * columns) {
		/* (rows that follow each other without a gap: all of them at once) */
		if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
			ret = kIOReturnVMError;
		}
	} else {
		for (uint32_t y = 0; y < rows && ret == kIOReturnSuccess; y++) {
			if (copyin((user_addr_t) (request->pixels + (uint64_t) y * request->rowBytes), pixels + (size_t) y * columns * 4,
			    (size_t) columns * 4) != 0) {
				ret = kIOReturnVMError;
			}
		}
	}
	if (ret == kIOReturnSuccess) {
		MiniIOMobileFramebufferShow(pixels, columns, rows, columns * 4);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = fClosed ? NULL : buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		if (b->surface != NULL) {
			OSIncrementAtomic((volatile SInt32 *) &b->surface->gpuMapped);
		}
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_host host;
		struct hakios_user_memory user;
		struct hakios_show show;
		struct hakios_worked worked;
		struct hakios_fence_times times;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;
	HKAllocScope scope("GPU", selector);

	if (selector == kHakiosLog) {
		/* a line of text, longer than any request below and wanted even before the GPU is ready: handled first */
		char line[HAKIOS_LOG_MAX + 2];
		uint32_t n;

		if (args->structureInput == NULL || size == 0 || size > HAKIOS_LOG_MAX) {
			return kIOReturnBadArgument;
		}
		n = OSIncrementAtomic((volatile SInt32 *)&fLogLines);
		if (n > HAKIOS_LOG_LINES) {
			return kIOReturnNoResources;
		}
		memcpy(line, args->structureInput, size);
		line[size] = '\0';
		for (char * q = line; *q; q++) {
			if (*q == '\0' || ((unsigned char)*q < 0x20 && *q != '\n' && *q != '\t') || (unsigned char)*q >= 0x7f) {
				*q = '?';
			}
		}
		while (size > 0 && line[size - 1] == '\n') {
			line[--size] = '\0';
		}
		if (n == HAKIOS_LOG_LINES) {
			IOLog("%s[%u]: further lines dropped (%u taken)\n", fProcName, fPid, HAKIOS_LOG_LINES);
		} else {
			IOLog("%s\n", line);
		}
		return kIOReturnSuccess;
	}

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (fClosed) {
		/* (its buffers were all given back. Read without the lock, this is only the quick answer: a call that passed it as
		 * the client closed is refused under the lock, where a buffer would go into the table: newBuffer, gemNew) */
		return kIOReturnNotOpen;
	}
	if (!hakios_gpu_ready() && selector != kHakiosShow) {
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with a buffer: with every submission that named it */
		/*
		 * (with all the GPU had been given, before: anybody's -- a widget's wait for its own buffer waited for the wallpaper's
		 * 40-55 ms frames too. A surface's last submission may be another program's: the later of the two.)
		 */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
		{
			struct gpu_buffer * b = buffer(r.cpuPrep.handle);
			uint32_t fence = b != NULL ? b->fence : hakios_gpu_last();
			bool done;

			if (b != NULL && b->surface != NULL && (int32_t)(b->surface->drawn - fence) > 0) {
				fence = b->surface->drawn;
			}
			done = gpuWait(fence, patience);
			if (!done) {
				ret = kIOReturnBusy;
				if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
					waitOver(&r.cpuPrep.timeout, fence);
				}
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		/* a fence that was never issued is never done: refuse it, so that waiting for it cannot make gpuWait() declare the GPU dead for every client */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			if (copyout(&zero, (user_addr_t) r.query.data, sizeof(zero)) != 0) {
				ret = kIOReturnVMError;
			}
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kHakiosGPUWorked:
		/*
		 * Under gGPULock because hakios_gpu_worked() calls gpu_times(), which reads the
		 * scratch page and advances the same counters the submit path advances -- and
		 * submit() holds this lock while it does exactly that. The output goes back
		 * through the common copy at the end of this method, so a caller that passes a
		 * struct of this size in gets it filled on the way out; one that passes fewer
		 * bytes gets as many as it asked for, and the rest of the numbers are lost with
		 * the reset, which is the one way to misuse this request.
		 */
		IOLockLock(gGPULock);
		hakios_gpu_worked(&r.worked.microseconds, &r.worked.submissions, r.worked.by);
		IOLockUnlock(gGPULock);
		break;
	case kHakiosSurface: {
		static uint32_t said;
		uint32_t asked = r.surface.handle;

		ret = surfaceBuffer(&r.surface);
		/* (the first few, and every refusal of the first forty: which surfaces a program could not have) */
		if (said < 40 && (ret != kIOReturnSuccess || said < 12)) {
			said++;
			IOLog("HakiosGPU: surface %u%s for pid %d: %#x (%ux%u '%c%c%c%c', %u a row, offset %u, %llu bytes, compressed %u)\n",
			    r.surface.surface, asked == kHakiosDescribe ? " described" : "", proc_selfpid(), ret, r.surface.width,
			    r.surface.height, (char) (r.surface.pixelFormat >> 24), (char) (r.surface.pixelFormat >> 16),
			    (char) (r.surface.pixelFormat >> 8), (char) r.surface.pixelFormat, r.surface.rowBytes,
			    r.surface.offset, r.surface.size, r.surface.compressed);
		}
		break;
	}
	case kHakiosFenceTimes: {
		uint64_t t[8];

		IOLockLock(gGPULock);
		hakios_gpu_fence_times(r.times.fence, t);
		IOLockUnlock(gGPULock);
		r.times.enter_ns = t[0], r.times.locked_ns = t[1], r.times.ring_ns = t[2];
		r.times.start_ns = t[3], r.times.end_ns = t[4], r.times.irq_ns = t[5];
		r.times.ahead = (uint32_t)t[6], r.times.ahead_other = (uint32_t)(t[6] >> 32), r.times.pid = (uint32_t)t[7];
		break;
	}
	case kHakiosShow:
		ret = show(&r.show);
		break;
	case kHakiosHost:
		ret = hostBuffer(&r.host);
		break;
	case kHakiosUserMemory:
		ret = userBuffer(&r.user);
		break;
	default:
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		}
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}
