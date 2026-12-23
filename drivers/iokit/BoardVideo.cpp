/*
 * HakiosVideo: the phone's video decoder and encoder (board/sm7150_venus.c, boot-arg venus=7) for VideoToolbox's decoder
 * and encoder of ours (components/video/video_decoder.c and video_encoder.c, in videocodecd). Published once the core has answered SYS_INIT.
 *
 * One session at a time, of either kind: the client that opens it owns it until it closes it or goes (clientClose(), which
 * IOKit calls for a client that dies as well: the session is ended as a close would, so a crashed videocodecd leaves
 * the core free). Another client's open is told kIOReturnBusy, and its VideoToolbox session takes the software
 * decoder. Everything is scalars (externalMethod):
 *
 *   0 open    in: width, height; optionally 1 for zero copy (below) and the codec, 0 H.264 (the default), 1 HEVC (Main,
 *             8-bit 4:2:0); kIOReturnUnsupported: not a codec of the firmware (the client takes the software decoder).
 *             With boot-arg venus_auto=1 the first open starts the core (about a second) and the last close lets it
 *             go down venus_idle seconds later (sm7150_venus.c)
 *   1 decode  in: address and length of one access unit (Annex B) in the caller's memory, its tag, 1 = end of stream
 *   2 frame   in: the IOSurface to put the next decoded frame into (0: thrown away), how long to wait (ms)
 *             out: its tag, its flags, its size (width << 16 | height); kIOReturnNotReady: none yet; kIOReturnNoFrames
 *             (kIOReturnUnderrun): the end of the stream and none left
 *   3 close
 *   4 lend    in: an IOSurface for the decoder to write a frame into itself (open's third scalar 1: zero copy)
 *             kIOReturnNoSpace: enough are lent; kIOReturnBadArgument: not the layout the core writes
 *   5 take    in: how long to wait (ms); out: tag, flags, size, the surface's id, 1 = a frame (0: given back unwritten)
 *   6 encoder open   in: width, height, codec (0 H.264, 1 HEVC), frames/s, bits/s, frames from one IDR to the next, profile
 *             (H.264: 1 baseline, 2 main, 4 high; HEVC: 1 main); out: room for one frame's stream, bytes. Ended by 3;
 *             by the session's own client: that one ended and a new one started
 *   7 encode  in: the picture's IOSurface (NV12), 1 = a key frame, address and room for its stream in the caller's memory
 *             out: the stream's bytes (Annex B; 0: the rate control dropped the picture)
 *   8 rate    in: bits/s, frames/s, from the next picture on (unsupported: they need a new session)
 *
 * Zero copy (open in: width, height, 1): no copy -- the client lends surfaces of its pool (4) and the core decodes into
 * them; take (5) says which holds the next frame. A lent surface is held here until it is taken or the session ends.
 *
 * The frame is copied by the kernel from the core's buffer into the surface's planes (NV12, the layout the client
 * asked VideoToolbox's pool for: rows of a multiple of 128 bytes, the chroma plane after a multiple of 32 rows). The
 * surface's memory must be the kernel's (a surface made by IOSurface.framework), not memory of the client's own.
 *
 * Crash loops: a client whose process dies with the service open (its connection not closed: videocodecd crashed in
 * our decoder, or in VideoToolbox called through it) is counted. After VIDEO_DEATHS of them the service opens for nobody
 * until the next boot, and the decoder declines, so every session from then on is VideoToolbox's software one.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/errno.h>
#include "MiniIOSurface.h"
#include "../../bsd/dev/board/venus_hfi_encode.h"     /* (as in the kernel's tree: this file is iokit/Kernel/ there) */

struct hakios_venus_dst {
	uint8_t *y, *c;
	uint32_t y_stride, c_stride, y_rows, c_rows;
};

struct hakios_venus_src {
	uint8_t *y, *c;
	uint64_t bytes;
	uint32_t y_stride, c_stride;
};

extern "C" {
int hakios_venus_enc_open(const struct venus_enc_cfg *cfg, uint32_t *out_size);
int hakios_venus_enc_rate(uint32_t bitrate, uint32_t fps);
int hakios_venus_encode(const struct hakios_venus_src *src, int key, uint64_t out, uint32_t room, uint32_t *len);
int hakios_venus_open(uint32_t width, uint32_t height, int zc, uint32_t codec);
int hakios_venus_lend(uint32_t sid, uint64_t va, uint64_t bytes, uint32_t ystride, uint64_t coff);
int hakios_venus_take(uint32_t ms, uint32_t *sid, uint64_t *tag, uint32_t *flags, uint32_t *size, int *filled);
void hakios_venus_close(void);
int hakios_venus_decode(uint64_t data, uint32_t len, uint64_t tag, int eos);
int hakios_venus_frame(uint32_t ms, const struct hakios_venus_dst *dst, uint64_t *tag, uint32_t *flags, uint32_t *size);
void HakiosVideoStart(void);
}

