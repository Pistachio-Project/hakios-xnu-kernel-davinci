/*
 * MiniIOSurface: a stand-in for Apple's closed IOSurface.kext, enough of it for the Darwin
 * window server and its clients to share pixel buffers on a machine without Apple hardware.
 *
 * The protocol (user client selectors, traps and the layout of the structures the kernel
 * hands to IOSurface.framework) was worked out from the user-space side of Darwin 16.5.
 */
#ifndef _IOKIT_MINIIOSURFACE_H
#define _IOKIT_MINIIOSURFACE_H

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniDrivers.h"
#include "fb_ubwc.h"

#define MINISURF_MAX_PLANES     4
#define MINISURF_RESULT_MAX     0xa68           /* what IOSurface.framework reserves for a result */

/* One plane, as IOSurface.framework reads it (0x80 bytes). */
struct minisurf_plane {
	uint32_t width;                         /* 0x00 */
	uint32_t height;                        /* 0x04 */
	uint32_t reserved08;
	uint32_t offset;                        /* 0x0c from the base address */
	uint32_t bytesPerRow;                   /* 0x10 */
	uint32_t size;                          /* 0x14 */
	uint16_t bytesPerElement;               /* 0x18 */
	uint8_t  elementWidth;                  /* 0x1a */
	uint8_t  elementHeight;                 /* 0x1b */
	uint8_t  componentCount;                /* 0x1c */
	uint8_t  addressFormat;                 /* 0x1d */
	uint8_t  reserved1e[2];
	uint8_t  componentBitDepth[4];          /* 0x20 */
	uint8_t  componentBitOffset[4];         /* 0x24 */
	uint8_t  componentName[4];              /* 0x28 */
	uint8_t  componentType[4];              /* 0x2c */
	uint8_t  componentRange[4];             /* 0x30 */
	uint8_t  reserved34[0x20];
	uint8_t  compression;                   /* 0x54: 1 = compressed, then there is no base address */
	uint8_t  reserved55[0x1b];
	uint32_t extendedPixels[4];             /* 0x70 */
};

/* What "create" and the lookups return: this header, then the planes (at least one). */
struct minisurf_result {
	uint64_t base;                          /* 0x00 where the memory is mapped in the client */
	uint64_t shared;                        /* 0x08 struct minisurf_shared, mapped in the client */
	uint64_t aux;                           /* 0x10 struct minisurf_aux, mapped in the client */
	uint32_t sid;                           /* 0x18 */
	uint32_t allocSize;                     /* 0x1c */
	uint32_t width;                         /* 0x20 */
	uint32_t height;                        /* 0x24 */
	uint32_t bytesPerRow;                   /* 0x28 */
	uint32_t offset;                        /* 0x2c */
	uint32_t pixelFormat;                   /* 0x30 */
	uint32_t reserved34;
	uint32_t planeCount;                    /* 0x38 */
	uint32_t reserved3c;
	uint16_t bytesPerElement;               /* 0x40 */
	uint8_t  elementWidth;                  /* 0x42 */
	uint8_t  elementHeight;                 /* 0x43 */
	uint32_t cacheMode;                     /* 0x44 */
	uint32_t lockSeed;                      /* 0x48 the client keeps the seed of its last lock here */
	uint8_t  subsampling;                   /* 0x4c */
	uint8_t  prohibitUseCount;              /* 0x4d */
	uint16_t reserved4e;
	uint32_t parentID;                      /* 0x50 */
	uint32_t sliceCount;                    /* 0x54 */
	uint64_t traceID;                       /* 0x58 */
	uint64_t protectionOptions;             /* 0x60 */
};

