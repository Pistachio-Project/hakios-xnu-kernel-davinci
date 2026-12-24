/*
 * The driver's core as C, for hakios's Metal plug-in (userland/src/HakiosMetalCA.m), which is C and Objective-C and does
 * not take C++ classes. Every object is an opaque pointer, every call says by its result whether it worked, and a
 * failure leaves its reason for hakios_metal_error().
 *
 *   device          the GPU, or NULL when the kernel has none to give (no gpu=1, no firmware, QEMU)
 *   buffer          GPU memory with its CPU mapping (write-combined) and its GPU address
 *   library         a .metallib taken apart: its functions by name, each one's AIR
 *   kernel          a compute function compiled for this GPU, in this process (the compiler is built in with MESA=1)
 *   queue           command buffers complete in commit order; their callbacks run on the queue's own thread
 *   command buffer  copy and fill, done by the GPU's command processor; a kernel dispatched over a grid; commit; wait
 */
#ifndef HAKIOS_METAL_H
#define HAKIOS_METAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hakios_metal_device hakios_metal_device;
typedef struct hakios_metal_buffer hakios_metal_buffer;
typedef struct hakios_metal_library hakios_metal_library;
typedef struct hakios_metal_kernel hakios_metal_kernel;
typedef struct hakios_metal_queue hakios_metal_queue;
typedef struct hakios_metal_cb hakios_metal_cb;

enum hakios_metal_status {
	HAKIOS_METAL_NOT_ENQUEUED = 0,  /* as MTLCommandBufferStatus numbers them */
	HAKIOS_METAL_ENQUEUED = 1,
	HAKIOS_METAL_COMMITTED = 2,
	HAKIOS_METAL_SCHEDULED = 3,
	HAKIOS_METAL_COMPLETED = 4,
	HAKIOS_METAL_ERROR = 5,
};

/* a function's type in a .metallib, as the container's TYPE tag numbers them (MTLFunctionType is these plus one) */
enum hakios_metal_function_type {
	HAKIOS_METAL_FUNCTION_VERTEX = 0,
	HAKIOS_METAL_FUNCTION_FRAGMENT = 1,
	HAKIOS_METAL_FUNCTION_KERNEL = 2,
};

/* what a compiled kernel binds (the plug-in's reflection, and what the encoder must be given) */
enum hakios_metal_resource_kind {
	HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER = 0,   /* [[buffer(n)]] of constant address space */
	HAKIOS_METAL_RESOURCE_DEVICE_BUFFER = 1,     /* [[buffer(n)]] of device address space */
	HAKIOS_METAL_RESOURCE_THREADGROUP_BUFFER = 2,
	HAKIOS_METAL_RESOURCE_TEXTURE = 3,           /* [[texture(n)]] declared read or sample: sampled through the texture table */
	HAKIOS_METAL_RESOURCE_IMAGE = 4,             /* [[texture(n)]] declared write or read_write: stored through an IBO slot */
	HAKIOS_METAL_RESOURCE_SAMPLER = 5,           /* [[sampler(m)]] */
};

/* Textures: MTLTextureType, MTLPixelFormat, MTLTextureUsage and MTLSamplerDescriptor's fields are passed as Metal's own
 * numbers (MTLTexture.h, MTLPixelFormat.h, MTLSampler.h, MTLDepthStencil.h), so the plug-in hands them through. What
 * is served: type 2 (2D), one level, one slice, formats 10 (R8Unorm), 30 (RG8Unorm), 53 (R32Uint), 55 (R32Float),
 * 70 (RGBA8Unorm), 71 (RGBA8Unorm_sRGB), 80 (BGRA8Unorm), 81 (BGRA8Unorm_sRGB), 115 (RGBA16Float), 123 (RGBA32Uint),
 * 125 (RGBA32Float); usage bits 1 (shader read) and 2 (shader write). Anything else: NULL with the reason. */
typedef struct hakios_metal_texture hakios_metal_texture;
typedef struct hakios_metal_sampler hakios_metal_sampler;

/* the last failure on this thread, in words */
const char *hakios_metal_error(void);

hakios_metal_device *hakios_metal_open(void);
/* whether this driver's tables are for a GPU of that chip ID (hakios_metal_open() refuses any other, with hakios_metal_error()) */
bool hakios_metal_chip_known(uint32_t chip);
/* (for the tests: a device on the fake GPU, which runs the packets in this process) */
hakios_metal_device *hakios_metal_open_fake(void);
void hakios_metal_close(hakios_metal_device *device);
/* the chip id (0x06030500 on the phone: the kernel's GPU_ID is 0, the chip id is what names the GPU) */
uint64_t hakios_metal_gpu_id(hakios_metal_device *device);
/* whether kernels can be compiled in this build (MESA=1); without it hakios_metal_kernel_compile* refuse by name */
int hakios_metal_has_compiler(void);
/* the stage cache's tally since the process began: stages read from the writable cache, from the seed, compiled (misses), the
 * milliseconds spent compiling and reading, and the stages compiled with no cache directory at all */
/* monotonic totals since the process began (the frame hitch lines' before and after): buffers made, KB of them, textures given memory afresh, stages compiled */
void hakios_metal_activity(unsigned long long *buffers, unsigned long long *kb, unsigned long long *texture_misses, unsigned long long *stage_misses);
/* the texture memory cache's tally since the last call (Gpu::recycleBo): found again, made afresh, let go, and KB held now */
/* the 5 s line's account of memory, read and reset: milliseconds memory was short, episodes of it, fewest free MB seen (all ones: no sample),
 * KB the memory-short trim of the texture cache threw away; and the three sizes the cache made afresh most (SIZES[i] 0: none) with counts */
void hakios_metal_memory_report(unsigned long long *low_ms, unsigned long long *episodes, unsigned long long *min_free_mb, unsigned long long *trimmed_kb);
void hakios_metal_fresh_top(unsigned long long *sizes /* [3] */, unsigned long long *counts /* [3] */);
void hakios_metal_texture_pool_counts(unsigned long long *hits, unsigned long long *misses, unsigned long long *trimmed, unsigned long long *cached_kb);
/* the buffer pool's tally since the last call: given back, refused as still held, refused as the pool was full, and the 1 MB+ made */
/* ...and the slabs the pool's own thread made ahead (HAKIOS_METAL_PREFILL, MB in HAKIOS_METAL_PREFILL_MB, 16) and the ones it was asked for */
/* boot-arg metal_prewarm=MB (the plug-in, window server only): a thread of its own, at low priority, makes texture memory ahead
 * for the cache (MB / 2; sizes learned in DIR/prewarm-sizes.txt, then guesses) and then keeps house every 5 s (the learned sizes
 * to the file, the cache's trim); the first two queues that commit a pass rendering into an IOSurface-backed texture (CoreAnimation's) make buffers ahead for their
 * pools (MB / 4 each, hakios_metal_queue_prewarm, called at such a commit); LOG gets "prewarm: ..." lines. REPORT: allocations served
 * by memory made ahead (cache, pools) since the last call, their KB, the KB the caches still hold; counters only, any thread */
void hakios_metal_prewarm_start(hakios_metal_device *d, unsigned mb, const char *dir, void (*log)(const char *line));
void hakios_metal_prewarm_report(unsigned long long *tex_served, unsigned long long *pool_served, unsigned long long *served_kb,
				 unsigned long long *held_kb);
void hakios_metal_queue_prewarm(hakios_metal_queue *queue);
/* boot-arg metal_async_free=1 (metal_async_free_mb=N, 32: the bytes that may wait): the unmap and close of a buffer that cannot be recycled
 * is done by a low-priority thread of the device (after the buffer's last use, as before), not by the thread that let it go; inline when
 * the queue is full or memory is short. REPORT: the tally since the last call (closes done there, their bytes, most waiting at once,
 * the ones done inline); counters only, any thread */
void hakios_metal_async_free_start(hakios_metal_device *d, unsigned mb);
void hakios_metal_async_free_report(unsigned long long *closes, unsigned long long *bytes, unsigned long long *queue_max,
				    unsigned long long *inline_frees);
/* the tally since the last call: frees handed to the async-free thread, and the most bytes waiting for it at once; counters only, any thread */
void hakios_metal_async_free_deferred(unsigned long long *deferred, unsigned long long *max_pending_bytes);
/* the tally since the last call of compute dispatches on a compressed texture's linear twin: copies in, copies back, bytes of both; counters only, any thread */
void hakios_metal_twin_report(unsigned long long *copies_in, unsigned long long *copies_back, unsigned long long *bytes);
/* the tally since the last call of the command buffers' fence-to-handlers-done time (the waiter's return from the fence to the end of the
 * completion handlers): buffers, the sum and the worst, ns; counters only, any thread. Logged: "handler thread: on (...)" once */