static IOLock * gVideoLock;
static void * gVideoOwner;              /* the user client whose session there is */
static uint32_t gEncW, gEncH;           /* the encoder session's picture */
static MiniIOSurface * gLent[64];       /* zero copy: surfaces the core may write (held) */
static volatile SInt32 gVideoDeaths;    /* clients that died with the service open (this boot) */
#define VIDEO_DEATHS    3

/* (with gVideoLock held) the lent surface `sid' no longer held: NULL when there was none, else it (held by the caller) */
static MiniIOSurface *
lentTake(uint32_t sid)
{
	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] != NULL && gLent[i]->sid == sid) {
			MiniIOSurface * s = gLent[i];

			gLent[i] = NULL;
			return s;
		}
	}
	return NULL;
}

/* (with gVideoLock held) after the session ended: every surface still lent let go */
static void
lentDropAll(void)
{
	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] != NULL) {
			MiniIOSurfaceDrop(gLent[i]);
			gLent[i] = NULL;
		}
	}
}

class HakiosVideo : public IOService
{
	OSDeclareDefaultStructors(HakiosVideo);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosVideo, IOService);

bool
HakiosVideo::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosVideoUserClient");
	setName("HakiosVideo");
	registerService();
	return true;
}

void
HakiosVideoStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosVideo * video;

	gVideoLock = IOLockAlloc();
	video = OSTypeAlloc(HakiosVideo);
	if (video == NULL || provider == NULL || gVideoLock == NULL || !video->init() || !video->attach(provider)) {
		OSSafeReleaseNULL(video);
		IOLog("HakiosVideo: cannot create the service\n");
		return;
	}
	if (!video->start(provider)) {
		video->detach(provider);
		IOLog("HakiosVideo: the service did not start\n");
	}
	video->release();
}

class HakiosVideoUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosVideoUserClient);

	bool closedByClient;            /* clientClose() before the connection went: not a death */

	IOReturn frame(uint32_t sid, uint32_t ms, uint64_t * out);
	IOReturn lend(uint32_t sid);
	IOReturn take(uint32_t ms, uint64_t * out);
	IOReturn encOpen(const uint64_t * in, uint64_t * out);
	IOReturn encode(const uint64_t * in, uint64_t * out);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosVideoUserClient, IOUserClient);

static IOReturn
fromErrno(int error)
{
	switch (error) {
	case 0: return kIOReturnSuccess;
	case EBUSY: return kIOReturnBusy;
	case EAGAIN: return kIOReturnNotReady;
	case ENOENT: return kIOReturnUnderrun;
	case EINVAL: return kIOReturnBadArgument;
	case E2BIG: return kIOReturnOverrun;
	case EFAULT: return kIOReturnVMError;
	case ENODEV: return kIOReturnNoDevice;
	case ENXIO: return kIOReturnNotOpen;
	case ENOSPC: return kIOReturnNoSpace;
	case ENOMEM: return kIOReturnNoMemory;
	case ENOTSUP: return kIOReturnUnsupported;
	default: return kIOReturnIOError;
	}
}

/* the open refused once VIDEO_DEATHS clients have died holding the service (IOServiceOpen fails: the decoder declines) */
bool
HakiosVideoUserClient::start(IOService * provider)
{
	if (gVideoDeaths >= VIDEO_DEATHS) {
		return false;
	}
	return IOUserClient::start(provider);
}

/* (also called when the connection's last send right goes after a close: counted only without one) */
IOReturn
HakiosVideoUserClient::clientDied(void)
{
	if (!closedByClient) {
		SInt32 n = OSIncrementAtomic(&gVideoDeaths) + 1;

		IOLog("HakiosVideo: a client died with the service open (%d of %d)%s\n", (int)n, VIDEO_DEATHS,
		    n >= VIDEO_DEATHS ? ": the service is off until the next boot, decoding is VideoToolbox's software" : "");
	}
	return IOUserClient::clientDied();
}