/* State that every client reads straight from memory shared with the kernel. */
struct minisurf_shared {
	uint64_t registryID;                    /* 0x00 */
	uint16_t accelID;                       /* 0x08 */
	uint16_t accelSubID;                    /* 0x0a */
	uint32_t seed;                          /* 0x0c changes when somebody has written the pixels */
	uint32_t reserved10;
	uint8_t  tiled;                         /* 0x14 */
	uint8_t  reserved15[3];
	uint64_t useCount;                      /* 0x18 two 32-bit counters, one per category */
	uint32_t valuesSeed;                    /* 0x20 */
	uint32_t ycbcrMatrix;                   /* 0x24 (iOS 27: the wiring assertion count, which nothing here counts) */
	uint32_t valuesSize;                    /* 0x28 room needed to fetch the values; 0 = none */
	uint8_t  pixelSizeCasting;              /* 0x2c */
	uint8_t  displayable;                   /* 0x2d */
	uint8_t  sysMemOnly;                    /* 0x2e */
	uint8_t  reserved2f;
	/*
	 * 0x30 the "bulk attachments": 0x70 bytes at 0x30 (15 fields) as Darwin 16.5's IOSurface lays them out; iOS 26/27's
	 * has 22 fields in 0x84 bytes at 0x34 instead (and the YCbCr matrix is the byte at 0x3a of them). The area is
	 * large enough for both; MiniIOSurface.cpp's attachmentBase() picks the one the clients use.
	 */
	uint8_t  attachments[0x88];
};

struct minisurf_aux {
	uint64_t timestamps[4];
	uint64_t detachModeCode;
};

#define MINISURF_AUX_OFFSET     0x400           /* of the aux structure inside the shared page */

