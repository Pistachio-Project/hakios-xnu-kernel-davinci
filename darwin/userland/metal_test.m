/*
 * metal_test: the Metal plug-in's own paths on the phone's GPU, for a job list (rc.jobs.metal), as root:
 *
 *   metal_test       says a "metal_test: PASS" or "FAIL" line for each
 *
 * It needs boot-arg metal_procs=metal_test: the plug-in shows the device to named programs only. No shader is used (a pass that
 * clears, copies, events), so nothing has to be compiled. The surfaces here have rows of 480 bytes, which the GPU cannot take: the
 * plug-in draws into a copy of its own and writes it back (HakiosMetalCA.m: -hakiosShadow:).
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#define W 100
#define H 64
#define ROW 480

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;

static void
say(BOOL ok, const char *what, const char *more)
{
	printf("metal_test: %s %s%s%s\n", ok ? "PASS" : "FAIL", what, more[0] ? ": " : "", more);
	fflush(stdout);
}

static IOSurfaceRef
surface(void)
{
	NSDictionary *d = @{ @"IOSurfaceWidth": @W, @"IOSurfaceHeight": @H, @"IOSurfaceBytesPerElement": @4, @"IOSurfaceBytesPerRow": @ROW,
			     @"IOSurfaceAllocSize": @(ROW * H), @"IOSurfacePixelFormat": @(0x42475241) };
	return IOSurfaceCreate((CFDictionaryRef)d);
}

/* rows FROM to TO of the surface, by the processor */
static void
paint(IOSurfaceRef s, unsigned from, unsigned to, uint32_t v)
{
	IOSurfaceLock(s, 0, NULL);
	for (unsigned y = from; y < to; y++) {
		uint32_t *p = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s));
		for (unsigned x = 0; x < W; x++) p[x] = v;
	}
	IOSurfaceUnlock(s, 0, NULL);
}

static uint32_t
pixel(IOSurfaceRef s, unsigned x, unsigned y)
{
	uint32_t v;

	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	v = *(uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s) + 4 * x);
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return v;
}

static id<MTLTexture>
over(IOSurfaceRef s)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];

	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
	return [dev newTextureWithDescriptor:d iosurface:s plane:0];
}

/* a pass that only clears T to COLOUR (0 or 1 a channel, so that sRGB is the same) */
static void
clear(id<MTLCommandBuffer> cb, id<MTLTexture> t, double r, double g, double b)
{
	MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];

	p.colorAttachments[0].texture = t;
	p.colorAttachments[0].loadAction = MTLLoadActionClear;
	p.colorAttachments[0].storeAction = MTLStoreActionStore;
	p.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1);
	[[cb renderCommandEncoderWithDescriptor:p] endEncoding];
}

static BOOL
done(id<MTLCommandBuffer> cb, unsigned seconds)
{
	dispatch_semaphore_t s = dispatch_semaphore_create(0);

	[cb addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c; dispatch_semaphore_signal(s); }];
	[cb commit];
	return dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC)) == 0;
}

static void
colour(const char *what, IOSurfaceRef s, uint32_t want, BOOL finished)
{
	char more[96];
	uint32_t a = pixel(s, 0, 0), b = pixel(s, W - 1, H - 1);

	snprintf(more, sizeof(more), "%s%08x %08x, wanted %08x", finished ? "" : "NOT FINISHED, ", a, b, want);
	say(finished && a == want && b == want, what, more);
}