IOReturn
HakiosVideoUserClient::clientClose(void)
{
	closedByClient = true;
	IOLockLock(gVideoLock);
	if (gVideoOwner == this) {
		hakios_venus_close();
		lentDropAll();
		gVideoOwner = NULL;
	}
	IOLockUnlock(gVideoLock);
	terminate();
	return kIOReturnSuccess;
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::frame(uint32_t sid, uint32_t ms, uint64_t * out)
{
	struct hakios_venus_dst dst = { };
	MiniIOSurface * s = NULL;
	uint64_t tag = 0;
	uint32_t flags = 0, size = 0;
	int error;

	if (sid != 0) {
		s = MiniIOSurfaceCopyForCaller(sid);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		const struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];

		/* (holds(): from pixels(), which is info.offset after the memory's start) */
		if (s->client != NULL || s->kbase == NULL || s->info.planeCount < 2 ||
		    !s->holds(y->offset, (uint64_t)y->bytesPerRow * y->height) ||
		    !s->holds(c->offset, (uint64_t)c->bytesPerRow * c->height)) {
			MiniIOSurfaceDrop(s);
			return kIOReturnBadArgument;
		}
		dst.y = s->pixels() + y->offset;
		dst.c = s->pixels() + c->offset;
		dst.y_stride = y->bytesPerRow;
		dst.c_stride = c->bytesPerRow;
		dst.y_rows = y->height;
		dst.c_rows = c->height;
	}
	error = hakios_venus_frame(ms, sid != 0 ? &dst : NULL, &tag, &flags, &size);
	if (s != NULL) {
		if (error == 0) {
			s->shared()->seed++;    /* (somebody has written the pixels) */
		}
		MiniIOSurfaceDrop(s);
	}
	out[0] = tag;
	out[1] = flags;
	out[2] = size;
	return fromErrno(error);
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::lend(uint32_t sid)
{
	MiniIOSurface * s = MiniIOSurfaceCopyForCaller(sid);
	unsigned slot;
	int error;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	for (slot = 0; slot < 64 && gLent[slot] != NULL; slot++) {
	}
	const struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];
	uint64_t at = (uint64_t)s->info.offset + y->offset;

	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] == s) {    /* (lent already: the core has it) */
			MiniIOSurfaceDrop(s);
			return kIOReturnExclusiveAccess;
		}
	}
	if (slot == 64) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoSpace;
	}
	if (s->client != NULL || s->kbase == NULL || s->info.planeCount < 2 || y->bytesPerRow != c->bytesPerRow ||
	    c->offset <= y->offset || at >= s->info.allocSize) {
		IOLog("HakiosVideo: surface %u not lent: client %d, kbase %d, %u planes, rows %u/%u, offsets %u/%u, at %llu of %u\n",
		    sid, s->client != NULL, s->kbase != NULL, s->info.planeCount, y->bytesPerRow, c->bytesPerRow, y->offset,
		    c->offset, at, s->info.allocSize);
		MiniIOSurfaceDrop(s);
		return kIOReturnBadArgument;
	}
	error = hakios_venus_lend(sid, (uint64_t)(uintptr_t)(s->kpixels + at), s->info.allocSize - at, y->bytesPerRow,
	    (uint64_t)c->offset - y->offset);
	if (error != 0) {
		MiniIOSurfaceDrop(s);
		return fromErrno(error);
	}
	gLent[slot] = s;
	return kIOReturnSuccess;
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::take(uint32_t ms, uint64_t * out)
{
	uint64_t tag = 0;
	uint32_t sid = 0, flags = 0, size = 0;
	int filled = 0, error = hakios_venus_take(ms, &sid, &tag, &flags, &size, &filled);

	if (error == 0) {
		MiniIOSurface * s = lentTake(sid);

		if (s != NULL) {
			if (filled) {
				s->shared()->seed++;    /* (somebody has written the pixels) */
			}
			MiniIOSurfaceDrop(s);
		}
	}
	out[0] = tag;
	out[1] = flags;
	out[2] = size;
	out[3] = sid;
	out[4] = (uint64_t)filled;
	return fromErrno(error);
}