class MiniIOSurface : public OSObject
{
	OSDeclareDefaultStructors(MiniIOSurface);

public:
	uint32_t                        sid;
	uint32_t                        holders;        /* clients, send rights, kernel users */
	IOBufferMemoryDescriptor *      memory;         /* one page of shared state, then the pixels */
	uint8_t *                       kbase;          /* the same, in the kernel */
	/*
	 * ... unless the surface was made around memory its maker has already (IOSurfaceAddress):
	 * then the pixels are that memory, held in place and seen from the kernel as well, and
	 * `memory` is the page of shared state alone.
	 */
	IOMemoryDescriptor *            client;
	IOMemoryMap *                   clientMap;
	task_t                          clientTask;     /* whose memory it is (not held: only compared) */
	mach_vm_address_t               clientAddress;  /* ... and where it is there */
	/*
	 * ... and its maker may only read it (a picture that is only shown: a file mapped read-only, say), so it was held
	 * for reading alone (kIODirectionOut). Nobody may write it through the surface then: not the GPU either, which
	 * reaches the pages themselves and not the maker's mapping of them (BoardGPU.cpp maps them read-only).
	 */
	bool                            clientReadOnly;
	uint8_t *                       kpixels;        /* where the pixel memory starts in the kernel, either way */
	/*
	 * ... and for a surface made around its maker's memory, a copy of the pixels as they were when it was made (or
	 * last written under a lock: snapshotSeed), which is what the GPU draws from (BoardGPU.cpp). Its maker may draw
	 * the next picture into the same memory as soon as the surface is handed over -- iconservicesagent does, and the
	 * icons on the home screen showed the labels of other icons -- and what was handed over is what was there then.
	 */
	IOBufferMemoryDescriptor *      snapshot;
	uint32_t                        snapshotSeed;
	/*
	 * (boot-arg snap_hold=1) snapshotLock serializes a new write lock with the snapshot copy, `writers` counts the write
	 * locks taken and not yet released by any client, and the snapshot is not copied again while there are any: the seed
	 * changes at lock time, before the pixels are ready. NULL (snap_hold=0, the default): the copy is made when the seed
	 * differs, as before.
	 */
	IOLock *                        snapshotLock;
	uint32_t                        writers;
	bool                            refreshSnapshot(void);  /* true: the snapshot was copied again (call it with the GPU lock held) */
	uint32_t                        drawn;          /* the GPU's last submission that names the pixels (0: none; BoardGPU.cpp) */
	uint32_t                        cpuSynced;      /* ...the one a lock last waited for and took out of the processor's cache (surf_lock_sync) */
	/*
	 * The display's driver is copying the pixels to the panel (MiniIOMobileFramebuffer show()): a submission that has the
	 * GPU draw into them waits until it is done (BoardGPU.cpp submit). The window server draws its next frame into the
	 * page of its display it swapped two frames before; while it waited for the GPU between frames that page's copy was
	 * long over, and once it drew a frame while the GPU had the one before, the GPU wrote the page under the copy -- rows
	 * of two frames in one picture.
	 */
	volatile uint32_t               shownReading;
	struct minisurf_result          info;           /* addresses not filled in */
	struct minisurf_plane           planes[MINISURF_MAX_PLANES];
	OSDictionary *                  values;
	uint32_t                        useCount[2];
	uint32_t                        purgeable;
	/*
	 * Of `holders`, those of other parts of the kernel (MiniIOSurfaceCopy(): a swap the display has yet to show, a GPU
	 * buffer), and when one was last taken or given back or the surface made: a surface its makers let be thrown away
	 * (purgeable) is counted as idle only when neither has it now nor had it a moment ago (MiniIOSurfaceVolatile()).
	 */
	uint32_t                        kernelHolds;
	uint64_t                        touched;
	bool                            traced;         /* made by a program of boot-arg surftrace_of: its ports are said too */
	/*
	 * For the display block to fetch (boot-arg fb_scanout): the physical address of the first byte of the pixels if the memory
	 * is one piece below 4 GB, else 0; and what the display driver has found: 0 not looked at, 1 the display reaches it, 2 not.
	 */
	uint32_t                        scanoutAddr;
	uint8_t                         scanoutState;
	/*
	 * boot-arg fb_ubwc=1: a screen surface made compressed (fb_ubwc.h, contract in sv-work/ubwc/contract.md): its pixels are in
	 * UBWC, so nothing may read its rows as pixels (snapshots, samples, the recorder, the copying presenter). `ubwc` is the
	 * layout the display and the client are given; false/zeroed for every other surface.
	 */
	bool                            compressed;
	struct fb_ubwc_layout           ubwc;
	/*
	 * Who has had the memory (said when the surface goes with its memory still held, MiniIOSurface.cpp, and in the 5 s iokit
	 * line): when it was made; the views clients were given of it (under gSurfaceLock); the GPU buffers made of it and the
	 * ones given back, the times a program mapped such a buffer (clientMemoryForType), and the mappings of the GPU's client
	 * that were still there when their buffer was given back and were let go then (BoardGPU.cpp dropUserMaps).
	 */
	uint64_t                        born;
	uint32_t                        clientRefs;
	volatile uint32_t               gpuMade, gpuClosed, gpuMapped, gpuStale;

	virtual bool
	init(void) APPLE_KEXT_OVERRIDE
	{
		return OSObject::init();
	}
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	struct minisurf_shared *
	shared(void) const
	{
		return (struct minisurf_shared *) kbase;
	}
	struct minisurf_aux *
	aux(void) const
	{
		return (struct minisurf_aux *) (kbase + MINISURF_AUX_OFFSET);
	}
	/* The first byte of the pixels (the "base address" clients see). */
	uint8_t *
	pixels(void) const
	{
		return kpixels + info.offset;
	}
	/*
	 * Whether LENGTH bytes from byte AT of the pixels (from pixels()) lie in the surface's memory, which is allocSize bytes
	 * from kpixels (ours, or its maker's mapped). Its rows' geometry and its size are the maker's numbers and are not tied
	 * to each other when it is made: whoever reads rows of it asks this first.
	 */
	bool
	holds(uint64_t at, uint64_t length) const
	{
		uint64_t start = (uint64_t) info.offset + at;

		return start <= info.allocSize && length <= info.allocSize - start;
	}
	void updateValuesState(void);
};