void hakios_metal_handler_report(unsigned long long *n, unsigned long long *total_ns, unsigned long long *max_ns);
void hakios_metal_pool_counts(unsigned *given, unsigned *shared, unsigned *full, unsigned *big, unsigned *prefilled, unsigned *refills);
void hakios_metal_pool_class_counts(unsigned long long *hits, unsigned long long *misses, unsigned long long *evicted, unsigned long long *keptBytes);
/* the oldest stage-cache miss not yet told, into BUF (1 when there was one, 0 when none) */
int hakios_metal_cache_note(char *buf, size_t size);
/* stages written to the cache dir (and their bytes) and saves skipped for a full dir, since the process began */
void hakios_metal_cache_write_stats(unsigned long long *written, unsigned long long *bytes, unsigned long long *skipped_full);
void hakios_metal_compile_stats(unsigned long long *hits, unsigned long long *seed_hits, unsigned long long *misses,
				unsigned long long *compile_ms, unsigned long long *load_ms, unsigned long long *no_cache,
				unsigned long long *save_failed, unsigned long long *prefetched);

hakios_metal_buffer *hakios_metal_buffer_new(hakios_metal_device *device, uint64_t length);
void hakios_metal_buffer_free(hakios_metal_buffer *buffer);
void *hakios_metal_buffer_contents(hakios_metal_buffer *buffer);
uint64_t hakios_metal_buffer_length(hakios_metal_buffer *buffer);
uint64_t hakios_metal_buffer_gpu_address(hakios_metal_buffer *buffer);

/* a .metallib's bytes (thin or universal), copied; NULL when the file does not hold together, with the reason */
hakios_metal_library *hakios_metal_library_open(const void *data, size_t size);
void hakios_metal_library_free(hakios_metal_library *library);
unsigned hakios_metal_library_count(hakios_metal_library *library);
const char *hakios_metal_library_name(hakios_metal_library *library, unsigned i);
int hakios_metal_library_type(hakios_metal_library *library, unsigned i);   /* enum hakios_metal_function_type */

/* FUNCTION of LIBRARY compiled for this GPU (AIR to NIR to ir3, here); NULL with the reason: no such function, not a
 * compute kernel, the front end's or ir3's refusal by name, or no compiler in this build */
hakios_metal_kernel *hakios_metal_kernel_compile(hakios_metal_library *library, const char *function);
/* the same from a module's bitcode (a .bc, or a function's AIR as Metal hands it out: -[_MTLFunction bitcodeData]) */
hakios_metal_kernel *hakios_metal_kernel_compile_bitcode(const void *bitcode, size_t size);

/* One line of text into the kernel log through the open GPU connection (iokit_transport.cpp); 0 if sent, -1 if not. */
int hakios_metal_kernel_log(const char *line, size_t length);
/* A function constant the pipeline supplies (MTLFunctionConstantValues): INDEX the [[function_constant(n)]], BITS the
 * value as the bits of its type -- a bool 0 or 1, an integer or float its own bits in the low end, a vector's
 * component i at bit i * its width. A constant the module declares and the array does not name is not defined to it
 * (is_function_constant_defined) and reads as zero; an index it does not declare is ignored. */
typedef struct hakios_metal_constant {
    unsigned index;
    uint64_t bits;
    uint64_t bits_hi;   /* bits 64..127 of a constant of up to 16 bytes (a uint4), else 0 */
} hakios_metal_constant;
hakios_metal_kernel *hakios_metal_kernel_compile_bitcode_constants(const void *bitcode, size_t size,
    const hakios_metal_constant *constants, unsigned count);
void hakios_metal_kernel_free(hakios_metal_kernel *kernel);
/* Pipe warm (boot-arg metal_pipe_warm=1): kernels kept in memory by a hash of their bitcode and constants, recorded in DIR
 * (pipewarm2-PROG.bin) and rebuilt at the next start on a background thread. Call once, before the first kernel is compiled. */
void hakios_metal_pipe_warm_start(const char *dir, const char *prog);
void hakios_metal_pipe_warm_stats(unsigned long long *prebuilt, unsigned long long *prebuilt_ms, unsigned long long *avoided,
				  unsigned long long *waited, unsigned long long *in_frame);
const char *hakios_metal_kernel_name(hakios_metal_kernel *kernel);
/* the argument buffer at [[buffer(SET)]] of the function in BITCODE, as MTLFunction's -newArgumentEncoderWithBufferIndex:
 * lays it out: every member the set declares, in id order, its [[id(n)]] into IDS and its byte offset into OFFSETS (at
 * most MAX of them). Returns how many members the set has -- more than MAX means the arrays were too short -- or -1 with
 * hakios_metal_error(): the front end refused the function, or there is no set at that index. Only the front end runs. */
int hakios_metal_argument_buffer_layout(const void *bitcode, size_t size, unsigned set, unsigned *ids, unsigned *offsets, unsigned max);
/* the bytes of GPU memory DEVICE has allocated and not given back: buffers, textures and the driver's own (command
 * streams, tables); not an IOSurface's, which is its owner's. MTLDevice's currentAllocatedSize. */
uint64_t hakios_metal_device_allocated_bytes(hakios_metal_device *device);
unsigned hakios_metal_kernel_resource_count(hakios_metal_kernel *kernel);
/* resource I: its kind, Metal index and declared size in bytes (0 when the metadata gives none); -1 past the count */
int hakios_metal_kernel_resource(hakios_metal_kernel *kernel, unsigned i, unsigned *kind, unsigned *index, unsigned *size_bytes);
/* the threadgroup size the kernel fixed, or 0 0 0 when it is the dispatch's to choose (every Metal kernel so far) */
void hakios_metal_kernel_threadgroup_size(hakios_metal_kernel *kernel, unsigned size[3]);
/* MTLComputePipelineState's numbers: the most threads a threadgroup may have, and a SIMD group's width */
unsigned hakios_metal_kernel_max_threads(hakios_metal_kernel *kernel);
unsigned hakios_metal_kernel_execution_width(hakios_metal_kernel *kernel);
unsigned hakios_metal_kernel_threadgroup_memory(hakios_metal_kernel *kernel);   /* bytes it declares statically */
unsigned hakios_metal_kernel_imageblock_bytes(hakios_metal_kernel *kernel);     /* an explicit imageblock's bytes per thread; 0 = none */
/* 1 when the kernel stores through the image at Metal texture index INDEX (0 for a sampled texture, a read-only image, or an index it has no texture at) */
int hakios_metal_kernel_texture_written(hakios_metal_kernel *kernel, unsigned index);

/* a texture of the GPU's own layout (linear rows of hakios_metal_texture_bytes_per_row bytes, the memory behind them a
 * buffer the command buffers keep alive while they use it) */
hakios_metal_texture *hakios_metal_texture_new(hakios_metal_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage);
/* a 2D, one-level RGBA8Unorm (70) or BGRA8Unorm (80) texture the GPU reads compressed (UBWC). With ShaderRead usage
 * alone, what replace and read see are its rows, copied in by the GPU before a draw or a dispatch samples it after they
 * changed. With RenderTarget usage too, it is a render target the GPU alone draws, clears, copies, samples and fetches,
 * and it has no rows: replace and read refuse it, as Metal refuses them on a private texture. Never with ShaderWrite (no
 * kernel stores into UBWC on this GPU). NULL with the reason. */
hakios_metal_texture *hakios_metal_texture_new_compressed(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned usage);
/* 1 when the texture is in the UBWC layout */
int hakios_metal_texture_is_compressed(hakios_metal_texture *texture);
/* 1 when a compressed texture of this descriptor (pixel format, size, usage as hakios_metal_texture_new_compressed takes them)
 * was found addressed as an image by a kernel on DEVICE before: the plug-in's compression policy makes such a texture linear
 * instead, since a kernel can load and store only linear rows here and a compressed one costs a twin and two copies a dispatch */