static void
shadows(void)
{
	IOSurfaceRef s = surface();
	id<MTLTexture> t = over(s);
	char more[96];

	if (t == nil || IOSurfaceGetBytesPerRow(s) != ROW) {
		say(NO, "a texture over rows of 480 bytes", "none");
		return;
	}
	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		clear(cb, t, 1, 0, 0);
		colour("a pass draws into the surface", s, 0xffff0000, done(cb, 5));
	}
	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLTexture> view = [t newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
		clear(cb, view, 0, 1, 0);
		colour("a pass draws through a view", s, 0xff00ff00, done(cb, 5));
	}
	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBlitCommandEncoder> e;
		MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
		id<MTLTexture> plain;

		d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
		plain = [dev newTextureWithDescriptor:d];
		clear(cb, plain, 0, 0, 1);
		e = [cb blitCommandEncoder];
		[e copyFromTexture:plain sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toTexture:t
			destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
		[e endEncoding];
		colour("a copy into the surface", s, 0xff0000ff, done(cb, 5));
	}
	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLBuffer> to = [dev newBufferWithLength:W * H * 4 + 4096 options:MTLResourceStorageModeShared];
		id<MTLBlitCommandEncoder> e;
		uint32_t got;
		BOOL finished;

		paint(s, 0, H, 0xff123456);
		e = [cb blitCommandEncoder];
		[e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:to
			destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
		[e endEncoding];
		finished = done(cb, 5);
		got = ((uint32_t *)[to contents])[W + 1];
		snprintf(more, sizeof(more), "%08x, wanted ff123456", got);
		say(finished && got == 0xff123456, "a copy out of the surface sees what the processor wrote", more);
	}
	{
		uint32_t rows[W * 4], got = 0;

		for (unsigned i = 0; i < W * 4; i++) rows[i] = 0xff654321;
		[t replaceRegion:MTLRegionMake2D(0, 0, W, 4) mipmapLevel:0 withBytes:rows bytesPerRow:W * 4];
		snprintf(more, sizeof(more), "%08x and below it %08x, wanted ff654321 and ff123456", pixel(s, 3, 3), pixel(s, 3, 4));
		say(pixel(s, 3, 3) == 0xff654321 && pixel(s, 3, 4) == 0xff123456, "replaceRegion reaches the surface", more);
		paint(s, 0, H, 0xffabcdef);
		[t getBytes:&got bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(5, 5, 1, 1) mipmapLevel:0];
		snprintf(more, sizeof(more), "%08x, wanted ffabcdef", got);
		say(got == 0xffabcdef, "getBytes sees what the processor wrote", more);
	}
	@autoreleasepool {   /* a command buffer dropped without -commit must not stop later refreshes */
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		clear(cb, t, 1, 1, 1);
	}
	{
		uint32_t got = 0;

		paint(s, 0, H, 0xff010203);
		[t getBytes:&got bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(5, 5, 1, 1) mipmapLevel:0];
		snprintf(more, sizeof(more), "%08x, wanted ff010203", got);
		say(got == 0xff010203, "a dropped command buffer leaves the copy refreshable", more);
	}
	/* a pass a round over the whole surface while the processor writes it and the last rounds' work completes: a crash or a stop is the failure */
	{
		dispatch_group_t g = dispatch_group_create();
		__block atomic_int stop = 0;
		unsigned bad = 0;

		dispatch_group_async(g, dispatch_get_global_queue(0, 0), ^{
			for (unsigned i = 0; !atomic_load(&stop); i++) {
				paint(s, H / 2, H, 0xff000000 | i);
				usleep(200);
			}
		});
		for (unsigned i = 0; i < 2000; i++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				clear(cb, t, i & 1, (i >> 1) & 1, 0);
				if (i % 50 == 49) bad += !done(cb, 5);
				else [cb commit];
			}
		}
		atomic_store(&stop, 1);
		dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			clear(cb, t, 1, 0, 1);
			bad += !done(cb, 5);
		}
		snprintf(more, sizeof(more), "%u not finished, the top %08x, wanted ffff00ff", bad, pixel(s, 0, 0));
		say(bad == 0 && pixel(s, 0, 0) == 0xffff00ff, "2000 passes while the processor writes", more);
	}
	[t release];
	CFRelease(s);
}