/* (with gVideoLock held, no owner) */
IOReturn
HakiosVideoUserClient::encOpen(const uint64_t * in, uint64_t * out)
{
	struct venus_enc_cfg cfg = { };
	uint32_t room = 0;
	int error;

	for (int i = 0; i < 7; i++) {
		if (in[i] > UINT32_MAX) {
			return kIOReturnBadArgument;
		}
	}
	if (in[2] > 1) {
		return kIOReturnUnsupported;
	}
	cfg.w = (uint32_t)in[0];
	cfg.h = (uint32_t)in[1];
	cfg.hevc = in[2] == 1;
	cfg.fps = (uint32_t)in[3];
	cfg.bitrate = (uint32_t)in[4];
	cfg.gop = (uint32_t)in[5];
	cfg.profile = (uint32_t)in[6];
	error = hakios_venus_enc_open(&cfg, &room);
	if (error == 0) {
		gVideoOwner = this;
		gEncW = cfg.w;
		gEncH = cfg.h;
		out[0] = room;
	}
	return fromErrno(error);
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::encode(const uint64_t * in, uint64_t * out)
{
	MiniIOSurface * s;
	uint32_t len = 0;
	int error;

	if (in[0] > UINT32_MAX || in[3] > UINT32_MAX) {
		return kIOReturnBadArgument;
	}
	s = MiniIOSurfaceCopyForCaller((uint32_t)in[0]);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	const struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];
	const uint64_t at = (uint64_t)s->info.offset + y->offset;

	/* ('420v' alone: the stream does not say full range; every row the core or the copy reads is the surface's: holds() counts from pixels()) */
	if (s->kpixels == NULL || s->info.planeCount != 2 || s->info.pixelFormat != 0x34323076 ||
	    y->width < gEncW || y->height < gEncH || y->bytesPerRow < gEncW || c->height < gEncH / 2 || c->bytesPerRow < gEncW ||
	    c->offset <= y->offset || at >= s->info.allocSize || !s->holds(y->offset, (uint64_t)y->bytesPerRow * y->height) ||
	    !s->holds(c->offset, (uint64_t)c->bytesPerRow * c->height)) {
		MiniIOSurfaceDrop(s);
		return kIOReturnBadArgument;
	}
	struct hakios_venus_src src = { s->pixels() + y->offset, s->pixels() + c->offset, s->info.allocSize - at, y->bytesPerRow,
		                        c->bytesPerRow };

	error = hakios_venus_encode(&src, in[1] != 0, in[2], (uint32_t)in[3], &len);
	MiniIOSurfaceDrop(s);
	out[0] = len;
	return fromErrno(error);
}

IOReturn
HakiosVideoUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static const uint32_t ins[9] = { 2, 4, 2, 0, 1, 1, 7, 4, 2 }, outs[9] = { 0, 0, 3, 0, 0, 5, 1, 1, 0 };
	IOReturn ret = kIOReturnSuccess;

	(void)dispatch, (void)target, (void)reference;
	if (selector > 8 || (args->scalarInputCount != ins[selector] && !(selector == 0 && (args->scalarInputCount == 3 || args->scalarInputCount == 4))) ||
	    args->scalarOutputCount < outs[selector]) {
		return kIOReturnBadArgument;
	}
	args->scalarOutputCount = outs[selector];
	IOLockLock(gVideoLock);
	if (selector == 0) {
		if (gVideoOwner != NULL) {
			ret = kIOReturnBusy;
		} else if (args->scalarInputCount == 4 && args->scalarInput[3] > 1) {
			ret = kIOReturnUnsupported;     /* (a codec other than 0 H.264 and 1 HEVC: never taken for H.264) */
		} else if ((ret = fromErrno(hakios_venus_open((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1],
		    args->scalarInputCount >= 3 && args->scalarInput[2] == 1,
		    args->scalarInputCount == 4 && args->scalarInput[3] == 1 ? 0x2000u : 2u /* HFI_CODEC_ */))) ==
		    kIOReturnSuccess) {
			gVideoOwner = this;
		}
	} else if (selector == 6) {
		if (gVideoOwner == this) {      /* (with new settings: ended and started in one hold of the lock, nobody comes between) */
			hakios_venus_close();
			lentDropAll();
			gVideoOwner = NULL;
		}
		ret = gVideoOwner != NULL ? kIOReturnBusy : encOpen(args->scalarInput, args->scalarOutput);
	} else if (gVideoOwner != this) {
		ret = kIOReturnNotOpen;
	} else if (selector == 1) {
		ret = fromErrno(hakios_venus_decode(args->scalarInput[0], (uint32_t)args->scalarInput[1], args->scalarInput[2],
		    args->scalarInput[3] != 0));
	} else if (selector == 2) {
		ret = frame((uint32_t)args->scalarInput[0], (uint32_t)(args->scalarInput[1] < 1000 ? args->scalarInput[1] : 1000), args->scalarOutput);
	} else if (selector == 4) {
		ret = lend((uint32_t)args->scalarInput[0]);
	} else if (selector == 5) {
		ret = take((uint32_t)(args->scalarInput[0] < 1000 ? args->scalarInput[0] : 1000), args->scalarOutput);
	} else if (selector == 7) {
		ret = encode(args->scalarInput, args->scalarOutput);
	} else if (selector == 8) {
		ret = args->scalarInput[0] > UINT32_MAX || args->scalarInput[1] > UINT32_MAX ? kIOReturnBadArgument :
		    fromErrno(hakios_venus_enc_rate((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1]));
	} else {
		hakios_venus_close();
		lentDropAll();
		gVideoOwner = NULL;
	}
	IOLockUnlock(gVideoLock);
	return ret;
}