int hakios_metal_device_image_signature(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height, unsigned usage);
/* where a texture's pixels live: 0 its own memory, 1 an IOSurface, 2 a buffer's rows, 3 compressed (with rows of its own) */
unsigned hakios_metal_texture_origin(hakios_metal_texture *texture);
/* ...of LEVELS mip levels (MTLTextureDescriptor.mipmapLevelCount: 1 to floor(log2(max(width, height))) + 1) */
hakios_metal_texture *hakios_metal_texture_new_levels(hakios_metal_device *device, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned levels, unsigned usage);
unsigned hakios_metal_texture_levels(hakios_metal_texture *texture);
/* MTLStorageModeMemoryless: a 2D single-level, single-sample colour render target made with no memory. A GMEM pass keeps it in its
 * tiles and never loads or stores it; a pass that must render it in sysmem (or a split pass's store) binds it a pooled scratch buffer
 * on first need. NULL with the reason for anything else (hakios_metal_error). hakios_metal_texture_allocated_bytes is 0
 * until then. */
hakios_metal_texture *hakios_metal_texture_new_memoryless(hakios_metal_device *device, unsigned pixel_format, unsigned width,
    unsigned height, unsigned usage);
int hakios_metal_texture_is_memoryless(hakios_metal_texture *texture);
int hakios_metal_texture_has_backing(hakios_metal_texture *texture);   /* 1: memory is bound (always for a texture that is not memoryless) */
/* since the process began: scratch buffers bound to memoryless textures, memoryless attachments a GMEM pass kept in its tiles alone,
 * and the bytes of pixels (its tiles' loads and stores) and of memory (the texture a memoryless one would have been) that saved */
void hakios_metal_memoryless_stats(uint64_t *scratches, uint64_t *gmem_only, uint64_t *bytes_not_moved, uint64_t *bytes_not_allocated);
/* a 2D multisample texture (MTLTextureType2DMultisample) of SAMPLES (2 or 4) samples a pixel, a render target; it is
 * drawn into by a program of the same count (hakios_metal_program_set_samples) and resolved by hakios_metal_cb_blit
 * into a texture of one sample, pixel for pixel */
hakios_metal_texture *hakios_metal_texture_new_multisample(hakios_metal_device *device, unsigned pixel_format, unsigned width,
    unsigned height, unsigned samples, unsigned usage);
unsigned hakios_metal_texture_samples(hakios_metal_texture *texture);   /* 1, or a multisample texture's count */
/* -newTextureWithDescriptor:iosurface:plane: -- the texture's rows are IOSurface SURFACE_ID's pixels (the kernel's
 * surface buffer: drawing into it draws into what the display or another program reads), PIXEL_FORMAT, WIDTH, HEIGHT
 * and USAGE as for hakios_metal_texture_new. NULL with the reason: no such surface, a plane other than 0, a size past
 * the surface's, rows the GPU cannot take (pitch or start not a multiple of 64 bytes), a FourCC that is not the format's,
 * a depth format. */
hakios_metal_texture *hakios_metal_texture_new_iosurface(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage);
/* the same for a two-plane format (YCbCr8_420_2P, 500) over a '420f' or '420v' surface: CHROMA_OFFSET where the surface's
 * second plane starts in its memory (IOSurfaceGetBaseAddressOfPlane(s, 1) less IOSurfaceGetBaseAddress(s)) and
 * CHROMA_ROW_BYTES its rows; both planes are sampled as one texture. */
hakios_metal_texture *hakios_metal_texture_new_iosurface2(hakios_metal_device *device, unsigned surface_id, unsigned plane,
    unsigned pixel_format, unsigned width, unsigned height, unsigned usage, uint64_t chroma_offset, unsigned chroma_row_bytes);
/* -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]: a texture over BUFFER's bytes from OFFSET, BYTES_PER_ROW apart
 * (the same memory). NULL with the reason: a pitch or start that is not a multiple of 64 bytes, a pitch past the
 * descriptor's field (4 MiB less 64 bytes), rows past the buffer, a format, type or level count a buffer does not take. */
hakios_metal_texture *hakios_metal_texture_new_buffer(hakios_metal_buffer *buffer, unsigned type, unsigned pixel_format,
    unsigned width, unsigned height, unsigned usage, uint64_t offset, uint64_t bytes_per_row);
/* -newTextureViewWithPixelFormat:textureType:levels:slices:: a texture over TEXTURE's memory, of PIXEL_FORMAT and TYPE,
 * TEXTURE's levels BASE_LEVEL .. + LEVELS - 1 and slices BASE_SLICE .. + SLICES - 1 (texture.hpp: Texture::view says
 * which are served). Freed on its own; the memory lives while either does. NULL with the reason. */
/* TEXTURE sampled through a swizzle: RED..ALPHA are MTLTextureSwizzle numbers (0 zero, 1 one, 2 red, 3 green, 4 blue,
 * 5 alpha), over what TEXTURE already reads. NULL with the reason for a number past 5 */
hakios_metal_texture *hakios_metal_texture_new_swizzled(hakios_metal_texture *texture, unsigned red, unsigned green, unsigned blue, unsigned alpha);
hakios_metal_texture *hakios_metal_texture_new_view(hakios_metal_texture *texture, unsigned pixel_format, unsigned type, unsigned base_level,
    unsigned levels, unsigned base_slice, unsigned slices);
/* -heapTextureSizeAndAlignWithDescriptor:: the bytes a texture of these fields would take (TYPE and PIXEL_FORMAT
 * Metal's numbers, DEPTH a 3D texture's slices or an array's layers, 1 otherwise), allocating nothing -- the same
 * plan the texture's creation follows, so a heap sized by it holds the texture. -1 with the reason creation gives. */
int hakios_metal_texture_plan_bytes(unsigned type, unsigned pixel_format, unsigned width, unsigned height, unsigned depth, unsigned levels,
    unsigned samples, unsigned usage, uint64_t *bytes);
/* the bytes of memory TEXTURE's layout takes (MTLResource.allocatedSize); a view answers with its parent's memory */
uint64_t hakios_metal_texture_allocated_bytes(hakios_metal_texture *texture);
unsigned hakios_metal_texture_iosurface(hakios_metal_texture *texture);   /* its IOSurface's ID, 0 for a texture of its own */
/* what an argument buffer holds for TEXTURE or SAMPLER (MTLTexture/MTLSamplerState.gpuResourceID): never 0, and found
 * again by a draw or dispatch reading the argument buffer while the object lives. A buffer's is its GPU address. */
uint64_t hakios_metal_texture_resource_id(hakios_metal_texture *texture);
uint64_t hakios_metal_sampler_resource_id(hakios_metal_sampler *sampler);
void hakios_metal_texture_free(hakios_metal_texture *texture);
void *hakios_metal_texture_contents(hakios_metal_texture *texture);        /* the GPU's rows, write-combined */
uint64_t hakios_metal_texture_bytes_per_row(hakios_metal_texture *texture); /* the GPU's pitch (MTLTexture.bufferBytesPerRow) */
uint64_t hakios_metal_texture_gpu_address(hakios_metal_texture *texture);
unsigned hakios_metal_texture_width(hakios_metal_texture *texture);
unsigned hakios_metal_texture_height(hakios_metal_texture *texture);
unsigned hakios_metal_texture_format(hakios_metal_texture *texture);
unsigned hakios_metal_texture_type(hakios_metal_texture *texture);
unsigned hakios_metal_texture_usage(hakios_metal_texture *texture);
/* one pixel's bytes in its rows (the luma plane's for a two-plane format): the bytes a copy of W pixels of a row moves */
unsigned hakios_metal_texture_bytes_per_pixel(hakios_metal_texture *texture);
/* PIXEL_FORMAT's element as the core lays it out: BLOCK_W x BLOCK_H texels (1 x 1 but for a compressed format) in BYTES
 * bytes. 0 with the reason when the format is not served. */
int hakios_metal_format_block(unsigned pixel_format, unsigned *block_w, unsigned *block_h, unsigned *bytes);
/* PIXEL_FORMAT is R32Float, RG32Float or RGBA32Float (the formats supports32BitFloatFiltering is about) */
int hakios_metal_format_is_float32(unsigned pixel_format);
/* the TP filters PIXEL_FORMAT linearly (texture.hpp: formatLinearFilterable); 0 for an integer format or one not served */
int hakios_metal_format_linear_filterable(unsigned pixel_format);
/* a 3D texture (MTLTextureType3D) of DEPTH slices, one level, sampled alone (usage 1); its slices written and read as
 * -replaceRegion:...slice:withBytes:bytesPerRow:bytesPerImage: has them, Z to Z + D - 1 */
hakios_metal_texture *hakios_metal_texture_new_3d(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned depth, unsigned usage);
/* a 2D array (MTLTextureType2DArray) of LAYERS, one level, sampled alone; its layers are the slices the _3d copies move,
 * Z the layer (-replaceRegion:...slice:'s slice) */