static void
events(void)
{
	id<MTLEvent> e = [dev newEvent], x = [dev newEvent];
	id<MTLCommandQueue> other = [dev newCommandQueue];
	id<MTLCommandBuffer> a, b;
	dispatch_semaphore_t sa = dispatch_semaphore_create(0), sb = dispatch_semaphore_create(0);
	const dispatch_time_t until = dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC);
	char more[96];
	BOOL fa, fb;

	a = [[dev newCommandQueue] commandBuffer];
	[a encodeSignalEvent:e value:1];
	[a encodeWaitForEvent:e value:1];
	say(done(a, 5), "a buffer waits for its own earlier signal", "");
	a = [[dev newCommandQueue] commandBuffer];
	b = [other commandBuffer];
	[a encodeSignalEvent:x value:1];
	[a encodeWaitForEvent:x value:2];
	[b encodeWaitForEvent:x value:1];
	[b encodeSignalEvent:x value:2];
	[a addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c; dispatch_semaphore_signal(sa); }];
	[b addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c; dispatch_semaphore_signal(sb); }];
	[a commit];
	[b commit];
	fa = dispatch_semaphore_wait(sa, until) == 0;
	fb = dispatch_semaphore_wait(sb, until) == 0;
	snprintf(more, sizeof(more), "first %s (status %lu), second %s (status %lu)", fa ? "ended" : "HANGS", (unsigned long)a.status, fb ? "ended" : "HANGS",
		 (unsigned long)b.status);
	say(fa && fb, "two queues that wait for each other end", more);
}

static void
heap(void)
{
	MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];
	MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
	id<MTLHeap> h;
	unsigned made = 0;
	char more[64];

	hd.size = 3 * [dev heapTextureSizeAndAlignWithDescriptor:d].size;
	hd.storageMode = MTLStorageModeShared;
	d.storageMode = MTLStorageModeShared;
	h = [dev newHeapWithDescriptor:hd];
	for (unsigned i = 0; i < 100; i++) {
		@autoreleasepool {
			id<MTLTexture> t = [h newTextureWithDescriptor:d];
			made += t != nil;
			[t release];
		}
	}
	snprintf(more, sizeof(more), "%u of 100 made, %lu bytes counted at the end", made, (unsigned long)[h usedSize]);
	say(made == 100 && [h usedSize] == 0, "a heap gets its space back", more);
}

static void
handlers(void)
{
	__block atomic_int wrong = 0, ended = 0;
	id<MTLBuffer> b = [dev newBufferWithLength:4096 options:0];
	char more[64];

	for (int i = 0; i < 3000; i++) {
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
			atomic_int *scheduled = calloc(1, sizeof(*scheduled));

			[e fillBuffer:b range:NSMakeRange(0, 16) value:1];
			[e endEncoding];
			[cb addScheduledHandler:^(id<MTLCommandBuffer> c) { (void)c; atomic_store(scheduled, 1); }];
			[cb addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c; if (!atomic_load(scheduled)) atomic_fetch_add(&wrong, 1); atomic_fetch_add(&ended, 1); }];
			[cb commit];
			if (i % 32 == 31) [cb waitUntilCompleted];
		}
	}
	for (int i = 0; i < 500 && atomic_load(&ended) != 3000; i++) usleep(10000);
	snprintf(more, sizeof(more), "%d of %d completed first", atomic_load(&wrong), atomic_load(&ended));
	say(atomic_load(&wrong) == 0 && atomic_load(&ended) == 3000, "scheduled handlers come before completed ones", more);
}

static int drawables;
@interface Drawable : NSObject
@end
@implementation Drawable
- (void)present { }
- (void)dealloc { drawables--; [super dealloc]; }
@end

static void
small(void)
{
	MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
	id<MTLSamplerState> one, two;
	char more[96];

	@autoreleasepool {
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		Drawable *d = [[Drawable alloc] init];

		drawables = 1;
		[cb presentDrawable:(id<MTLDrawable>)d];
		[d release];
	}
	say(drawables == 0, "a dropped command buffer lets its drawable go", "");
	sd.supportArgumentBuffers = YES;
	one = [dev newSamplerStateWithDescriptor:sd];
	two = [dev newSamplerStateWithDescriptor:sd];
	snprintf(more, sizeof(more), "%llu and %llu", [one gpuResourceID]._impl, [two gpuResourceID]._impl);
	say([one gpuResourceID]._impl == [two gpuResourceID]._impl && [one gpuResourceID]._impl != 0, "equal samplers are one", more);
}

int
main(void)
{
	@autoreleasepool {
		dev = MTLCreateSystemDefaultDevice();
		if (dev == nil) {
			say(NO, "a device", "none (boot-arg metal_procs=metal_test?)");
			return 1;
		}
		queue = [dev newCommandQueue];
		shadows();
		heap();
		handlers();
		small();
		events();   /* last: a hang here leaves two buffers behind */
	}
	printf("metal_test: DONE\n");
	return 0;
}