/*
 * For other parts of the kernel (the framebuffer).
 * A surface found or made here is held until MiniIOSurfaceDrop().
 */
MiniIOSurface * MiniIOSurfaceCopy(uint32_t sid);
/* Whether the window server's surfaces of the display's size are made compressed (fb_ubwc=1; MiniIOMobileFramebuffer.cpp start()) */
void MiniIOSurfaceSetCompressed(bool on);
/* The same for a number the calling program gives: NULL too where it is an app that does not hold that surface. */
MiniIOSurface * MiniIOSurfaceCopyForCaller(uint32_t sid);
/*
 * What making and freeing surfaces has cost since this was last asked: how many, microseconds
 * each; how many got memory that was kept from one before.
 */
void            MiniIOSurfaceCost(uint32_t * made, uint64_t * making, uint32_t * freed, uint64_t * freeing, uint32_t * again);
/*
 * The surfaces of our own memory their makers have marked volatile (IOSurfaceSetPurgeable): how many and how many bytes are
 * idle -- no use count, no other part of the kernel holding them, none for a few seconds -- and how many are marked at all.
 * Only counted: nothing is taken from them (see the comment above it in MiniIOSurface.cpp).
 */
extern "C" void MiniIOSurfaceVolatile(uint32_t * idle, uint64_t * idleBytes, uint32_t * marked, uint64_t * markedBytes);
/* Surfaces of this size (four bytes a pixel) get memory the display block can fetch from, one piece below 4 GB (0: none do). */
void            MiniIOSurfaceScanoutSize(uint32_t width, uint32_t height);
/* Clear the memory that is kept of surfaces that are gone, for the next ones: when the caller has a moment. */
void            MiniIOSurfaceClearKept(void);
/* (surf_lock_sync) locks that found the GPU's drawing newer than the cache, those that had to wait, the time they waited in us; zeroed by the call */
void            MiniIOSurfaceLockReport(uint64_t * syncs, uint64_t * waits, uint64_t * waitedUs);
/* Wait, for so many milliseconds at most, until the GPU is done with a surface's pixels (BoardGPU.cpp). */
bool            MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds);
MiniIOSurface * MiniIOSurfaceCreateSimple(uint32_t width, uint32_t height, uint32_t pixelFormat);
void            MiniIOSurfaceDrop(MiniIOSurface * surface);
/* Count (delta +1) or uncount (-1) the kernel's use of the surface's pixels, as IOSurfaceIsInUse shows it to clients (fb_scanout). */
void            MiniIOSurfaceKernelUse(MiniIOSurface * surface, int delta);
/* A Mach send right for the surface in the task (what IOSurfaceCreateMachPort gives); 0 on failure. */
mach_port_name_t MiniIOSurfaceMakeSendRight(task_t task, MiniIOSurface * surface);

/*
 * memtop: what the IOMalloc counter (debug_iomalloc_size, which IOBufferMemoryDescriptor of kernel memory, IOMallocAligned and
 * IOMallocData all feed) went up by across each call into one of our user clients, kept by (client, selector): a call that makes
 * memory and does not give it back shows as a net gain, and the 5 s iokit line names the biggest. (Other threads' allocations
 * land in whichever call is running: noise that averages away, a leak of a few MB a call does not.)
 */
extern "C" void hakios_alloc_note(const char * who, uint32_t selector, int64_t delta);
extern "C" size_t debug_iomalloc_size;
class HKAllocScope
{
	const char * fWho;
	uint32_t fSelector;
	int64_t fBefore;
public:
	HKAllocScope(const char * who, uint32_t selector) : fWho(who), fSelector(selector), fBefore((int64_t) debug_iomalloc_size) {}
	~HKAllocScope() { hakios_alloc_note(fWho, fSelector, (int64_t) debug_iomalloc_size - fBefore); }
};

#endif /* _IOKIT_MINIIOSURFACE_H */