hakios_metal_texture *hakios_metal_texture_new_array(hakios_metal_device *device, unsigned pixel_format, unsigned width, unsigned height,
    unsigned layers, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6, 3D 7) and LAYERS slices --
 * a cube array's are its faces, six a cube, in Metal's slice order; a 1D array is HEIGHT 1. One level. */
hakios_metal_texture *hakios_metal_texture_new_layers(hakios_metal_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned usage);
/* a cube (MTLTextureTypeCube) of SIZE x SIZE faces, one level, sampled alone; face f (Metal's slice) is the slice copies' Z */
hakios_metal_texture *hakios_metal_texture_new_cube(hakios_metal_device *device, unsigned pixel_format, unsigned size, unsigned usage);
/* a layered texture of TYPE (MTLTextureType: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6) with LEVELS mip levels: each
 * layer the chain of them, as fdl6 lays it (hakios_metal_texture_new_layers is LEVELS 1); LAYERS counts faces for a
 * cube or cube array, six a cube */
hakios_metal_texture *hakios_metal_texture_new_layered(hakios_metal_device *device, unsigned type, unsigned pixel_format, unsigned width,
    unsigned height, unsigned layers, unsigned levels, unsigned usage);
unsigned hakios_metal_texture_depth(hakios_metal_texture *texture);   /* a 3D texture's slices, a 2D array's layers, else 1 */
/* slices Z to Z + D - 1 of mip level LEVEL (a layered texture's levels are each layer's own; a 3D texture has one) */
int hakios_metal_texture_replace_3d(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, const void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
int hakios_metal_texture_read_3d(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h,
    unsigned d, void *bytes, uint64_t bytes_per_row, uint64_t bytes_per_image);
/* -replaceRegion:mipmapLevel:withBytes:bytesPerRow: for level 0: H rows of W pixels from BYTES, the caller's rows
 * BYTES_PER_ROW apart, into the texture at (X, Y); the pitch conversion happens here. -1 with the reason: a region outside
 * the texture, a stride shorter than W pixels. */
/*
 * The whole of an RGBA8 texture from a '420f' (FULL) or '420v' surface's two planes, CHROMA_WIDTH x CHROMA_HEIGHT the second's
 * in CbCr pairs: MATRIX 1 is BT.601's, 2 BT.709's, and 0 takes the planes as they are (R Cr, G Y, B Cb).
 */
int hakios_metal_texture_replace_ycbcr(hakios_metal_texture *texture, const uint8_t *luma, size_t luma_row, const uint8_t *chroma,
				       size_t chroma_row, size_t chroma_width, size_t chroma_height, int matrix, int full);
int hakios_metal_texture_replace(hakios_metal_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    const void *bytes, uint64_t bytes_per_row);
/* -getBytes:bytesPerRow:fromRegion:mipmapLevel:, the other way */
int hakios_metal_texture_read(hakios_metal_texture *texture, unsigned x, unsigned y, unsigned w, unsigned h,
    void *bytes, uint64_t bytes_per_row);
/* the two of mip level LEVEL (the region inside that level's size) */
int hakios_metal_texture_replace_level(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, const void *bytes, uint64_t bytes_per_row);
int hakios_metal_texture_read_level(hakios_metal_texture *texture, unsigned level, unsigned x, unsigned y, unsigned w,
    unsigned h, void *bytes, uint64_t bytes_per_row);
/* whether BUFFER's bytes from OFFSET hold all that a write of a W x H region of TEXTURE reads from a pointer there:
 * hakios_metal_texture_replace_level's rows (D 0) or hakios_metal_texture_replace_3d's D images, at BYTES_PER_ROW and
 * BYTES_PER_IMAGE, in TEXTURE's format. What a copy out of a buffer's memory by the processor checks first: the offset
 * and the strides are a caller's (an MTLBlitCommandEncoder's), and the copy would read past the buffer. 0, or -1 with
 * the reason. */
int hakios_metal_buffer_holds_region(hakios_metal_buffer *buffer, uint64_t offset, hakios_metal_texture *texture, unsigned w, unsigned h,
    unsigned d, uint64_t bytes_per_row, uint64_t bytes_per_image);

/* MTLSamplerDescriptor's fields, Metal's numbering and defaults (zero everywhere but normalized_coordinates 1,
 * lod_max_clamp FLT_MAX, max_anisotropy 1) */
struct hakios_metal_sampler_desc {
	unsigned min_filter, mag_filter;      /* MTLSamplerMinMagFilter: Nearest 0, Linear 1 */
	unsigned mip_filter;                  /* MTLSamplerMipFilter: NotMipmapped 0, Nearest 1, Linear 2 */
	unsigned s_address, t_address, r_address;   /* MTLSamplerAddressMode: ClampToEdge 0, MirrorClampToEdge 1, Repeat 2, MirrorRepeat 3, ClampToZero 4, ClampToBorderColor 5 */
	int normalized_coordinates;
	float lod_min_clamp, lod_max_clamp;
	unsigned max_anisotropy;
	unsigned compare_function;            /* MTLCompareFunction: Never 0 .. Always 7 */
	unsigned border_color;                /* MTLSamplerBorderColor: TransparentBlack 0, OpaqueBlack 1, OpaqueWhite 2 */
};
/* NULL with the reason for a mode not served (texture.hpp: makeSampler) */
hakios_metal_sampler *hakios_metal_sampler_new(hakios_metal_device *device, const struct hakios_metal_sampler_desc *desc);
void hakios_metal_sampler_free(hakios_metal_sampler *sampler);
const uint32_t *hakios_metal_sampler_words(hakios_metal_sampler *sampler);   /* the four TEX_SAMP dwords, for the tests */

/* resource I of a kernel when it is a texture, image or sampler: the dimension (MTLTextureType numbering, 2 for 2D),
 * the element class the kernel addresses it as (0 float, 1 uint, 2 int) and the access it makes (bit 1 read, bit 2 write);
 * -1 for a buffer */
int hakios_metal_kernel_resource_texture(hakios_metal_kernel *kernel, unsigned i, unsigned *texture_type, unsigned *element,
    unsigned *access);

/* Rendering (render.hpp): a vertex function and a fragment function compiled and linked for one colour attachment, and
 * draws of them into it, in SYSMEM mode, with no depth yet. Metal's numbers are passed through as everywhere in this
 * header. */
typedef struct hakios_metal_program hakios_metal_program;

#define HAKIOS_METAL_TEXTURE_USAGE_RENDER_TARGET 4   /* MTLTextureUsageRenderTarget: hakios_metal_texture_new accepts it; a draw needs it */

/* VS of VS_LIBRARY and FS of FS_LIBRARY (the same library is fine) compiled here and linked, for a colour attachment of
 * COLOR_PIXEL_FORMAT (MTLPixelFormat, one of the served formats). NULL with the reason: not a vertex / fragment
 * function, the front end's or ir3's refusal by name, a fragment stage with more than one colour output, a depth/stencil/sample-mask output, framebuffer fetch, a varying the
 * vertex stage does not write, a vertex stage with textures, an image in either stage, a format whose element class
 * the fragment output does not match, no compiler in this build. */
hakios_metal_program *hakios_metal_program_new(hakios_metal_library *vs_library, const char *vs,
    hakios_metal_library *fs_library, const char *fs, unsigned color_pixel_format);
/* the same from two modules' bitcode (-[_MTLFunction bitcodeData] of each) */
hakios_metal_program *hakios_metal_program_new_bitcode(const void *vs_bitcode, size_t vs_size,
    const void *fs_bitcode, size_t fs_size, unsigned color_pixel_format);
/* ...each function specialised by its own constants, as each MTLFunction of a pipeline carries its own. FS_BITCODE
 * NULL (or FS_SIZE 0) is a pipeline with no fragment function: a built-in one that writes nothing is drawn, so only
 * depth and stencil come out (a depth-only pass's pipeline). */
hakios_metal_program *hakios_metal_program_new_bitcode_constants(const void *vs_bitcode, size_t vs_size,
    const hakios_metal_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned color_pixel_format);
/* a visible function a pipeline links (MTLLinkedFunctions' functions and privateFunctions): its name and its AIR */
typedef struct hakios_metal_linked {
    const char *name;
    const void *bitcode;
    size_t size;
} hakios_metal_linked;
/* ...with the COUNT functions the two stages link: a call of a function a stage only declares, which the module names
 * NAME (air.visible_function_references), is a call of LINKED's function called NAME */
hakios_metal_program *hakios_metal_program_new_bitcode_linked(const void *vs_bitcode, size_t vs_size,
    const hakios_metal_constant *vs_constants, unsigned vs_count, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, const hakios_metal_linked *linked, unsigned count,
    unsigned color_pixel_format);
/* BASE again with its fragment stage (FS_BITCODE and FS_CONSTANTS, as BASE was made) compiled for the LENGTH BYTES its
 * constant buffer at [[buffer(BINDING)]] holds (compileStage's KnownBuffer): the branches those bytes decide are decided
 * at compile time. Draws whose buffer holds exactly these bytes may use it in BASE's place; BASE's blending, vertex
 * descriptor and sample count come with it. NULL with the reason. */
hakios_metal_program *hakios_metal_program_specialize(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, size_t length);
/* ...the same, but only the bytes FOLD marks (LENGTH of them, non-zero: known) compiled as their values; the others are
 * read from the draw's buffer as in BASE. Draws whose buffer holds the same marked bytes may use it, whatever the
 * others hold. FOLD NULL: every byte, as hakios_metal_program_specialize. */
hakios_metal_program *hakios_metal_program_specialize_part(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, const uint8_t *fold, size_t length);
/* ...the same, but only from the stage cache (the writable directory, its read-ahead, a seed): NULL, with nothing compiled, when
 * no file holds it. Cheap enough for a draw: a file read and a link. */
hakios_metal_program *hakios_metal_program_specialize_cached(hakios_metal_program *base, const void *fs_bitcode, size_t fs_size,
    const hakios_metal_constant *fs_constants, unsigned fs_count, unsigned binding, const void *bytes, const uint8_t *fold, size_t length);
/* Which of the LENGTH bytes of the fragment function's constant buffer at [[buffer(BINDING)]] its control flow depends on
 * (compiler.hpp: knownBufferControlBytes): MASK gets LENGTH bytes, 1 where so. 0, or -1 with the reason. */
int hakios_metal_function_control_bytes(const void *fs_bitcode, size_t fs_size, const hakios_metal_constant *fs_constants,
    unsigned fs_count, unsigned binding, size_t length, uint8_t *mask);
/* STAGE 0 = vertex, 1 = fragment: how many instruction words that stage compiled to */
unsigned hakios_metal_program_stage_words(hakios_metal_program *program, unsigned stage);
/* a stage's register footprint as ir3 left it (full and half registers: SP_xS_CTRL_REG0), its private memory a fiber (spills) and branch stack */
int hakios_metal_program_stage_regs(hakios_metal_program *program, unsigned stage, int *full_regs, int *half_regs, unsigned *pvtmem_bytes, unsigned *branchstack);
/* a stage's instruction mix as one line ("mix: ..."): "" when the stage kept a disassembly instead */
const char *hakios_metal_program_stage_mix(hakios_metal_program *program, unsigned stage);
void hakios_metal_program_free(hakios_metal_program *program);
/* the buffers made from the kernel and those taken again from a queue's pool since the last call, and the bytes made */
void hakios_metal_buffer_counts(unsigned *made, unsigned *reused, unsigned long long *bytes);
const char *hakios_metal_program_name(hakios_metal_program *program);   /* "vs+fs" */
/* STAGE 0 = vertex, 1 = fragment: the resources that stage binds, as hakios_metal_kernel_resource reports a kernel's */
unsigned hakios_metal_program_resource_count(hakios_metal_program *program, unsigned stage);
int hakios_metal_program_resource(hakios_metal_program *program, unsigned stage, unsigned i,
    unsigned *kind, unsigned *index, unsigned *size_bytes);

/* the program's vertex descriptor (MTLRenderPipelineDescriptor.vertexDescriptor), Metal's numbers: [[attribute(INDEX)]]
 * is FORMAT (MTLVertexFormat; Float..Float4, Half2, Half4, UChar4Normalized served) at OFFSET bytes into each vertex of
 * [[buffer(BUFFER_INDEX)]]; that buffer's layout is STRIDE bytes a vertex and STEP_FUNCTION (MTLVertexStepFunction;
 * PerVertex 1 served). -1 with the reason for an index past 30. What is not served is refused by the draw, by name. */
int hakios_metal_program_set_vertex_attribute(hakios_metal_program *program, unsigned index, unsigned format, unsigned offset,
    unsigned buffer_index);
int hakios_metal_program_set_vertex_layout(hakios_metal_program *program, unsigned buffer_index, unsigned stride,
    unsigned step_function, unsigned step_rate);
/* colour attachment 0's blend (MTLRenderPipelineColorAttachmentDescriptor), Metal's numbers: ENABLED (blendingEnabled),
 * RGB_OP / ALPHA_OP (MTLBlendOperation), the four factors (MTLBlendFactor; the Source1 ones refused at the draw: no
 * dual-source blending), WRITE_MASK (MTLColorWriteMask: Red 8, Green 4, Blue 2, Alpha 1). Off with the mask 0xf until
 * this is called. What a draw cannot serve (blending into an integer format, say) it refuses by name. */
void hakios_metal_program_set_blend(hakios_metal_program *program, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);
/* MTLRenderPipelineDescriptor.rasterSampleCount: 1 (the default), 2 or 4; a draw refuses attachments of another count.
 * -1 for any other count */
int hakios_metal_program_set_samples(hakios_metal_program *program, unsigned samples);
/* ...the same for colour attachment INDEX (0 to 7; 0 is the call above): -1 past 7 */
int hakios_metal_program_set_blend_at(hakios_metal_program *program, unsigned index, int enabled, unsigned rgb_op, unsigned alpha_op,
    unsigned src_rgb, unsigned dst_rgb, unsigned src_alpha, unsigned dst_alpha, unsigned write_mask);

/* the colour attachments a draw of PROGRAM writes, as a mask: those its fragment function writes ([[color(n)]]) with a
 * write mask that lets something through (as hakios_metal_program_set_blend_at left it) */
unsigned hakios_metal_program_color_writes(hakios_metal_program *program);

struct hakios_metal_viewport { double x, y, width, height, znear, zfar; };   /* MTLViewport: origin top left, NDC y up */
struct hakios_metal_scissor { unsigned x, y, width, height; };              /* MTLScissorRect */

/* MTLRenderPassDescriptor's colour attachment 0, as the plug-in reads it */
struct hakios_metal_render_pass {
	hakios_metal_texture *color0;     /* made with usage bit 4 */
	unsigned load_action;             /* MTLLoadAction: DontCare 0, Load 1, Clear 2 (the whole attachment filled before the draw) */
	unsigned store_action;            /* MTLStoreAction: DontCare 0, Store 1; others refused */
	double clear_color[4];            /* MTLClearColor, read only for Clear: RGBA; whole numbers 0..2^32-1 for a Uint attachment */
	float blend_color[4];             /* -setBlendColorRed:green:blue:alpha:, the encoder's state each draw reads (0 by default) */
	/* the depth attachment (a Depth32Float (252) or Depth16Unorm (250) texture, made with render-target usage alone) or NULL, its MTLLoadAction
	 * and MTLStoreAction, and the clear depth (0 to 1) read for a Clear */
	hakios_metal_texture *depth;
	unsigned depth_load_action, depth_store_action;
	double clear_depth;
	/* -setDepthStencilState:'s depth half, each draw reads it: when DEPTH_STATE_SET is 0 Metal's default (compare Always,
	 * no write: no test), so that a zeroed struct is Metal's default; else DEPTH_COMPARE (MTLCompareFunction, Never 0 ..
	 * Always 7) and DEPTH_WRITE */
	int depth_state_set;
	unsigned depth_compare;
	int depth_write;
	/* colour attachments 1 to 7 (colorAttachments[1..7]), each the size of color0, TEXTURE NULL when not set, with
	 * color0's rules for the actions and the clear colour. One the fragment function writes ([[color(n)]]) is drawn
	 * into; one it does not write is cleared by a Clear and otherwise left as it is. */
	struct hakios_metal_color_attachment {
		hakios_metal_texture *texture;
		unsigned load_action, store_action;
		double clear_color[4];
		unsigned level;                   /* the mip level drawn into */
		unsigned slice;                   /* the 2D array's layer, cube's face or 3D texture's plane drawn into */
	} more[7];
	unsigned color0_level;                    /* color0's mip level drawn into (MTLRenderPassAttachmentDescriptor.level) */
	/* the stencil attachment: the depth texture itself when it is Depth32Float_Stencil8 (260), or NULL; its MTLLoadAction,
	 * MTLStoreAction and clear value (read for a Clear) */
	hakios_metal_texture *stencil;
	unsigned stencil_load_action, stencil_store_action;
	unsigned clear_stencil;
	/* -setDepthStencilState:'s stencil half and -setStencilReferenceValue:, each draw reads them: STENCIL_STATE_SET 0 is
	 * no test (Metal's default, a descriptor with no stencil faces); each face an MTLCompareFunction, three
	 * MTLStencilOperations (stencil fail, depth fail, both pass) and the read and write masks */
	int stencil_state_set;
	struct hakios_metal_stencil_face {
		unsigned compare, stencil_fail, depth_fail, pass, read_mask, write_mask;
	} stencil_front, stencil_back;
	unsigned stencil_front_reference, stencil_back_reference;
	/* the pass's visibilityResultBuffer and -setVisibilityResultMode:offset:, each draw reads them: VISIBILITY_MODE an
	 * MTLVisibilityResultMode (Disabled 0, Boolean 1, Counting 2); a kept mode adds the samples the draw lets through to
	 * the 64-bit word at VISIBILITY_OFFSET, zeroed first when VISIBILITY_RESET (the encoder's first draw into it) */
	hakios_metal_buffer *visibility;
	unsigned visibility_mode;
	uint64_t visibility_offset;
	int visibility_reset;
	/* -setCullMode: and -setFrontFacingWinding:, each draw reads them: CULL_MODE an MTLCullMode (None 0, Front 1, Back 2),
	 * WINDING the front face's MTLWinding (Clockwise 0, Metal's default; CounterClockwise 1). Zero is Metal's default for both */
	unsigned cull_mode, winding;
	unsigned color0_slice;                    /* color0's layer, face or plane drawn into (MTLRenderPassAttachmentDescriptor.slice) */
	unsigned depth_level;                     /* the depth attachment's mip level drawn into */
	unsigned depth_slice;                     /* a depth 2D array's layer drawn into (MTLRenderPassDepthAttachmentDescriptor.slice) */
};

/* One draw: PROGRAM over VERTEX_COUNT vertices from VERTEX_START, PRIMITIVE an MTLPrimitiveType (Point 0, Line 1,
 * LineStrip 2, Triangle 3, TriangleStrip 4; 3 and 4 are served), INSTANCE_COUNT (1 or more), into PASS's
 * attachment through VIEWPORT and SCISSOR (NULL: the whole attachment), with the two stages' [[buffer(n)]] tables (step
 * one: counts of 0 only). -1 with the reason when the program, the pass and the draw do not fit together; everything
 * stays alive until the command buffer completes. Each call is one complete pass (begin, state, draw, end). */
int hakios_metal_cb_draw(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count);
/* the same with the fragment stage's FS_TEXTURES[n] at [[texture(n)]] for n < FS_TEXTURE_COUNT and FS_SAMPLERS[m] at
 * [[sampler(m)]] (NULL: nothing there). -1 with the reason: a texture or sampler the fragment function samples and
 * nothing bound there, a texture whose element class is not the function's, one made without read usage.
 * hakios_metal_cb_draw is this with neither. */
int hakios_metal_cb_draw2(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:: hakios_metal_cb_draw2 with BASE_INSTANCE, the first
 * instance [[instance_id]] counts from and per-instance attributes are fetched from */
int hakios_metal_cb_draw3(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned vertex_start, unsigned vertex_count,
    unsigned instance_count, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* -drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:, the
 * tables as hakios_metal_cb_draw2's: INDEX_COUNT indices of INDEX_TYPE (MTLIndexType: UInt16 0, UInt32 1) from
 * INDEX_BUFFER at INDEX_OFFSET, BASE_VERTEX added to each (a negative one refused), primitive restart at the type's
 * all-ones as Metal has it; BASE_INSTANCE the first instance [[instance_id]] counts from. The index buffer stays alive until the command buffer completes. */
int hakios_metal_cb_draw_indexed(hakios_metal_cb *cb, hakios_metal_program *program,
    const struct hakios_metal_render_pass *pass, const struct hakios_metal_viewport *viewport,
    const struct hakios_metal_scissor *scissor, unsigned primitive, unsigned index_count, unsigned index_type,
    hakios_metal_buffer *index_buffer, uint64_t index_offset, unsigned instance_count, int base_vertex, unsigned base_instance,
    hakios_metal_buffer *const *vs_buffers, const uint64_t *vs_offsets, unsigned vs_count,
    hakios_metal_buffer *const *fs_buffers, const uint64_t *fs_offsets, unsigned fs_count,
    hakios_metal_texture *const *fs_textures, unsigned fs_texture_count,
    hakios_metal_sampler *const *fs_samplers, unsigned fs_sampler_count);
/* The vertex stage's [[texture(n)]] and [[sampler(m)]] for the draws that follow on CB (setVertexTexture /
 * setVertexSamplerState): TEXTURES[n] for n < TEXTURE_COUNT and SAMPLERS[m] for m < SAMPLER_COUNT, NULL nothing
 * there; the tables are copied, and stay until the next call (counts of 0 clear them). The draws judge them as they
 * judge the fragment stage's. Every draw call above takes them. */
void hakios_metal_cb_set_vertex_textures(hakios_metal_cb *cb, hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* A pass with no draw, as an encoder that recorded none ends: only a Clear writes anything then (PASS's load action
 * must be 2), and the attachment is filled with its clear colour. -1 with the reason otherwise. With draws, each
 * hakios_metal_cb_draw is a whole pass of its own: the caller passes the Clear to the first and Load to the rest. */
int hakios_metal_cb_clear(hakios_metal_cb *cb, const struct hakios_metal_render_pass *pass);

hakios_metal_queue *hakios_metal_queue_new(hakios_metal_device *device);
void hakios_metal_queue_free(hakios_metal_queue *queue);
/* Deferred recording, off by default: with ON, what each command buffer of this queue is told to record (draws, clears,
 * the state the draws read, the commit) is done by a thread of the queue's own, in the order it was told, and the call
 * returns at once -- a draw's encoding then runs beside the caller's next work. A refused draw or clear is reported
 * there (stderr) and fails its command buffer, as hakios_metal_cb_refuse would; the call itself returns 0. Copies,
 * fills, blits, dispatches and anything asked back wait for what was told before them. Set it with no command buffer
 * of the queue being recorded. */
void hakios_metal_queue_set_deferred(hakios_metal_queue *queue, int on);

hakios_metal_cb *hakios_metal_cb_new(hakios_metal_queue *queue);
/* the command buffer is released by its owner; one still in flight is waited for first. It may be freed inside its
 * own callback (the callback is the last thing to use the pointer). */
void hakios_metal_cb_free(hakios_metal_cb *cb);
int hakios_metal_cb_copy(hakios_metal_cb *cb, hakios_metal_buffer *from, uint64_t from_offset, hakios_metal_buffer *to,
    uint64_t to_offset, uint64_t length);
int hakios_metal_cb_fill(hakios_metal_cb *cb, hakios_metal_buffer *buffer, uint64_t offset, uint64_t length, uint8_t value);
/* -copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:...: SW x SH at (SX, SY) of FROM's level
 * FROM_LEVEL into DW x DH at (DX, DY) of TO's level TO_LEVEL, one pixel format; another size is a scale, LINEAR filtered.
 * -1 with the reason (the command buffer ends in error). */
int hakios_metal_cb_blit(hakios_metal_cb *cb, hakios_metal_texture *from, unsigned from_level, unsigned sx, unsigned sy,
    unsigned sw, unsigned sh, hakios_metal_texture *to, unsigned to_level, unsigned dx, unsigned dy, unsigned dw,
    unsigned dh, int linear);
/* FROM's level 0 into TO's level 0 turned by the 2D engine (a6xx_rotation ROTATION: 1 and 3 quarter turns, which take
 * a TO of FROM's sides swapped, 2 a half turn, 4 and 5 the flips): one pixel format, copied pixel for pixel. A
 * framebuffer CoreAnimation renders landscape over the portrait display surface goes into it so. -1 with the reason. */
/* the end of a pass that resolves multisample attachment FROM into TO's level TO_LEVEL (MTLStoreActionMultisampleResolve): with
 * hakios_metal_cb_set_msaa(cb, 1) the open pass's tiles resolve it as they store (RB event blit, for formats it can resolve),
 * otherwise, or where it cannot, the 2D engine does it after the pass; without set_msaa it is hakios_metal_cb_blit of the whole
 * level 0. -1 with the reason. */
int hakios_metal_cb_resolve(hakios_metal_cb *cb, hakios_metal_texture *from, hakios_metal_texture *to, unsigned to_level);
/* metal_msaa=2|4: multisample passes may be drawn in GMEM (default off: sysmem) */
void hakios_metal_cb_set_msaa(hakios_metal_cb *cb, int on);
/* multisample GMEM passes, attachments resolved by their tiles, and resolves left to the 2D engine, of the buffer so far */
void hakios_metal_cb_msaa_counts(hakios_metal_cb *cb, unsigned *passes, unsigned *tile_resolves, unsigned *resolve_blits);
int hakios_metal_cb_blit_rotated(hakios_metal_cb *cb, hakios_metal_texture *from, hakios_metal_texture *to, unsigned rotation);
/* What a refused draw, dispatch, copy or clear does to CB (CommandBuffer::setSkipRefused): 0, the default, ends CB in
 * error with the reason; 1 leaves that piece of work out and runs the rest, as Apple's driver runs a frame whatever is
 * wrong in it. hakios_metal_cb_refuse is the caller's own refusal of a piece of work, by the same rule; it returns -1,
 * and hakios_metal_cb_skipped how many were left out and the last reason. */
void hakios_metal_cb_skip_refused(hakios_metal_cb *cb, int on);
/* CB's passes timed by the GPU's own counter (CommandBuffer::setProfile, before anything is recorded) and, once it has
 * completed, pass I's kind (0 draw, 1 copy, 2 clear, 3 dispatch), target size, draws and microseconds; the count of
 * passes timed is returned, -1 for an I past them (any pointer may be NULL) */
void hakios_metal_cb_set_profile(hakios_metal_cb *cb, int on);
int hakios_metal_cb_pass_time(hakios_metal_cb *cb, unsigned i, unsigned *kind, unsigned *width, unsigned *height, unsigned *draws, double *us);
/* what CB holds so far (CommandBuffer::counts): passes opened, draws, dispatches, copies and clears; any pointer NULL */
/* the GMEM passes of this buffer that were binned by the hardware (VSC), and whether binning is still on for the queue (a visibility stream that overran its pitch turns it off for good) */
void hakios_metal_cb_binning(hakios_metal_cb *cb, unsigned *binned, int *binning_ok);
void hakios_metal_cb_counts(hakios_metal_cb *cb, unsigned *passes, unsigned *draws, unsigned *dispatches, unsigned *copies, unsigned *clears);
/* tiled rendering (render::Options::gmem) for CB's passes from now on, on by default; and of what CB holds, the passes
 * drawn in GMEM and their tiles, and pass I's tiles as profiled (0: in sysmem, -1 past them) */
void hakios_metal_cb_set_gmem(hakios_metal_cb *cb, int on);
/* GMEM's refinements turned off (CommandBuffer::setGmemOff's bits: 1 whole area, 2 every attachment, 4 fetch barrier) */
void hakios_metal_cb_set_gmem_off(hakios_metal_cb *cb, unsigned bits);
/* the first LINES closed passes that hold a memoryless attachment print how they went to stderr (boot-arg metal_mltrace=N); 0: none */
void hakios_metal_memoryless_trace(unsigned lines);
/* GMEM or sysmem for each of CB's passes by what such passes cost the queue before (CommandBuffer::setGmemTuned) */
void hakios_metal_cb_set_gmem_tuned(hakios_metal_cb *cb, int on);
/* GMEM only for a pass whose like had at least DRAWS draws the last time (CommandBuffer::setGmemMinDraws); 0: off */
void hakios_metal_cb_set_gmem_min_draws(hakios_metal_cb *cb, unsigned draws);
/* CB's GMEM passes binned by the hardware first, each tile drawing only the draws that reach it (CommandBuffer::setGmemBinning); ON 1 binning, 2 binning with corner passes too */
void hakios_metal_cb_set_gmem_binning(hakios_metal_cb *cb, int on);
/* binned GMEM passes skip the tile loads and stores of bins no primitive reaches (CommandBuffer::setGmemSkipEmpty; boot-arg metal_gmem_skip_empty=1) */
void hakios_metal_cb_set_gmem_skip_empty(hakios_metal_cb *cb, int on);
/* the tail of each pass: 0 the full flush and wait for idle (default), 1 the cache flush only for stages that store to buffers,
 * 2 also no wait for idle ahead of the flush events (boot-arg metal_pass_sync) */
void hakios_metal_cb_set_pass_sync(hakios_metal_cb *cb, int level);
/* sysmem framebuffer-fetch barrier: 0 WFI, CCU flush, wait on its word, invalidate, WFI (default); 1 turnip's: flush event, invalidate, one WFI (boot-arg metal_fetch_barrier) */
void hakios_metal_cb_set_fetch_barrier(hakios_metal_cb *cb, int mode);
/* 0: no wait for idle after each GMEM tile's stores (boot-arg metal_gmem_tile_wfi, default 1) */
void hakios_metal_cb_set_gmem_tile_wfi(hakios_metal_cb *cb, int on);
/* metal_overlap=N: closed passes given to the GPU as the buffer is encoded, N draws a slice (0: all at commit) */
/* metal_glass_lod / metal_glass_nearmip: the blur and glass programs' samplers read LOD_QUARTERS/4 mip levels coarser, with a nearest mip filter */
void hakios_metal_set_glass(int lod_quarters, int near_mip);
/* boot-arg xr10=1 (default 0), once at device creation: BGR10_XR (554) stored as RGB10A2Unorm and RGB10A8_2P_XR10 (550) as RGBA8Unorm, 4 bytes a pixel instead of RGBA16Float's 8; values outside 0..1 clamp */
void hakios_metal_set_xr10(int on);
void hakios_metal_cb_set_overlap(hakios_metal_cb *cb, int draws);
/* attachments a GMEM pass only clears are left out of the tiles and cleared by the 2D engine (boot-arg metal_gmem_clear2d=1) */
void hakios_metal_cb_set_gmem_clear2d(hakios_metal_cb *cb, int on);
/* what the pass tails encoded since the last call: waits for idle, flush events, waits for a flush's word */
void hakios_metal_tail_counts(unsigned *idles, unsigned *flushes, unsigned *waits);
/* Every draw encodes all of its register state and leaves out what the registers already hold, as before the per-pass dirty-state
 * tracking of register groups (CommandBuffer::setFullState; boot-arg metal_full_state=1): the debug switch. Same state at every draw. */
void hakios_metal_cb_set_full_state(hakios_metal_cb *cb, int on);
/* Which register groups are tracked (CommandBuffer::setDirtyGroups, bit order in render.hpp's Group; boot-arg metal_dirty_groups=MASK): the
 * others are encoded whole every draw; bit 9 also tracks binned GMEM bodies. 0x1ff by default. */
void hakios_metal_cb_set_dirty_groups(hakios_metal_cb *cb, unsigned mask);
/* every fragment texture of CB's draws the null texture (CommandBuffer::setNullFsTextures): for measuring only */
void hakios_metal_cb_set_null_fs_textures(hakios_metal_cb *cb, int on);
/* each draw of CB's sysmem passes timed alone (CommandBuffer::setProfileDraws, before anything is recorded) and, once it
 * has completed, draw I's program name (valid while CB lives) and microseconds; the count is returned, -1 past them */
void hakios_metal_cb_set_profile_draws(hakios_metal_cb *cb, int on);
/* with profile draws on: each draw of a GMEM pass timed inside the middle bin (names "[bin K/M] ..."), before anything is recorded */
void hakios_metal_cb_set_bin_draw_time(hakios_metal_cb *cb, int on);
/* bytes the GMEM passes loaded and stored (whole bins' granules), split passes (a draw the tiles could not replay ended the tiles) and what those stored */
void hakios_metal_cb_gmem_bytes(hakios_metal_cb *cb, unsigned long long *load, unsigned long long *store, unsigned *split_passes, unsigned long long *split_store);
int hakios_metal_cb_draw_time(hakios_metal_cb *cb, unsigned i, const char **name, double *us);
/* where a draw's CPU time goes (metal_fps's "draw cpu:" line): ON counts the encoder's phases from now with cheap counter reads;
 * hakios_metal_draw_phases then gives each phase's counter ticks since the last call (OUT[0..N), N <= the returned count of phases),
 * then the draws counted, the reads of write-combined memory the encoder made, and their bytes (the next three slots), then
 * the GroupCache asks and hits (the next two), and resets them; *FREQ is the counter's ticks a second. hakios_metal_draw_phase_name: phase I's name, NULL past them */
void hakios_metal_draw_phases_enable(int on);
unsigned hakios_metal_draw_phases(unsigned long long *out, unsigned n, unsigned long long *freq);
const char *hakios_metal_draw_phase_name(unsigned i);
/* a microbenchmark of what the encoder's memory costs on this processor (a buffer of the GPU's, write-combined on the phone,
 * against an ordinary heap one): OUT gets nanoseconds a 64-byte line for [0] sequential 16-byte stores into the buffer, [1] 4-byte
 * stores one a line, [2] 4-byte loads from it, [3] sequential 16-byte loads, [4] the heap's sequential stores, [5] its 4-byte loads */
void hakios_metal_memory_probe(hakios_metal_device *device, double out[6]);
/* draw I's pass (an index of hakios_metal_cb_pass_time's) and the pixels it can touch, X0 Y0 X1 Y1; -1 past them */
int hakios_metal_cb_draw_place(hakios_metal_cb *cb, unsigned i, unsigned *pass, unsigned area[4]);
void hakios_metal_cb_gmem_counts(hakios_metal_cb *cb, unsigned *passes, unsigned *tiles);
/* pass I's colour attachments as a mask, and those its draws wrote or read (a GMEM pass's; 0 for a sysmem one): -1 past the passes */
int hakios_metal_cb_pass_attachments(hakios_metal_cb *cb, unsigned i, unsigned *attached, unsigned *touched);
int hakios_metal_cb_pass_tiles(hakios_metal_cb *cb, unsigned i);
/* why CB's last pass refused for GMEM was refused ("" when none was); valid while CB lives */
const char *hakios_metal_cb_gmem_refusal(hakios_metal_cb *cb);
/* why profiled pass I (hakios_metal_cb_pass_time's) of draws was drawn in sysmem, "" for a GMEM pass or past the passes;
 * valid while CB lives */
const char *hakios_metal_cb_pass_sysmem_why(hakios_metal_cb *cb, unsigned i);
/* what pass I is: its target, loads and stores, draw programs and texture reads, as one line (metal_fps's slowest passes) */
/* microseconds on the GPU from the end of pass I-1 to the start of pass I (0 for the first) */
/* where a slow buffer's time went, ms in 10 hops (-1: not known): commit call to submission, to the driver call, the driver call, the kernel before the
 * ring write, the ring write, ring to the core's start, the core's time, the core's end to the interrupt, the interrupt to the waiter, the waiter to the handlers;
 * 1 when the kernel's times are there */
int hakios_metal_cb_path(hakios_metal_cb *cb, double out[13]);   /* [12]: ms of the interrupt-to-waiter time spent in the buffer before's finish */   /* ...and [10], [11]: submissions ahead in the ring at its submission, of which another program's */
double hakios_metal_cb_pass_gap(hakios_metal_cb *cb, unsigned i);
void hakios_metal_cb_pass_detail(hakios_metal_cb *cb, unsigned i, char *buf, size_t size);
int hakios_metal_cb_refuse(hakios_metal_cb *cb, const char *why);
unsigned hakios_metal_cb_skipped(hakios_metal_cb *cb, const char **last);
/* -generateMipmapsForTexture: */
int hakios_metal_cb_generate_mipmaps(hakios_metal_cb *cb, hakios_metal_texture *texture);
/* KERNEL over GROUPS threadgroups of THREADS threads each (MTLComputeCommandEncoder's dispatchThreadgroups:
 * threadsPerThreadgroup:), with BUFFERS[i] at OFFSETS[i] bound at Metal index i for i < COUNT (NULL: nothing there).
 * -1 with the reason when the kernel and the bindings do not fit together; the kernel and the buffers stay alive
 * until the command buffer completes, whatever the caller frees meanwhile. */
int hakios_metal_cb_dispatch(hakios_metal_cb *cb, hakios_metal_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count);
/* the same with TEXTURES[n] at Metal texture index n for n < TEXTURE_COUNT (a sampled texture or an image, whichever the
 * kernel declared at n; NULL: nothing there) and SAMPLERS[m] at sampler index m for m < SAMPLER_COUNT. -1 with the reason:
 * a declared texture or sampler missing, a texture whose dimension or element class is not the kernel's, one made without
 * write usage where the kernel writes. hakios_metal_cb_dispatch is this with no textures and no samplers. */
int hakios_metal_cb_dispatch2(hakios_metal_cb *cb, hakios_metal_kernel *kernel, const unsigned groups[3], const unsigned threads[3],
    hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count,
    hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* setImageblockWidth:height: for the dispatches that follow on CB: a kernel with an explicit imageblock (see
 * hakios_metal_kernel_imageblock_bytes) has a block of WIDTH x HEIGHT elements, whatever its threadgroup is, and it must
 * be at least the group's x and y (refused by name at the dispatch otherwise). 0 and 0: never set, the group's own size.
 * The threadgroup memory it takes is the kernel's base + WIDTH * HEIGHT * bytes, against the 32 KiB a group has. */
void hakios_metal_cb_set_imageblock(hakios_metal_cb *cb, unsigned width, unsigned height);
/* dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:: as hakios_metal_cb_dispatch2
 * with the group counts three 32-bit words in ARGS at ARGS_OFFSET (a multiple of 4), read by the GPU when the dispatch
 * runs -- an earlier dispatch on the queue may write them. -1 with the reason, as the direct form. */
int hakios_metal_cb_dispatch_indirect(hakios_metal_cb *cb, hakios_metal_kernel *kernel, hakios_metal_buffer *args, uint64_t args_offset,
    const unsigned threads[3], hakios_metal_buffer *const *buffers, const uint64_t *offsets, unsigned count,
    hakios_metal_texture *const *textures, unsigned texture_count, hakios_metal_sampler *const *samplers, unsigned sampler_count);
/* the next draw on CB (hakios_metal_cb_draw2/3 or _draw_indexed) is indirect: its counts, starts and bases are the
 * words at OFFSET of ARGS when the GPU runs it (MTLDrawPrimitivesIndirectArguments, or the indexed form for an indexed
 * draw), and the call's own counts are not read; the index buffer, type and offset still are. That draw alone. */
void hakios_metal_cb_set_indirect(hakios_metal_cb *cb, hakios_metal_buffer *args, uint64_t offset);
/* OTHER's recorded work after CB's, as if recorded on CB (a parallel render encoder's sub-encoders, appended in the
 * order they were made): OTHER is left empty, to be freed uncommitted. -1 with the reason, the error OTHER ended in
 * among them (CB ends in it too). */
int hakios_metal_cb_append(hakios_metal_cb *cb, hakios_metal_cb *other);
/* setThreadgroupMemoryLength:atIndex: 0 for the dispatches that follow on CB: LENGTH bytes for a kernel's
 * [[threadgroup(0)]] argument, given past its static threadgroup arrays (a kernel without the argument ignores it) */
void hakios_metal_cb_set_threadgroup_length(hakios_metal_cb *cb, unsigned length);
/* something the caller could not record: the command buffer will end in HAKIOS_METAL_ERROR, saying WHY */
void hakios_metal_cb_fail(hakios_metal_cb *cb, const char *why);
/* CALLBACK(CB, CONTEXT) runs once, after completion or error, on the queue's thread; may be NULL */
void hakios_metal_cb_commit(hakios_metal_cb *cb, void (*callback)(hakios_metal_cb *cb, void *context), void *context);
/* metal_async_submit (HAKIOS_METAL_ASYNC_SUBMIT=1): hakios_metal_cb_commit hands CB to the queue's submitter thread and returns before the driver has
 * it. hakios_metal_queue_async_submit: whether QUEUE does. hakios_metal_cb_on_scheduled, called BEFORE the commit: CALLBACK(CB, CONTEXT) runs once,
 * when the submission is in the kernel or CB ended without one (an error), on the submitter's thread, before the completion callback; 1 when it
 * will, 0 when CB is scheduled already (the caller does what the callback would). hakios_metal_async_note_wait: a thread is about to wait
 * for a scheduled stage that has not come (counted in the 5 s line). */
int hakios_metal_queue_async_submit(hakios_metal_queue *queue);
int hakios_metal_cb_on_scheduled(hakios_metal_cb *cb, void (*callback)(hakios_metal_cb *cb, void *context), void *context);
void hakios_metal_async_note_wait(void);
void hakios_metal_cb_wait(hakios_metal_cb *cb);
enum hakios_metal_status hakios_metal_cb_status(hakios_metal_cb *cb);
/* why it ended in HAKIOS_METAL_ERROR, or "" */
const char *hakios_metal_cb_error(hakios_metal_cb *cb);
/* how long the GPU had it, in nanoseconds (commit to fence), once completed */
int64_t hakios_metal_cb_gpu_nanoseconds(hakios_metal_cb *cb);

#ifdef __cplusplus
}
#endif

#endif
